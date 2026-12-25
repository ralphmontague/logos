// Logos project — https://github.com/victor-smirnov/logos
//
// The inline fast paths of the Writ write and read surface (series writ-speed) answer
// what the general paths answer:
//   - TypeTag::is_before == (read_before(..).type_code() == code), for every spelling of
//     a tag, the minimal one write_before lays down and a longer one;
//   - TinyObjectMap::put / put_pod / put_ref: replace, append, an insert that shifts, a
//     full map and a key past the bitmap; ObjectArray::push_back / push_pod / push_ref
//     with and without room;
//   - one allocation per TinyObjectMap / ObjectArray: the image two allocations laid
//     down, and in a GrowableSingleChunk arena whose chunk moves under the create the
//     object the create returns is the one in the arena (the two-allocation
//     ObjectArray::create wrote its buffer pointer into the freed copy);
//   - Wire<T>::read of an integer == Object::as_i64 / as_u64 for every inline code, a
//     boxed value and another kind;
//   - Arena::try_bump's fixed zero runs: every byte it hands out is zero, at the chunk's
//     end too, and an uninit allocation's gap is zero.

#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/tiny_object_map.hpp>
#include <logos/writ/arena_string.hpp>
#include <logos/idl/runtime.hpp>

#include <cstdio>
#include <cstring>
#include <vector>

using namespace logos::writ;

#define CHECK(cond, code) do { if (!(cond)) { std::printf("FAIL %d: %s\n", (code), #cond); return (code); } } while (0)

static int tags() {
    // Minimal spellings, as write_before lays them down.
    const uint64_t codes[] = {1, 2, 27, 97, 98, 100, 130, 222, 223, 255, 256, 2101, 4115, 0x10000,
                              0x0005000000000900ull, 0xFFFFFFFFFFFFFFFFull};
    for (uint64_t c : codes) {
        uint8_t buf[16] = {};
        uint8_t* obj = buf + 12;
        TypeTag(c).write_before(obj);
        for (uint64_t q : codes)
            CHECK(TypeTag::is_before(obj, q) == (TypeTag::read_before(obj).type_code() == q), 100);
        CHECK(TypeTag::is_before(obj, c), 101);
    }
    // Longer spellings: a single-byte code in a one-code-byte tag, a two-byte code in a
    // three-code-byte tag. read_before reads them; is_before must too.
    {
        uint8_t buf[8] = {0, 0, 0, 0, 0, 98, 223, 0};      // [code 98][header 223] | obj
        uint8_t* obj = buf + 7;
        CHECK(TypeTag::read_before(obj).type_code() == 98, 102);
        CHECK(TypeTag::is_before(obj, 98), 103);
        CHECK(!TypeTag::is_before(obj, 97), 104);
    }
    {
        uint8_t buf[8] = {0, 0, 0x00, 0x00, 0x82, 225, 0, 0};   // code 130 as 3 LE bytes
        uint8_t* obj = buf + 6;
        CHECK(TypeTag::read_before(obj).type_code() == 130, 105);
        CHECK(TypeTag::is_before(obj, 130), 106);
        CHECK(!TypeTag::is_before(obj, 0x8200), 107);
    }
    return 0;
}

static int tiny_map_puts() {
    auto d = WritCtr::make();
    CHECK(d.has_value(), 200);
    Arena& a = d->arena();
    auto* m = *TinyObjectMap::create(a, 4);
    // Out of key order: 3 appends, 1 shifts 3 up, 2 shifts 3 up again.
    CHECK(m->put_pod(3, AnyVal::pod(30, tc::WA_I56).raw(), a).has_value(), 201);
    CHECK(m->put_pod(1, AnyVal::pod(10, tc::WA_I56).raw(), a).has_value(), 202);
    CHECK(m->put(2, AnyVal::pod(20, tc::WA_I56), a).has_value(), 203);
    CHECK(m->size() == 3 && m->bitmap() == 0b1110, 204);
    CHECK(m->get(1).as_i56() == 10 && m->get(2).as_i56() == 20 && m->get(3).as_i56() == 30, 205);
    // Replace in place.
    CHECK(m->put_pod(2, AnyVal::pod(21, tc::WA_I56).raw(), a).has_value(), 206);
    CHECK(m->size() == 3 && m->get(2).as_i56() == 21, 207);
    // A Ref lowered straight into its slot resolves to the target.
    auto* s = *ArenaString::create(a, "abc");
    CHECK(m->put_ref(0, s, a).has_value(), 208);
    CHECK(m->size() == 4 && m->get(0).resolve() == reinterpret_cast<const uint8_t*>(s), 209);
    CHECK(m->at(0).resolve() == reinterpret_cast<const uint8_t*>(s), 210);
    CHECK(m->at(5).is_null() && m->at(51).is_null() && m->at(60).is_null(), 211);
    // Full: a new key is refused, a present one still replaces.
    std::freopen("/dev/null", "w", stderr);
    CHECK(!m->put_pod(4, AnyVal::pod(1, tc::WA_I56).raw(), a).has_value(), 212);
    CHECK(!m->put_ref(9, s, a).has_value(), 213);
    CHECK(m->put_pod(3, AnyVal::pod(31, tc::WA_I56).raw(), a).has_value(), 214);
    CHECK(m->get(3).as_i56() == 31, 215);
    // Past the bitmap.
    auto* m2 = *TinyObjectMap::create(a, 2);
    CHECK(!m2->put_pod(52, AnyVal::pod(1, tc::WA_I56).raw(), a).has_value(), 216);
    CHECK(m2->size() == 0, 217);
    return 0;
}

static int array_pushes() {
    auto d = WritCtr::make();
    CHECK(d.has_value(), 300);
    Arena& a = d->arena();
    auto* arr = *ObjectArray::create(a, 2);
    auto* s = *ArenaString::create(a, "x");
    CHECK(arr->push_pod(AnyVal::pod(1, tc::WA_I56).raw(), a).has_value(), 301);
    CHECK(arr->push_ref(s, a).has_value(), 302);            // fills the capacity
    CHECK(arr->push_ref(s, a).has_value(), 303);            // grows: the slow path
    CHECK(arr->push_back(AnyVal::pod(4, tc::WA_I56), a).has_value(), 304);
    CHECK(arr->size() == 4 && arr->capacity() == 4, 305);
    CHECK(arr->get(0).as_i56() == 1 && arr->get(3).as_i56() == 4, 306);
    CHECK(arr->get(1).resolve() == reinterpret_cast<const uint8_t*>(s), 307);
    CHECK(arr->get(2).resolve() == reinterpret_cast<const uint8_t*>(s), 308);
    auto* e = *ObjectArray::create(a, 0);
    CHECK(e->capacity() == 0, 309);
    CHECK(e->push_pod(AnyVal::pod(7, tc::WA_I56).raw(), a).has_value(), 310);
    CHECK(e->size() == 1 && e->capacity() == 4 && e->get(0).as_i56() == 7, 311);
    return 0;
}

// The image two allocations (a tagged header, then an untagged 8-aligned buffer) lay
// down: [tag gap][header 24][buffer cap*8], every buffer slot zero.
static int one_allocation_images() {
    auto ar = Arena::make(ArenaMode::MultiChunk, 4096);
    CHECK(ar.has_value(), 400);
    Arena& a = *ar;
    const size_t u0 = a.total_used();
    auto* m = *TinyObjectMap::create(a, 5);
    const uint8_t* mb = reinterpret_cast<const uint8_t*>(m);
    CHECK(TypeTag::read_before(mb).type_code() == tc::TINYMAP, 401);
    CHECK(a.total_used() - u0 == 8 + 24 + 5 * 8, 402);
    for (int i = 0; i < 5; ++i) { uint64_t w; std::memcpy(&w, mb + 24 + 8 * i, 8); CHECK(w == 0, 403); }
    int64_t rel; std::memcpy(&rel, mb + 16, 8);
    CHECK(rel == 8, 404);                                  // data_: self-relative, right behind the header
    const size_t u1 = a.total_used();
    auto* arr = *ObjectArray::create(a, 3);
    const uint8_t* ab = reinterpret_cast<const uint8_t*>(arr);
    CHECK(TypeTag::read_before(ab).type_code() == tc::ARRAY, 405);
    CHECK(a.total_used() - u1 == 8 + 24 + 3 * 8, 406);
    std::memcpy(&rel, ab + 16, 8);
    CHECK(rel == 8 && arr->capacity() == 3 && arr->size() == 0, 407);
    return 0;
}

// GrowableSingleChunk: the chunk reallocs (moves) when a request does not fit. Room for
// a header but not its buffer: the object create returns is the one in the arena.
static int growable_create() {
    for (int kind = 0; kind < 2; ++kind) {
        auto ar = Arena::make(ArenaMode::GrowableSingleChunk, 40);
        CHECK(ar.has_value(), 500);
        Arena& a = *ar;
        const uint8_t* base;
        size_t off;
        if (kind == 0) {
            auto* arr = *ObjectArray::create(a, 4);
            base = a.head().data();
            off = size_t(reinterpret_cast<uint8_t*>(arr) - base);
            CHECK(off < a.head().used, 501);
            auto* live = reinterpret_cast<ObjectArray*>(a.head().data() + off);
            CHECK(live == arr, 502);
            CHECK(live->capacity() == 4, 503);
            CHECK(live->push_pod(AnyVal::pod(9, tc::WA_I56).raw(), a).has_value(), 504);
            CHECK(live->get(0).as_i56() == 9, 505);
        } else {
            auto* m = *TinyObjectMap::create(a, 4);
            base = a.head().data();
            off = size_t(reinterpret_cast<uint8_t*>(m) - base);
            auto* live = reinterpret_cast<TinyObjectMap*>(a.head().data() + off);
            CHECK(live == m && live->capacity() == 4, 506);
            CHECK(live->put_pod(2, AnyVal::pod(9, tc::WA_I56).raw(), a).has_value(), 507);
            CHECK(live->get(2).as_i56() == 9, 508);
        }
    }
    return 0;
}

template <typename T>
static bool same_int(const AnyVal& v, MemHolder* h) {
    Object o(v, h);
    const T want = std::is_signed_v<T> ? static_cast<T>(o.as_i64().value_or(0))
                                       : static_cast<T>(o.as_u64().value_or(0));
    return logos::idl::Wire<T>::read(v, h) == want;
}

static int int_reads() {
    auto d = WritCtr::make();
    CHECK(d.has_value(), 600);
    MemHolder* h = d->holder();
    Arena& a = d->arena();
    std::vector<AnyVal> vs;
    const int64_t xs[] = {0, 1, -1, 127, -128, 255, 65535, -70000, (int64_t(1) << 55) - 1, -(int64_t(1) << 55)};
    const uint8_t codes[] = {uint8_t(tc::WA_I56), uint8_t(tc::WA_BOOL), uint8_t(tc::WT_I8), uint8_t(tc::WT_U8),
                             uint8_t(tc::WT_I16), uint8_t(tc::WT_I24), uint8_t(tc::WT_U16), uint8_t(tc::WT_U24),
                             19, 26, 40};
    for (int64_t x : xs) for (uint8_t c : codes) vs.push_back(AnyVal::pod(x, c));
    vs.push_back(*box_in<int64_t>(a, INT64_MIN, tc::I64));
    vs.push_back(*box_in<int64_t>(a, -5, tc::I64));
    vs.push_back(*box_in<uint64_t>(a, UINT64_MAX, tc::U64));
    vs.push_back(*box_in<uint64_t>(a, 77, tc::U64));
    vs.push_back(*box_in<double>(a, 1.5, tc::F64));
    vs.push_back(*make_str_in(a, "s"));
    vs.push_back(AnyVal{});
    for (const AnyVal& v : vs) {
        CHECK(same_int<int64_t>(v, h) && same_int<uint64_t>(v, h), 601);
        CHECK(same_int<int32_t>(v, h) && same_int<uint32_t>(v, h), 602);
        CHECK(same_int<int8_t>(v, h) && same_int<uint16_t>(v, h), 603);
    }
    return 0;
}

static int zero_runs() {
    // Fill the chunk with uninit allocations scribbled 0xAA, then free nothing: the arena
    // never hands those bytes out again. A fresh arena: every zeroed allocation reads
    // zero end to end, up to the chunk's last byte (where the fixed run cannot fit).
    for (size_t cap : {64u, 200u, 1000u}) {
        auto ar = Arena::make(ArenaMode::MultiChunk, cap);
        CHECK(ar.has_value(), 700);
        Arena& a = *ar;
        size_t sz = 1;
        while (true) {
            const size_t before = a.chunk_count();
            auto p = a.allocate(sz, 8, TypeTag(tc::TINYMAP));
            CHECK(p.has_value(), 701);
            const uint8_t* b = static_cast<const uint8_t*>(*p);
            for (size_t i = 0; i < sz; ++i) CHECK(b[i] == 0, 702);
            CHECK(TypeTag::read_before(b).type_code() == tc::TINYMAP, 703);
            std::memset(*p, 0xAA, sz);
            if (a.chunk_count() != before) break;
            sz = sz % 23 + 1;
        }
        // The image: every byte of the head chunk's [0, used) is a tag, a 0xAA object
        // byte or a zero (padding) — nothing stale.
        const Chunk& h = a.head();
        for (size_t i = 0; i < h.used; ++i) {
            const uint8_t x = h.data()[i];
            CHECK(x == 0 || x == 0xAA || x == uint8_t(tc::TINYMAP), 704);
        }
    }
    // Uninit: the gap in front of the object (padding, tag) is zero.
    {
        auto ar = Arena::make(ArenaMode::MultiChunk, 256);
        CHECK(ar.has_value(), 710);
        Arena& a = *ar;
        auto p1 = a.allocate_raw_uninit(3, 2);
        CHECK(p1.has_value(), 711);
        std::memset(*p1, 0xAA, 3);
        auto p2 = a.allocate_uninit(8, 16, TypeTag(tc::STRING));
        CHECK(p2.has_value(), 712);
        const uint8_t* b = static_cast<const uint8_t*>(*p1);
        const uint8_t* e = static_cast<const uint8_t*>(*p2);
        CHECK(TypeTag::read_before(e).type_code() == tc::STRING, 713);
        for (const uint8_t* q = b + 3; q < e - 2; ++q) CHECK(*q == 0, 714);
    }
    return 0;
}

int main() {
    if (int r = tags()) return r;
    if (int r = tiny_map_puts()) return r;
    if (int r = array_pushes()) return r;
    if (int r = one_allocation_images()) return r;
    if (int r = growable_create()) return r;
    if (int r = int_reads()) return r;
    if (int r = zero_runs()) return r;
    std::printf("writ fast paths: ok\n");
    return 0;
}
