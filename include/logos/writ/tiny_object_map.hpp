// Logos project — https://github.com/victor-smirnov/logos

#pragma once

#include <cstdint>
#include <cstdio>
#include <new>

#include <logos/writ/config.hpp>
#include <logos/writ/arena.hpp>
#include <logos/writ/relative_ptr.hpp>
#include <logos/writ/any_val.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/core/expected.hpp>

namespace logos::writ {

// TinyObjectMap — bitmap-indexed sparse map of small u8 keys (0..51) → AnyVal.
// BYTE-IDENTICAL to the Logos stdlib WMap<Wu6, WAny> (stdlib/lang/writ/wmap.logos
// "bitmap-indexed spec"):
//
//   { header_ : u64, schema_type_code_ : u64, data_ : self-relative ptr to AnyVal[] }
//     (24 bytes); header bits[0:51] = presence bitmap, [52:57] = capacity, [58:63] = size
//
// `schema_type_code_` is a node-class discriminator (0 = none). It is a FIRST-CLASS
// TOM field present in BOTH this C++ form AND the Logos stdlib WMap<Wu6,WAny> (the
// two share ONE byte layout). legacy also carried it; it tags schema-shaped maps
// such as the multi-arena LirArenaRoot / ImportTable and metaprog ExprBlob roots,
// so a reader can recognise them without prior knowledge of the schema.
//
// NB: the value array is a SEPARATE buffer of
// at-rest AnyVals, kept in key order; O(1) lookup via popcount. FIXED capacity.
//
// A `put` that CANNOT be honoured — a key past the bitmap, or a new key into a
// full map — used to return ok and silently drop the value. That is a bug
// factory: the node simply never carries the field, and nothing anywhere says
// so. Both now fail loudly (message on stderr, error returned; `.get()` callers
// terminate at the call site).
class TinyObjectMap {
public:
    static constexpr uint64_t BITMAP_MASK = 0x000FFFFFFFFFFFFFull;  // bits[0:51]
    static constexpr uint8_t  MAX_KEYS    = 52;

    uint64_t bitmap()   const noexcept { return header_ & BITMAP_MASK; }
    uint64_t capacity() const noexcept { return (header_ >> 52) & 0x3F; }
    uint64_t size()     const noexcept { return (header_ >> 58) & 0x3F; }
    bool     empty()    const noexcept { return size() == 0; }

    // Node-class discriminator (0 = none). Set by schema-shaped maps (LirArenaRoot,
    // ImportTable, metaprog ExprBlob roots); byte-shared with Logos WMap<Wu6,WAny>.
    uint64_t schema_type_code() const noexcept { return schema_type_code_; }
    void     set_schema_type_code(uint64_t code) noexcept { schema_type_code_ = code; }

    bool has_key(uint8_t key) const noexcept {
        return key < MAX_KEYS && (bitmap() & (1ull << key)) != 0;
    }

    AnyVal get(uint8_t key) const noexcept {
        if (!has_key(key)) return AnyVal{};
        return elements()[index_of(key)];     // by-value copy re-anchors the Ref
    }
    // The slot under `key` in place, or a null AnyVal when absent: a reader resolves a Ref
    // from where it lies, no by-value copy to re-anchor.
    const AnyVal& at(uint8_t key) const noexcept {
        if (!has_key(key)) return null_slot();
        return elements()[index_of(key)];
    }
    static const AnyVal& null_slot() noexcept { static const AnyVal n; return n; }
    // CUT-OVER VESTIGIAL (base ignored; self-relative needs none) — lets the logosc
    // base-threading call sites compile unchanged. Remove with the base-arg sweep.
    AnyVal get(uint8_t key, const void*) const noexcept { return get(key); }

    AnyVal* slot(uint8_t key) noexcept {
        return has_key(key) ? &elements()[index_of(key)] : nullptr;
    }

    // Insert or update `key → value`. On a new key the value array is kept in
    // key order. A put that cannot be honoured is an ERROR, never a silent
    // drop — see the class comment.
    //
    // The common cases are inline: an existing key (replace in place) and a new key
    // past every present one with room left (append; a schema writer setting fields
    // in key order takes only this). Everything else — a borrowed chunk, a bad key, a
    // full map, an insert that shifts — is put_slow.
    [[nodiscard]] [[gnu::always_inline]] logos::expected<void> put(uint8_t key, AnyVal value, Arena& arena) noexcept {
        return put_with(key, arena, [&](AnyVal& s) noexcept { s = value; },   // `=` lowers (re-anchors) a Ref
                        [&]() noexcept { return value; });
    }
    // The same for a value given as an inline Pod word, and as a Ref's absolute target
    // (lowered straight into the slot): no AnyVal temporary to re-anchor on the way.
    [[nodiscard]] [[gnu::always_inline]] logos::expected<void> put_pod(uint8_t key, int64_t word, Arena& arena) noexcept {
        return put_with(key, arena, [&](AnyVal& s) noexcept { s = AnyVal::from_raw(word); },
                        [&]() noexcept { return AnyVal::from_raw(word); });
    }
    [[nodiscard]] [[gnu::always_inline]] logos::expected<void> put_ref(uint8_t key, const void* target, Arena& arena) noexcept {
        return put_with(key, arena, [&](AnyVal& s) noexcept { s.set_ref(target); },
                        [&]() noexcept { AnyVal v; v.set_ref(target); return v; });
    }

private:
    template <typename Store, typename Value>
    [[nodiscard]] [[gnu::always_inline]] logos::expected<void> put_with(uint8_t key, Arena& arena, Store store, Value value) noexcept {
        const uint64_t bm = bitmap();
        if (key < MAX_KEYS && !arena.is_borrowed(this)) [[likely]] {
            const uint64_t kb = 1ull << key;
            if (bm & kb) {                                    // replace
                store(elements()[index_of(key)]);
                return {};
            }
            const uint64_t sz = size(), cap = capacity();
            if ((bm >> key) == 0 && sz < cap) [[likely]] {    // append: no present key above
                store(elements()[sz]);
                header_ = (bm | kb) | (cap << 52) | ((sz + 1) << 58);
                return {};
            }
        }
        return put_slow(key, value(), arena);
    }

public:
    [[nodiscard]] [[gnu::noinline]] logos::expected<void> put_slow(uint8_t key, AnyVal value, Arena& arena) noexcept {
        if (arena.is_borrowed(this)) [[unlikely]] return std::unexpected(logos::err(ErrCode::read_only));   // a borrowed chunk is never written
        if (key >= MAX_KEYS) {
            std::fprintf(stderr,
                "logos: TinyObjectMap::put — key %u is past the bitmap (MAX_KEYS = %u); "
                "the field would be silently dropped. Reuse a key slot instead of "
                "allocating a new one.\n",
                static_cast<unsigned>(key), static_cast<unsigned>(MAX_KEYS));
            return std::unexpected(logos::err(ErrCode::field_dropped));
        }
        uint64_t bm  = bitmap();
        uint64_t kb  = 1ull << key;
        uint64_t pos = index_of(key);
        AnyVal*  buf = elements();
        if ((bm & kb) == 0) {                 // new key
            uint64_t sz = size(), cap = capacity();
            if (sz >= cap) {                   // full — fixed capacity, no growth
                std::fprintf(stderr,
                    "logos: TinyObjectMap::put — map is full (capacity %llu) and key %u "
                    "is new; the field would be silently dropped. Give the map a larger "
                    "capacity at creation.\n",
                    static_cast<unsigned long long>(cap), static_cast<unsigned>(key));
                return std::unexpected(logos::err(ErrCode::field_dropped));
            }
            for (uint64_t i = sz; i > pos; --i) buf[i] = buf[i - 1];  // shift (re-anchors)
            header_ = (bm | kb) | (cap << 52) | ((sz + 1) << 58);
        }
        buf[pos] = value;                      // assignment lowers (re-anchors) the Ref
        return {};
    }

    bool remove(uint8_t key) noexcept {
        if (!has_key(key)) return false;
        uint64_t bm = bitmap(), pos = index_of(key), sz = size(), cap = capacity();
        AnyVal* buf = elements();
        for (uint64_t i = pos; i + 1 < sz; ++i) buf[i] = buf[i + 1];  // shift left
        buf[sz - 1].set_null();
        header_ = (bm & ~(1ull << key)) | (cap << 52) | ((sz - 1) << 58);
        return true;
    }

    // Create an empty tiny map with `cap` (clamped to 52) value slots.
    [[nodiscard]] static logos::expected<TinyObjectMap*>
    create(Arena& arena, uint64_t cap) noexcept {
        if (cap > MAX_KEYS) cap = MAX_KEYS;
        // ONE allocation: the header, then the value buffer right behind it — the bytes
        // two allocations (a tagged header, an untagged 8-aligned buffer) would lay down
        // in an open chunk, so the image is unchanged. Zeroed: every slot null.
        LOGOS_TRY(auto* mem, arena.allocate(sizeof(TinyObjectMap) + cap * sizeof(AnyVal),
                                            alignof(TinyObjectMap), TypeTag(tc::TINYMAP)));
        auto* m = new (mem) TinyObjectMap();
        auto* buf = reinterpret_cast<AnyVal*>(static_cast<uint8_t*>(mem) + sizeof(TinyObjectMap));
        m->header_           = (cap << 52);    // bitmap 0, size 0, cap bits
        m->data_             = buf;
        m->schema_type_code_ = 0;              // no schema by default
        return m;
    }

private:
    // Layout matches Logos WMap<Wu6,WAny> byte-for-byte. The `#[zoned2]` pointer
    // (`data`) must be the LAST field (the Logos zoned-layout convention), so the
    // plain `schema_type_code_` word sits BETWEEN header and data.
    uint64_t            header_ = 0;
    uint64_t            schema_type_code_ = 0;
    RelativePtr<AnyVal> data_;

    AnyVal* elements() const noexcept { return data_.get(); }
    // Value-array position of `key` = popcount of present keys below it.
    uint64_t index_of(uint8_t key) const noexcept {
        return static_cast<uint64_t>(__builtin_popcountll(bitmap() & ((1ull << key) - 1)));
    }
};

// header_(8) + data_(8, self-relative i64) + schema_type_code_(8) = 24 (matches WMap<Wu6,WAny>)
static_assert(sizeof(TinyObjectMap) == 24);

} // namespace logos::writ
