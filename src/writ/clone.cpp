// Logos project — https://github.com/victor-smirnov/logos

#include <logos/writ/user_datatype.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/type_tag.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/arena_string.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/ordered_map.hpp>
#include <logos/writ/tiny_object_map.hpp>
#include <logos/writ/typed_array.hpp>
#include <logos/writ/map.hpp>
#include <logos/writ/compound_types.hpp>
#include <logos/writ/row.hpp>
#include <logos/core/heap_stack.hpp>

#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

namespace logos::writ {

// Clone a typed primitive array (plain elements — no Ref recursion).
template <typename T>
static void* clone_typed_array(const uint8_t* src_obj, DeepCopyState& dedup) noexcept {
    auto* s = reinterpret_cast<const TypedArray<T>*>(src_obj);
    uint64_t n = s->size();
    // One allocation of exactly n, one memcpy, nothing zeroed first (W1, W2).
    auto r = TypedArray<T>::create_from(dedup.arena(), s->data(), n);
    if (!r) return nullptr;
    TypedArray<T>* d = *r;
    dedup.map(src_obj, d);
    return d;
}

namespace {

// The copy of one object: head() copies a leaf whole (a string, a number, a typed
// array, a user datum) or lets the pre hook give one; a container's copy is made by
// open(), and its children come from next() and go in by store(), one at a time, so
// the walk has one place where it descends. The walk's first kPlainLevels levels are
// plain recursion; below them a Deep walk goes on in a HeapStack of its own (a Deep
// call costs about 230 instructions; the thread's stack holds at most kPlainLevels
// frames of walk_plain, whatever the document). DeepCopyState::depth is the nesting of
// the copy in progress, as before.
constexpr int kPlainLevels = 64;

struct CopyFrame {
    enum Kind : uint8_t { Array, Map, OrdMap, TinyMap, TypedValue, Parameter, Row,
                          MapI32, MapU32, MapI64, MapU64 } kind = Array;
    const uint8_t* src = nullptr;
    void*          dst = nullptr;
    uint64_t       i = 0, n = 0;
    std::string_view key;          // the map entry in progress
    uint64_t       ikey = 0;       // a tiny map's or a typed map's
};

template <typename K>
bool open_typed_map(CopyFrame& f, DeepCopyState& st) noexcept {
    auto* s = reinterpret_cast<const TypedMap<K>*>(f.src);
    auto r = TypedMap<K>::create(st.arena(), s->capacity() ? s->capacity() : 1);
    if (!r) return false;
    f.dst = *r; f.n = s->size();
    return true;
}

// The copy of a container, mapped before its children are copied (cycles).
[[gnu::always_inline]] inline bool open(CopyFrame& f, const uint8_t* src_obj, uint64_t code, DeepCopyState& st) noexcept {
    Arena& dst = st.arena();
    f.src = src_obj;
    switch (code) {
    case tc::ARRAY: {
        auto* s = reinterpret_cast<const ObjectArray*>(src_obj);
        const uint64_t n = s->size();
        auto r = ObjectArray::create(dst, n ? n : 1);
        if (!r) return false;
        f.kind = CopyFrame::Array; f.dst = *r; f.n = n;
        break;
    }
    case tc::MAP: {
        auto* s = reinterpret_cast<const ObjectMap*>(src_obj);
        auto r = ObjectMap::create(dst, s->size() ? s->size() * 2 : 8);
        if (!r) return false;
        f.kind = CopyFrame::Map; f.dst = *r; f.n = s->slot_count();
        break;
    }
    case tc::ORDMAP: {   // stored order and flags kept: entries copied in order, no re-sort
        auto* s = reinterpret_cast<const OrderedMap*>(src_obj);
        auto r = OrderedMap::create(dst, s->size() ? s->size() : 1, s->flags());
        if (!r) return false;
        f.kind = CopyFrame::OrdMap; f.dst = *r; f.n = s->size();
        break;
    }
    case tc::TINYMAP: {
        auto* s = reinterpret_cast<const TinyObjectMap*>(src_obj);
        auto r = TinyObjectMap::create(dst, s->capacity());
        if (!r) return false;
        (*r)->set_schema_type_code(s->schema_type_code());   // carry node-class discriminator
        f.kind = CopyFrame::TinyMap; f.dst = *r;
        break;
    }
    // TypedValue / Parameter — fixed objects of at-rest AnyVal words → recurse each.
    case tc::TYPEDVALUE: {
        auto r = TypedValue::create(dst, AnyVal::null(), AnyVal::null(), AnyVal::null());
        if (!r) return false;
        f.kind = CopyFrame::TypedValue; f.dst = *r;
        break;
    }
    case tc::ROW: {
        // The presence atoms are plain bits; every value slot is re-anchored.
        auto* s = reinterpret_cast<const Row*>(src_obj);
        const int64_t m = s->atoms();
        std::vector<uint64_t> atoms(s->atom_words(), s->atom_words() + m);
        auto r = Row::create(dst, atoms.data(), m);
        if (!r) return false;
        f.kind = CopyFrame::Row; f.dst = *r; f.n = uint64_t(s->count());
        break;
    }
    case tc::PARAMETER: {
        auto r = Parameter::create(dst, AnyVal::null(), AnyVal::null());
        if (!r) return false;
        f.kind = CopyFrame::Parameter; f.dst = *r;
        break;
    }
    // Dense int-keyed maps (MapI32..MapU64): plain keys, values copied.
    case tc::MAP_I32: f.kind = CopyFrame::MapI32; if (!open_typed_map<int32_t>(f, st)) return false; break;
    case tc::MAP_U32: f.kind = CopyFrame::MapU32; if (!open_typed_map<uint32_t>(f, st)) return false; break;
    case tc::MAP_I64: f.kind = CopyFrame::MapI64; if (!open_typed_map<int64_t>(f, st)) return false; break;
    case tc::MAP_U64: f.kind = CopyFrame::MapU64; if (!open_typed_map<uint64_t>(f, st)) return false; break;
    default: return false;
    }
    st.map(src_obj, f.dst);
    return true;
}

// 1: copied whole, *out its copy; 0: failed (no memory, an unknown tag); -1: a container,
// its copy made and mapped by open() into *f, its children still to copy.
int head(const uint8_t* src_obj, DeepCopyState& st, void** out, CopyFrame* f) noexcept {
    if (st.pre)
        if (void* d = st.pre(st.pre_ctx, src_obj, st)) { st.map(src_obj, d); *out = d; return 1; }
    Arena& dst = st.arena();
    const uint64_t c = TypeTag::read_before(src_obj).type_code();
    void* d = nullptr;
    switch (c) {
    case tc::STRING: {
        auto* s = reinterpret_cast<const ArenaString*>(src_obj);
        auto r = ArenaString::create(dst, s->view());
        if (!r) return 0;
        d = *r;
        break;
    }
    // Boxed wide scalars — 8-byte leaf objects, no internal Refs → verbatim copy.
    case tc::I64: case tc::U64: case tc::F32: case tc::F64: {
        auto a = dst.allocate_uninit(8, 8, TypeTag{c});   // memcpy'd whole below (W2)
        if (!a) return 0;
        std::memcpy(*a, src_obj, 8);
        d = *a;
        break;
    }
    // Decimal — fixed POD leaf, no Refs → verbatim copy.
    case tc::DECIMAL: {
        auto a = dst.allocate_uninit(sizeof(Decimal), alignof(Decimal), TypeTag{c});   // memcpy'd whole below (W2)
        if (!a) return 0;
        std::memcpy(*a, src_obj, sizeof(Decimal));
        d = *a;
        break;
    }
    // Typed primitive arrays (ArrayU8..ArrayF64) — plain elements.
    case tc::ARRAY_U8:  *out = clone_typed_array<uint8_t>(src_obj, st);  return *out ? 1 : 0;
    case tc::ARRAY_U16: *out = clone_typed_array<uint16_t>(src_obj, st); return *out ? 1 : 0;
    case tc::ARRAY_U32: *out = clone_typed_array<uint32_t>(src_obj, st); return *out ? 1 : 0;
    case tc::ARRAY_U64: *out = clone_typed_array<uint64_t>(src_obj, st); return *out ? 1 : 0;
    case tc::ARRAY_I8:  *out = clone_typed_array<int8_t>(src_obj, st);   return *out ? 1 : 0;
    case tc::ARRAY_I16: *out = clone_typed_array<int16_t>(src_obj, st);  return *out ? 1 : 0;
    case tc::ARRAY_I32: *out = clone_typed_array<int32_t>(src_obj, st);  return *out ? 1 : 0;
    case tc::ARRAY_I64: *out = clone_typed_array<int64_t>(src_obj, st);  return *out ? 1 : 0;
    case tc::ARRAY_F32: *out = clone_typed_array<float>(src_obj, st);    return *out ? 1 : 0;
    case tc::ARRAY_F64: *out = clone_typed_array<double>(src_obj, st);   return *out ? 1 : 0;
    case tc::ARRAY: case tc::MAP: case tc::ORDMAP: case tc::TINYMAP: case tc::TYPEDVALUE:
    case tc::ROW: case tc::PARAMETER: case tc::MAP_I32: case tc::MAP_U32: case tc::MAP_I64: case tc::MAP_U64:
        return open(*f, src_obj, c, st) ? -1 : 0;
    default:
        // A registered user datatype: its bytes (ADR 0062 R11g).
        if (const UserDatatype* dt = find_user_datatype(c)) {
            const size_t sz = user_object_size(*dt, src_obj);
            auto a = dst.allocate_uninit(sz, 8, TypeTag{c});   // memcpy'd whole below (W2)
            if (!a) return 0;
            std::memcpy(*a, src_obj, sz);
            d = *a;
            break;
        }
        return 0;   // unknown tag — a copy failure
    }
    st.map(src_obj, d);
    *out = d;
    return 1;
}

template <typename K>
bool next_typed(CopyFrame& f, AnyVal* child) noexcept {
    if (f.i >= f.n) return false;
    auto* s = reinterpret_cast<const TypedMap<K>*>(f.src);
    f.ikey = uint64_t(s->key_at(f.i)); *child = s->val_at(f.i); ++f.i;
    return true;
}

// The next child to copy of a container of kind K, or false at the end.
template <CopyFrame::Kind K>
[[gnu::always_inline]] inline bool next_k(CopyFrame& f, AnyVal* child) noexcept {
    if constexpr (K == CopyFrame::Array) {
        if (f.i >= f.n) return false;
        *child = reinterpret_cast<const ObjectArray*>(f.src)->get(f.i++);
        return true;
    } else if constexpr (K == CopyFrame::Map) {
        auto* s = reinterpret_cast<const ObjectMap*>(f.src);
        for (; f.i < f.n; ++f.i)
            if (s->slot_live(f.i)) { f.key = s->slot_key(f.i); *child = s->slot_val(f.i); ++f.i; return true; }
        return false;
    } else if constexpr (K == CopyFrame::OrdMap) {
        if (f.i >= f.n) return false;
        auto* s = reinterpret_cast<const OrderedMap*>(f.src);
        f.key = s->key_at(f.i); *child = s->val_at(f.i); ++f.i;
        return true;
    } else if constexpr (K == CopyFrame::TinyMap) {
        auto* s = reinterpret_cast<const TinyObjectMap*>(f.src);
        for (; f.i < TinyObjectMap::MAX_KEYS; ++f.i)
            if (s->has_key(uint8_t(f.i))) { f.ikey = f.i; *child = s->get(uint8_t(f.i)); ++f.i; return true; }
        return false;
    } else if constexpr (K == CopyFrame::TypedValue) {
        auto* s = reinterpret_cast<const TypedValue*>(f.src);
        switch (f.i++) {
        case 0: *child = s->type_name; return true;
        case 1: *child = s->params; return true;
        case 2: *child = s->init; return true;
        default: return false;
        }
    } else if constexpr (K == CopyFrame::Parameter) {
        auto* s = reinterpret_cast<const Parameter*>(f.src);
        switch (f.i++) {
        case 0: *child = s->name; return true;
        case 1: *child = s->value; return true;
        default: return false;
        }
    } else if constexpr (K == CopyFrame::Row) {
        if (f.i >= f.n) return false;
        *child = reinterpret_cast<const Row*>(f.src)->slots()[f.i++];
        return true;
    } else if constexpr (K == CopyFrame::MapI32) { return next_typed<int32_t>(f, child);
    } else if constexpr (K == CopyFrame::MapU32) { return next_typed<uint32_t>(f, child);
    } else if constexpr (K == CopyFrame::MapI64) { return next_typed<int64_t>(f, child);
    } else { return next_typed<uint64_t>(f, child); }
}

// The child next_k gave, copied, into the container's copy.
template <CopyFrame::Kind K>
[[gnu::always_inline]] inline void store_k(CopyFrame& f, const AnyVal& v, Arena& dst) noexcept {
    if constexpr (K == CopyFrame::Array) { (void)static_cast<ObjectArray*>(f.dst)->push_back(v, dst);
    } else if constexpr (K == CopyFrame::Map) { (void)static_cast<ObjectMap*>(f.dst)->put(f.key, v, dst);
    } else if constexpr (K == CopyFrame::OrdMap) { (void)static_cast<OrderedMap*>(f.dst)->put(f.key, v, dst);
    } else if constexpr (K == CopyFrame::TinyMap) { (void)static_cast<TinyObjectMap*>(f.dst)->put(uint8_t(f.ikey), v, dst);
    } else if constexpr (K == CopyFrame::TypedValue) {
        auto* d = static_cast<TypedValue*>(f.dst);
        (f.i == 1 ? d->type_name : f.i == 2 ? d->params : d->init) = v;
    } else if constexpr (K == CopyFrame::Parameter) {
        auto* d = static_cast<Parameter*>(f.dst);
        (f.i == 1 ? d->name : d->value) = v;
    } else if constexpr (K == CopyFrame::Row) { static_cast<Row*>(f.dst)->slots()[f.i - 1] = v;
    } else if constexpr (K == CopyFrame::MapI32) { static_cast<TypedMap<int32_t>*>(f.dst)->put(int32_t(f.ikey), v);
    } else if constexpr (K == CopyFrame::MapU32) { static_cast<TypedMap<uint32_t>*>(f.dst)->put(uint32_t(f.ikey), v);
    } else if constexpr (K == CopyFrame::MapI64) { static_cast<TypedMap<int64_t>*>(f.dst)->put(int64_t(f.ikey), v);
    } else { static_cast<TypedMap<uint64_t>*>(f.dst)->put(uint64_t(f.ikey), v); }
}

// The same, the kind known at run time: the Deep walk's, which descends in one place.
#define COPY_KINDS(X) X(Array) X(Map) X(OrdMap) X(TinyMap) X(TypedValue) X(Parameter) X(Row) \
                      X(MapI32) X(MapU32) X(MapI64) X(MapU64)
inline bool next(CopyFrame& f, AnyVal* child) noexcept {
    switch (f.kind) {
#define X(k) case CopyFrame::k: return next_k<CopyFrame::k>(f, child);
    COPY_KINDS(X)
#undef X
    }
    return false;
}
inline void store(CopyFrame& f, const AnyVal& v, Arena& dst) noexcept {
    switch (f.kind) {
#define X(k) case CopyFrame::k: store_k<CopyFrame::k>(f, v, dst); return;
    COPY_KINDS(X)
#undef X
    }
}

void* walk_plain(const CopyFrame& f, DeepCopyState& st) noexcept;
template <CopyFrame::Kind K> void* copy_children(CopyFrame f, DeepCopyState& st) noexcept;
[[gnu::noinline]] void* walk_deep(const CopyFrame& f, DeepCopyState& st) noexcept;
logos::Deep<void*> walk(logos::HeapStack& hs, CopyFrame f, DeepCopyState& st);

// A container's children, each copied and stored: a child already copied is used as it
// is, a leaf is copied whole by head(), a container is descended into. Past max_depth,
// or without memory, the copy fails (st.failed) and stops: its result is not used.
#define COPY_CHILDREN(NEXT, STORE)                                             \
    for (;;) {                                                                 \
        AnyVal c;                                                              \
        if (!NEXT(f, &c)) WALK_RETURN f.dst;                                   \
        if (c.is_null() || c.is_pod()) STORE(f, c, st.arena());                \
        else {                                                                 \
            const auto* so = static_cast<const uint8_t*>(c.resolve());         \
            void* d = st.resolve(so);                                          \
            if (d) st.reached_twice = true;                                    \
            else {                                                             \
                if (st.max_depth > 0 && st.depth >= st.max_depth) {            \
                    st.failed = true; WALK_RETURN f.dst;                       \
                }                                                              \
                ++st.depth;                                                    \
                CopyFrame cf;                                                  \
                const int h = head(so, st, &d, &cf);                           \
                if (h < 0) d = WALK_DESCEND(cf);                               \
                --st.depth;                                                    \
            }                                                                  \
            if (!d) { st.failed = true; WALK_RETURN f.dst; }                   \
            AnyVal r; r.set_ref(d);                                            \
            STORE(f, r, st.arena());                                           \
        }                                                                      \
    }

#define WALK_RETURN return
#define WALK_DESCEND(CF) (st.depth < kPlainLevels ? walk_plain(CF, st) : walk_deep(CF, st))
// By value: the frame stays in registers, nothing else sees it.
template <CopyFrame::Kind K>
void* copy_children(CopyFrame f, DeepCopyState& st) noexcept { COPY_CHILDREN(next_k<K>, store_k<K>) }
void* walk_plain(const CopyFrame& f, DeepCopyState& st) noexcept {
    switch (f.kind) {
#define X(k) case CopyFrame::k: return copy_children<CopyFrame::k>(f, st);
    COPY_KINDS(X)
#undef X
    }
    return nullptr;
}
#undef WALK_RETURN
#undef WALK_DESCEND

#define WALK_RETURN co_return
#define WALK_DESCEND(CF) co_await walk(hs, CF, st)
logos::Deep<void*> walk(logos::HeapStack& hs, CopyFrame f, DeepCopyState& st) {
    COPY_CHILDREN(next, store)
}
#undef WALK_RETURN
#undef WALK_DESCEND
#undef COPY_CHILDREN

void* walk_deep(const CopyFrame& f, DeepCopyState& st) noexcept {
    // The first frames fit here and take nothing from the heap.
    alignas(logos::HeapStack::Align) std::byte first[4096];
    logos::HeapStack hs(std::span<std::byte>(first), st.stack_limit);
    const int depth = st.depth;
    const std::optional<void*> d = walk(hs, f, st).run();
    if (d) return *d;
    st.depth = depth;              // the frames were undone, not returned from
    st.failed = true;
    return nullptr;
}

} // namespace

void* deep_copy_object(const uint8_t* src_obj, DeepCopyState& dedup) noexcept {
    if (void* d = dedup.resolve(src_obj)) { dedup.reached_twice = true; return d; }   // already copied (cycle/shared)
    if (dedup.max_depth > 0 && dedup.depth >= dedup.max_depth) { dedup.failed = true; return nullptr; }
    ++dedup.depth;
    void* d = nullptr;
    CopyFrame f;
    const int h = head(src_obj, dedup, &d, &f);
    if (h < 0) d = dedup.depth < kPlainLevels ? walk_plain(f, dedup) : walk_deep(f, dedup);
    --dedup.depth;
    if (!d) dedup.failed = true;
    return d;
}

AnyVal deep_copy_anyval(AnyVal src_av, DeepCopyState& dedup) noexcept {
    if (src_av.is_null()) return AnyVal::null();
    if (src_av.is_pod())  return src_av;                   // Pod: position-independent
    void* dst = deep_copy_object(static_cast<const uint8_t*>(src_av.resolve()), dedup); // Ref: the pointee
    if (!dst) { dedup.failed = true; return AnyVal::null(); }
    AnyVal r; r.set_ref(dst); return r;
}

logos::expected<ClonedDoc> clone(AnyVal root) noexcept {
    LOGOS_TRY(auto* holder, MemHolder::make());
    DeepCopyState dedup(holder);
    AnyVal new_root = deep_copy_anyval(root, dedup);
    if (dedup.failed) { holder->unref(); return std::unexpected(logos::err(ErrCode::too_deep)); }
    return ClonedDoc{holder, new_root};
}

logos::expected<WritCtr> compactify_root(AnyVal root) noexcept {
    // No source container to size from (the root may live in any arena —
    // e.g. a metacall JIT's Rc<Writ>), so clone once to measure the live
    // set, then compact into a right-sized single chunk.
    LOGOS_TRY(auto first, clone(root));
    size_t live = first.holder->arena().total_used();
    first.holder->unref();
    LOGOS_TRY(auto dst, WritCtr::make(live * 2 + 4096, ArenaMode::GrowableSingleChunk));
    DeepCopyState dedup(dst.holder());
    AnyVal new_root = deep_copy_anyval(root, dedup);
    dst.set_root(new_root);
    if (dedup.failed) return std::unexpected(logos::err(ErrCode::too_deep));
    if (auto pr = dst.arena().pad_to_word(); !pr) return std::unexpected(std::move(pr.error()));                  // an image is whole words (U6)
    if (dst.arena().chunk_count() != 1) [[unlikely]]
        return std::unexpected(logos::err(ErrCode::out_of_memory));
    return dst;
}

logos::expected<WritCtr> compactify(const WritCtr& src, const CompactifyOpts& opts) noexcept {
    const size_t estimate = src.arena().total_used() * 2 + 4096;
    LOGOS_TRY(auto dst, WritCtr::make(estimate, opts.growable ? ArenaMode::MultiChunk : ArenaMode::GrowableSingleChunk,
                                      opts.res, opts.growable ? 0 : opts.front));
    DeepCopyState dedup(dst.holder());
    dedup.max_depth = opts.max_depth;
    dedup.stack_limit = opts.stack_limit;
    dst.set_root(deep_copy_anyval(src.root(), dedup));
    if (dedup.failed) return std::unexpected(logos::err(ErrCode::too_deep));
    if (opts.reached_twice) *opts.reached_twice = dedup.reached_twice;
    if (!opts.growable) {
        if (auto pr = dst.arena().pad_to_word(); !pr) return std::unexpected(std::move(pr.error()));              // an image is whole words (U6)
        if (dst.arena().chunk_count() != 1) [[unlikely]]
            return std::unexpected(logos::err(ErrCode::out_of_memory));
    }
    return dst;
}

logos::expected<WritCtr> compactify(const WritCtr& src, DeepCopyState::Pre pre, void* pre_ctx) noexcept {
    // Upper bound: the compact result (live objects, tight buffers) is ≤ the source's
    // used bytes; 2× + slack is a safe over-estimate, so the single chunk never reallocs.
    size_t estimate = src.arena().total_used() * 2 + 4096;
    LOGOS_TRY(auto dst, WritCtr::make(estimate, ArenaMode::GrowableSingleChunk));

    DeepCopyState dedup(dst.holder());
    dedup.pre = pre;
    dedup.pre_ctx = pre_ctx;
    AnyVal new_root = deep_copy_anyval(src.root(), dedup);
    dst.set_root(new_root);
    if (dedup.failed) return std::unexpected(logos::err(ErrCode::too_deep));

    // The pre-size must have prevented every realloc (a realloc would have dangled
    // the dst container pointers held across recursion). One chunk == no realloc.
    if (auto pr = dst.arena().pad_to_word(); !pr) return std::unexpected(std::move(pr.error()));                  // an image is whole words (U6)
    if (dst.arena().chunk_count() != 1) [[unlikely]]
        return std::unexpected(logos::err(ErrCode::out_of_memory));
    return dst;
}

} // namespace logos::writ
