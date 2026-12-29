// Logos project — https://github.com/victor-smirnov/logos
#include <logos/writ/user_datatype.hpp>
#include <logos/writ/image_check.hpp>

#include <logos/writ/document.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/core/heap_stack.hpp>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace logos::writ {
namespace {

// A step from a value to one in it. The path to a fault is made of them only when there
// is a fault: made at each step, as text, it cost more than the check itself (4000
// arrays in one another: 4.07 M instructions with the text, see the series writ-heap-stack).
//
// The walk: leaf() a slot (null, a Pod, or a ref), head() the object it points to (its
// tag, alignment, first visit; a string, a number, a typed array or a user datum is
// checked there whole), and walk() a container's children. Only walk() is a Deep
// function, its frame in the HeapStack: one frame a level of containers, none for a leaf.
struct Step {
    enum Kind : uint8_t { Index, Key, Tag, Slot, Column } kind;
    uint64_t    n   = 0;         // Index [n], Tag <n>, Slot {n}, Column (n)
    const char* s   = nullptr;   // Key .s: in the image or static
    size_t      len = 0;
};

// Where a container's walk is among its children.
struct Children {
    enum Kind : uint8_t { Array, Map, OrdMap, TinyMap, TypedMap, TypedValue, Parameter, Row } kind = Array;
    size_t   obj = 0, d = 0;      // the object; its data (values) buffer
    uint64_t n = 0, i = 0, pos = 0;
    uint64_t bm = 0, fl = 0;      // a tiny map's bitmap; an ordered map's flags
    int64_t  atoms = 0;           // a row's
    std::string_view prev;        // an ordered map's last key
};

struct Ctx {
    const uint8_t* base;
    size_t         size;
    ImageCheckOpts opts;
    // The objects checked, a bit for each byte of the image (a string may start at any):
    // a hash set's node a visit cost more than the rest of the check.
    std::vector<uint64_t> seen;
    bool first_visit(size_t obj) noexcept {        // obj < size
        uint64_t& w = seen[obj >> 6];
        const uint64_t bit = uint64_t(1) << (obj & 63);
        if (w & bit) return false;
        w |= bit;
        return true;
    }
    std::vector<Step> steps;
    std::optional<CheckFault> fault;

    // The node budget (opts.max_nodes, 0: none): the values a walk of the document as a
    // tree visits (stringify, writ_hash, writ_equal, writ_order), the root and every
    // element, map value, field and column; a shared object once a reach. Counted once
    // an object: `tree` has, for a container (by its word), kOpen while its children
    // are walked, then 1 + the values below it; a reach of one seen before adds those.
    // A reach of an open one is a cycle, a tree without end.
    static constexpr uint64_t kOpen = ~uint64_t(0);
    uint64_t limit = 0;                 // max_nodes, below kOpen - 1
    uint64_t nodes = 1;                 // the root
    std::vector<uint64_t> tree{};
    bool budget() const noexcept { return limit != 0; }
    [[gnu::always_inline]] bool add_nodes(uint64_t n) {
        if (n > limit - nodes) [[unlikely]] return over_budget();
        nodes += n;
        return true;
    }
    [[gnu::cold, gnu::noinline]] bool over_budget() { return fail_with("more than " + std::to_string(limit) + " values as a tree"); }
    // A reach of an object head() has seen: a container's values again, or a cycle.
    bool revisit(size_t obj) {
        if (obj % 8 != 0) return true;                          // a string: none below it
        const uint64_t v = tree[obj >> 3];
        if (v == kOpen) return fail("a cycle");
        return v == 0 || add_nodes(v - 1);                      // 0: not a container
    }

    std::string path() const {
        std::string p = "$";
        for (const Step& st : steps) {
            switch (st.kind) {
                case Step::Index:  p += "[" + std::to_string(st.n) + "]"; break;
                case Step::Key:    p += "."; p.append(st.s, st.len); break;
                case Step::Tag:    p += "<" + std::to_string(st.n) + ">"; break;
                case Step::Slot:   p += "{" + std::to_string(st.n) + "}"; break;
                case Step::Column: p += "(" + std::to_string(st.n) + ")"; break;
            }
        }
        return p;
    }
    [[gnu::cold, gnu::noinline]] bool fail(const char* what) { return fail_with(what); }
    [[gnu::cold, gnu::noinline]] bool fail_with(std::string what) { if (!fault) fault = CheckFault{path(), std::move(what)}; return false; }
    // [off, off + n) inside the image.
    bool in(size_t off, size_t n) const noexcept { return off <= size && n <= size - off; }
    uint64_t u64(size_t off) const noexcept { uint64_t w; std::memcpy(&w, base + off, 8); return w; }
    int64_t  i64(size_t off) const noexcept { return static_cast<int64_t>(u64(off)); }

    // The target offset of a self-relative word at `slot` holding `rel`, or SIZE_MAX.
    size_t target(size_t slot, int64_t rel) const noexcept {
        const int64_t t = static_cast<int64_t>(slot) + rel;
        return (t < 0 || static_cast<uint64_t>(t) >= size) ? SIZE_MAX : static_cast<size_t>(t);
    }

    // 1: null or a sound Pod; 0: a fault; -1: a ref to the object at *t.
    [[gnu::always_inline]] int leaf(size_t slot, size_t* t);
    // 1: sound and whole; 2: seen before; 0: a fault; -1: a container, its code in *code.
    int head(size_t obj, int depth, uint64_t* code);
    // A container's children, one at a time: open() checks what comes before them (the
    // body, sizes, buffers), next() what comes with each (a map's key, the order of an
    // ordered map's keys) and gives its slot and step: 1, or 0 at the end, -1 a fault.
    bool open(Children& ch, size_t obj, uint64_t code);
    [[gnu::always_inline]] int next(Children& ch, int depth, size_t* slot, Step* step);
    // The children's walk: plain recursion for the first levels, then a Deep walk in a
    // HeapStack of its own (walk_deep). One call site of each, so a coroutine's frame
    // holds one container's state, not every kind's.
    bool walk_plain(size_t obj, uint64_t code, int depth);
    [[gnu::noinline]] bool walk_deep(size_t obj, uint64_t code, int depth);
    logos::Deep<bool> walk(logos::HeapStack& hs, size_t obj, uint64_t code, int depth);
    // An out-of-line buffer: the relative pointer at `field`, `n` bytes whose elements
    // are `align` wide (a reader binds a reference to each); its offset in *out.
    bool buffer(size_t field, uint64_t n, size_t* out, size_t align = 8) {
        if (n == 0) { *out = 0; return true; }
        const int64_t rel = i64(field);
        if (rel == 0) return fail("buffer out of bounds");
        const size_t t = target(field, rel);
        if (t == SIZE_MAX || !in(t, n)) return fail("buffer out of bounds");
        if (t % align != 0) return fail("misaligned buffer");
        *out = t;
        return true;
    }
    static Step key(const char* s, size_t len) { return {Step::Key, 0, s, len}; }
    static Step key(const char* s) { return key(s, std::strlen(s)); }
};

inline int Ctx::leaf(size_t slot, size_t* t) {
    const uint64_t w = u64(slot);
    if (w == 0) return 1;                                       // null
    if (w & 1) {                                               // a Pod word
        AnyVal av; std::memcpy(static_cast<void*>(&av), &w, 8);
        return writ_check(av) ? 1 : fail("unknown pod code");
    }
    *t = target(slot, static_cast<int64_t>(w));
    if (*t == SIZE_MAX) return fail("ref out of bounds");
    return -1;
}

int Ctx::head(size_t obj, int depth, uint64_t* out_code) {
    if (opts.max_depth > 0 && depth > opts.max_depth)
        return fail_with("nesting deeper than " + std::to_string(opts.max_depth));
    if (obj < 9) return fail("tag out of bounds");             // the 8-byte header, then at least a tag byte
    const uint8_t b = base[obj - 1];
    uint64_t code = 0;
    if (b == 0 || b > 230) return fail("unknown type code");
    if (b <= 222) code = b;
    else {
        const size_t n = size_t(b) - 222;
        if (obj < 9 + n) return fail("tag out of bounds");
        for (size_t i = 0; i < n; ++i) code |= uint64_t(base[obj - 2 - i]) << (i * 8);
    }
    if (code != tc::STRING && obj % 8 != 0) return fail("misaligned ref");   // a string may sit at any byte
    if (!first_visit(obj)) return 2;                           // shared or cyclic: checked once

    namespace c = tc;
    auto body = [&](size_t n) { return in(obj, n) ? true : fail("body out of bounds"); };
    if (code == c::STRING) {
        if (!in(obj, 1)) return fail("body out of bounds");
        const uint8_t first = base[obj];
        size_t vl = 1; uint64_t len = first;
        if (first >= 249) {
            vl = 1 + size_t(first - 248);
            if (vl > 9 || !in(obj, vl)) return fail("body out of bounds");
            len = 0;
            for (size_t i = 1; i < vl; ++i) len |= uint64_t(base[obj + i]) << ((i - 1) * 8);
        }
        return in(obj + vl, len) ? true : fail("body out of bounds");
    }
    if (code == c::I64 || code == c::U64 || code == c::F32 || code == c::F64) return body(8);
    if (code == c::DECIMAL) return body(16);
    if (code >= c::ARRAY_U8 && code <= c::ARRAY_F64) {
        if (!body(24)) return false;
        const uint64_t n = u64(obj), cap = u64(obj + 8);
        if (n > cap) return fail("size past capacity");
        const uint64_t w = (code == c::ARRAY_U8 || code == c::ARRAY_I8) ? 1
                         : (code == c::ARRAY_U16 || code == c::ARRAY_I16) ? 2
                         : (code == c::ARRAY_U32 || code == c::ARRAY_I32 || code == c::ARRAY_F32) ? 4 : 8;
        if (cap > size / w) return fail("buffer out of bounds");
        size_t d; return buffer(obj + 16, cap * w, &d, w);
    }
    if (code == c::ARRAY || code == c::MAP || code == c::ORDMAP || code == c::TINYMAP
        || (code >= c::MAP_I32 && code <= c::MAP_U64) || code == c::TYPEDVALUE
        || code == c::PARAMETER || code == c::ROW) { *out_code = code; return -1; }
    if (const UserDatatype* dt = find_user_datatype(code)) {   // registered (ADR 0062 R11g)
        uint32_t len = dt->size;
        size_t at = obj;
        if (dt->size == 0) {   // { len, 0 } then the bytes: bounded before `check` reads them
            if (!body(USER_VALUE_HEADER)) return false;
            uint32_t zero;
            std::memcpy(&len, base + obj, 4); std::memcpy(&zero, base + obj + 4, 4);
            if (zero != 0 || len > USER_VALUE_MAX) return fail("user value header");
            at = obj + USER_VALUE_HEADER;
        }
        if (!in(at, len)) return fail("body out of bounds");
        const char* why = dt->check ? dt->check(base + at, len) : nullptr;
        return why ? fail(why) : true;
    }
    if (code >= 129) {                                         // a user datatype: the hook, or opaque
        if (!opts.hook) return true;
        const char* why = opts.hook(opts.hook_ctx, code, base + obj, size - obj);
        return why ? fail(why) : true;
    }
    return fail("unknown type code");
}

bool Ctx::open(Children& ch, size_t obj, uint64_t code) {
    namespace c = tc;
    auto body = [&](size_t n) { return in(obj, n) ? true : fail("body out of bounds"); };
    ch.obj = obj;
    if (code == c::ARRAY) {
        ch.kind = Children::Array;
        if (!body(24)) return false;
        const uint64_t n = u64(obj), cap = u64(obj + 8);
        if (n > cap) return fail("size past capacity");
        if (cap > size / 8) return fail("buffer out of bounds");
        ch.n = n;
        return buffer(obj + 16, cap * 8, &ch.d);
    }
    if (code == c::MAP) {
        ch.kind = Children::Map;
        if (!body(24)) return false;
        const int64_t n = i64(obj), cap = i64(obj + 8);
        if (n < 0 || cap < 0 || n > cap) return fail("size past capacity");
        if (uint64_t(cap) > size / 16) return fail("buffer out of bounds");
        // A lookup probes from the key's hash, masked by cap - 1, to an empty slot: so
        // cap is a power of two, and a slot is free (put grows past a load of 0.75).
        // count is the number of keys, which put trusts to decide when to grow.
        if (cap & (cap - 1)) return fail("map capacity not a power of two");
        ch.n = uint64_t(cap);                                   // every slot, live or not
        if (!buffer(obj + 16, uint64_t(cap) * 16, &ch.d)) return false;
        int64_t live = 0;
        for (int64_t i = 0; i < cap; ++i) live += u64(ch.d + size_t(i) * 16) != 0;
        if (live != n) return fail("map size not its keys");
        if (cap > 0 && n == cap) return fail("map with no free slot");
        return true;
    }
    if (code == c::ORDMAP) {   // {count, cap, data, flags}: entries [0, count) all live, keys strings
        ch.kind = Children::OrdMap;
        if (!body(32)) return false;
        const int64_t n = i64(obj), cap = i64(obj + 8);
        if (n < 0 || cap < 0 || n > cap) return fail("size past capacity");
        if (uint64_t(cap) > size / 16) return fail("buffer out of bounds");
        ch.fl = u64(obj + 24);
        if (ch.fl & ~uint64_t(1)) return fail("unknown ordered map flags");
        ch.n = uint64_t(n);
        return buffer(obj + 16, uint64_t(cap) * 16, &ch.d);
    }
    if (code == c::TINYMAP) {
        ch.kind = Children::TinyMap;
        if (!body(24)) return false;
        const uint64_t h = u64(obj);
        const uint64_t bm = h & ((1ull << 52) - 1), cap = (h >> 52) & 0x3F, n = (h >> 58) & 0x3F;
        if (n > cap || uint64_t(__builtin_popcountll(bm)) != n) return fail("size past capacity");
        ch.bm = bm;
        return buffer(obj + 16, cap * 8, &ch.d);
    }
    if (code >= c::MAP_I32 && code <= c::MAP_U64) {
        ch.kind = Children::TypedMap;
        if (!body(32)) return false;
        const int64_t n = i64(obj), cap = i64(obj + 8);
        if (n < 0 || cap < 0 || n > cap) return fail("size past capacity");
        const uint64_t kw = (code == c::MAP_I32 || code == c::MAP_U32) ? 4 : 8;
        if (uint64_t(cap) > size / 8) return fail("buffer out of bounds");
        size_t dk;
        if (!buffer(obj + 16, uint64_t(cap) * kw, &dk, kw) || !buffer(obj + 24, uint64_t(cap) * 8, &ch.d)) return false;
        ch.n = uint64_t(n);
        return true;
    }
    if (code == c::TYPEDVALUE) { ch.kind = Children::TypedValue; return body(24); }
    if (code == c::PARAMETER) {
        ch.kind = Children::Parameter;
        if (!body(16)) return false;
        const uint64_t nw = u64(obj);
        const size_t nt = (nw == 0 || (nw & 1)) ? SIZE_MAX : target(obj, static_cast<int64_t>(nw));
        if (nt == SIZE_MAX || nt < 9 || base[nt - 1] != c::STRING) {
            steps.push_back(key("name")); fail("parameter name not a string"); steps.pop_back(); return false;
        }
        return true;
    }
    if (code == c::ROW) {
        ch.kind = Children::Row;
        if (!body(8)) return false;
        const uint64_t a0 = u64(obj);
        const int64_t span = int64_t((a0 >> 48) & 0xFFFF);
        const int64_t atoms = span <= 48 ? 1 : 1 + ((span - 48) + 63) / 64;
        if (!body(size_t(atoms) * 8)) return false;
        int64_t count = __builtin_popcountll(a0 & 0x0000FFFFFFFFFFFFull);
        for (int64_t k = 1; k < atoms; ++k) count += __builtin_popcountll(u64(obj + size_t(k) * 8));
        if (!body(size_t(atoms + count) * 8)) return false;
        ch.n = uint64_t(span); ch.atoms = atoms;
        return true;
    }
    return fail("unknown type code");                           // head() sends containers alone
}

inline int Ctx::next(Children& ch, int depth, size_t* slot, Step* step) {
    switch (ch.kind) {
    case Children::Array:
    case Children::TypedMap:
        if (ch.i >= ch.n) return 0;
        *slot = ch.d + ch.i * 8; *step = {ch.kind == Children::Array ? Step::Index : Step::Slot, ch.i}; ++ch.i;
        return 1;
    case Children::Map:
    case Children::OrdMap: {
        const bool ord = ch.kind == Children::OrdMap;
        for (; ch.i < ch.n; ++ch.i) {
            const size_t ks = ch.d + size_t(ch.i) * 16;
            const uint64_t kw = u64(ks);
            if (kw == 0 && !ord) continue;                      // a free slot of a hash map
            if (kw == 0 || (kw & 1)) return -int(!fail("map key not a string"));
            const size_t kt = target(ks, static_cast<int64_t>(kw));
            if (kt == SIZE_MAX || kt < 9 || base[kt - 1] != tc::STRING) return -int(!fail("map key not a string"));
            uint64_t kc;
            if (head(kt, depth + 1, &kc) == 0) return -1;
            // the key text, bounds already checked by head()
            const uint8_t first = base[kt];
            size_t vl = 1; uint64_t len = first;
            if (first >= 249) { vl = 1 + size_t(first - 248); len = 0; for (size_t j = 1; j < vl; ++j) len |= uint64_t(base[kt + j]) << ((j - 1) * 8); }
            const std::string_view k(reinterpret_cast<const char*>(base + kt + vl), len);
            if (ord) {
                if ((ch.fl & 1) && ch.i && (ch.prev.size() > k.size() || (ch.prev.size() == k.size() && ch.prev >= k)))
                    return -int(!fail("ordered map keys not in jsonb order"));
                ch.prev = k;
            }
            *slot = ks + 8; *step = key(k.data(), k.size()); ++ch.i;
            return 1;
        }
        return 0;
    }
    case Children::TinyMap:
        for (; ch.i < 52; ++ch.i)
            if (ch.bm & (1ull << ch.i)) {
                *slot = ch.d + ch.pos * 8; *step = {Step::Tag, ch.i}; ++ch.pos; ++ch.i;
                return 1;
            }
        return 0;
    case Children::TypedValue: {
        static const char* const f[] = {"type", "params", "init"};
        if (ch.i >= 3) return 0;
        *slot = ch.obj + ch.i * 8; *step = key(f[ch.i]); ++ch.i;
        return 1;
    }
    case Children::Parameter: {
        static const char* const f[] = {"name", "value"};
        if (ch.i >= 2) return 0;
        *slot = ch.obj + ch.i * 8; *step = key(f[ch.i]); ++ch.i;
        return 1;
    }
    case Children::Row:
        for (; ch.i < ch.n; ++ch.i) {                           // its present columns in order
            const uint64_t col = ch.i;
            const uint64_t k = col < 48 ? 0 : 1 + (col - 48) / 64;
            const uint64_t bit = 1ull << (col < 48 ? col : (col - 48) % 64);
            if (u64(ch.obj + size_t(k) * 8) & bit) {
                *slot = ch.obj + size_t(ch.atoms + int64_t(ch.pos)) * 8; *step = {Step::Column, col}; ++ch.pos; ++ch.i;
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

// The first kPlainLevels levels are plain recursion: a shallow image, most of them,
// pays nothing for frames in the heap (a Deep call costs about 230 instructions), and
// the thread's stack holds at most kPlainLevels frames of walk_plain, whatever the
// image. Below them a Deep walk goes on in a HeapStack of its own.
constexpr int kPlainLevels = 64;

// A child, one level down: its leaf and head here, its walk a call. The step stays
// pushed while the child is checked, so a fault's path, and the stack limit's, ends at
// it. WALK_RETURN is return or co_return, WALK_DESCEND the call. With a node budget the
// child is a value more, and the container's own count is kept when its walk ends.
#define WALK_CHILDREN()                                                        \
    Children ch;                                                               \
    if (!open(ch, obj, code)) WALK_RETURN false;                               \
    const uint64_t start = nodes;                                              \
    if (budget()) tree[obj >> 3] = kOpen;                                      \
    for (;;) {                                                                 \
        size_t slot = 0; Step st{Step::Index};                                 \
        const int r = next(ch, depth, &slot, &st);                             \
        if (r < 0) WALK_RETURN false;                                          \
        if (r == 0) {                                                          \
            if (budget()) tree[obj >> 3] = nodes - start + 1;                  \
            WALK_RETURN true;                                                  \
        }                                                                      \
        steps.push_back(st);                                                   \
        bool ok = true;                                                        \
        size_t t = 0; uint64_t cc = 0;                                         \
        const int l = leaf(slot, &t);                                          \
        if (l == 0) ok = false;                                                \
        else if (budget() && !add_nodes(1)) ok = false;                        \
        else if (l < 0) {                                                      \
            const int h = head(t, depth + 1, &cc);                             \
            if (h == 0) ok = false;                                            \
            else if (h < 0) ok = WALK_DESCEND(t, cc);                          \
            else if (h == 2 && budget()) ok = revisit(t);                      \
        }                                                                      \
        steps.pop_back();                                                      \
        if (!ok) WALK_RETURN false;                                            \
    }

#define WALK_RETURN return
#define WALK_DESCEND(T, CODE) (depth + 1 < kPlainLevels ? walk_plain(T, CODE, depth + 1) : walk_deep(T, CODE, depth + 1))
bool Ctx::walk_plain(size_t obj, uint64_t code, int depth) { WALK_CHILDREN() }
#undef WALK_RETURN
#undef WALK_DESCEND

#define WALK_RETURN co_return
#define WALK_DESCEND(T, CODE) co_await walk(hs, T, CODE, depth + 1)
logos::Deep<bool> Ctx::walk(logos::HeapStack& hs, size_t obj, uint64_t code, int depth) { WALK_CHILDREN() }
#undef WALK_RETURN
#undef WALK_DESCEND
#undef WALK_CHILDREN

bool Ctx::walk_deep(size_t obj, uint64_t code, int depth) {
    // The first frames fit here and take nothing from the heap.
    alignas(logos::HeapStack::Align) std::byte first[4096];
    logos::HeapStack hs(std::span<std::byte>(first), opts.stack_limit);
    const std::optional<bool> ok = walk(hs, obj, code, depth).run();
    if (!ok) return fail("nesting past the stack limit");
    return *ok;
}

} // namespace

std::optional<CheckFault> check_image(std::span<const uint8_t> image, const ImageCheckOpts& opts) noexcept {
    if (image.size() < 8 || image.size() % 8 != 0) return CheckFault{"$", "image not whole words"};
    Ctx c{image.data(), image.size(), opts, std::vector<uint64_t>((image.size() + 63) / 64), {}, std::nullopt};
    if (opts.max_nodes) {
        c.limit = std::min(opts.max_nodes, Ctx::kOpen - 2);
        c.tree.resize(image.size() / 8);
    }
    size_t t = 0; uint64_t code = 0;
    if (c.leaf(0, &t) < 0 && c.head(t, 0, &code) < 0) c.walk_plain(t, code, 0);
    return c.fault;
}

std::optional<CheckFault> check_image(const WritCtr& doc, const ImageCheckOpts& opts) noexcept {
    if (doc.arena().chunk_count() != 1) return CheckFault{"$", "not a single image"};
    return check_image(std::span<const uint8_t>(doc.blob_data(), doc.blob_size()), opts);
}

} // namespace logos::writ
