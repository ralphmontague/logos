// Logos project — https://github.com/victor-smirnov/logos
//
// ADR 0062 R7f: Writ/C++ check_image over the cases of the Writ/Logos fixture
// writ_r7_image_check (a user datatype with and without a hook, images not whole
// words, chains of 4096..4098 arrays), built from the same bytes; its lines are
// compared with that fixture's .expected, the chains with max_depth 4096 (Writ/Logos
// has that limit fixed). Plus, C++ alone: the WritCtr overload (a sound compactified
// document passes, a multi-chunk one is "not a single image"); the walk in a heap
// stack (series writ-heap-stack): without max_depth a chain of 100,000 arrays is
// sound, checked on a thread of 64 KiB of stack; a small stack_limit refuses it,
// with the path to where it stopped; max_depth refuses past its depth. Cycles and
// shared objects are sound, each object checked once. The node budget (max_nodes):
// values as a tree, a shared object at each reach, counted in one pass (a ladder of 64
// arrays, 3 KiB, is 2^65 values), cycles refused with it, overlapping buffers counted
// by their values; a compactified tree reaches no object twice and is within its words. Buffers out of their elements'
// alignment and hash maps a lookup would never leave (series image-check-maps, from
// Memoria's reproducers) are in the fixture's cases, and so is a lookup and a put
// on a map with no free slot read without the check: both end.
#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/image_check.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/text_parser.hpp>

#include <pthread.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace logos::writ;

namespace {
std::string out;
void put(std::vector<uint8_t>& b, size_t off, uint64_t w) { std::memcpy(b.data() + off, &w, 8); }
void show(const std::string& name, const std::optional<CheckFault>& f) {
    char line[256];
    if (!f) std::snprintf(line, sizeof line, "%s: sound\n", name.c_str());
    else if (f->path.size() > 40) std::snprintf(line, sizeof line, "%s: path of %zu bytes: %s\n", name.c_str(), f->path.size(), f->what.c_str());
    else std::snprintf(line, sizeof line, "%s: %s: %s\n", name.c_str(), f->path.c_str(), f->what.c_str());
    out += line;
}
const char* refuse_200(void*, uint64_t code, const uint8_t*, size_t avail) { return code == 200 && avail >= 8 ? "user datum refused" : nullptr; }
const char* accept_all(void*, uint64_t, const uint8_t*, size_t) { return nullptr; }
std::string slurp(const char* p) { std::ifstream f(p); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }
// The root, then n arrays of one element in one another, the last holding null.
std::vector<uint8_t> chain(size_t n) {
    std::vector<uint8_t> c(8 + 40 * n, 0);
    put(c, 0, 16);
    for (size_t k = 0; k < n; ++k) {
        const size_t obj = 16 + 40 * k;
        c[obj - 1] = 100;
        put(c, obj, 1); put(c, obj + 8, 1); put(c, obj + 16, 8); put(c, obj + 24, k + 1 < n ? 16 : 259);
    }
    return c;
}
// The root, then n arrays of two elements in one another, both the next array, the
// last holding two nulls: 8 + 48 n bytes, 2^(n+1) - 1 values as a tree.
std::vector<uint8_t> ladder(size_t n) {
    std::vector<uint8_t> c(8 + 48 * n, 0);
    put(c, 0, 16);
    for (size_t k = 0; k < n; ++k) {
        const size_t obj = 16 + 48 * k;
        c[obj - 1] = 100;
        put(c, obj, 2); put(c, obj + 8, 2); put(c, obj + 16, 8);
        if (k + 1 < n) { put(c, obj + 24, 24); put(c, obj + 32, 16); }
    }
    return c;
}
// The root array of k arrays, each a different object, all of whose buffers are one
// buffer of n nulls: no object is reached twice, yet k * n + k + 1 values as a tree.
std::vector<uint8_t> one_buffer(size_t k, size_t n) {
    const size_t root = 16, slots = root + 24, arrays = slots + 8 * k + 8, buf = arrays + 32 * k;
    std::vector<uint8_t> c(buf + 8 * n, 0);
    put(c, 0, root);
    c[root - 1] = 100;
    put(c, root, k); put(c, root + 8, k); put(c, root + 16, slots - (root + 16));
    for (size_t i = 0; i < k; ++i) {
        const size_t a = arrays + 32 * i;
        put(c, slots + 8 * i, a - (slots + 8 * i));
        c[a - 1] = 100;
        put(c, a, n); put(c, a + 8, n); put(c, a + 16, buf - (a + 16));
    }
    return c;
}
// writ_r7_image_check's map_image and buffer_image, byte for byte.
std::vector<uint8_t> map_image(size_t cap, size_t keys, uint64_t count) {
    const size_t at = 40 + 16 * cap;
    std::vector<uint8_t> b(at + 16 * keys, 0);
    put(b, 0, 16); b[15] = 101;
    put(b, 16, count); put(b, 24, cap); put(b, 32, 8);
    for (size_t i = 0; i < keys; ++i) {
        const size_t slot = 40 + 16 * i, k = at + 16 * i + 8;
        b[k - 1] = 130; b[k] = 1; b[k + 1] = uint8_t('a' + i);
        put(b, slot, k - slot); put(b, slot + 8, 259);
    }
    return b;
}
std::vector<uint8_t> buffer_image(size_t size, uint64_t rel) {
    std::vector<uint8_t> b(size, 0);
    put(b, 0, 16); put(b, 32, rel);
    return b;
}
template <typename F> void on_small_stack(F f) {
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 64 * 1024);
    pthread_t t;
    pthread_create(&t, &a, [](void* p) -> void* { (*static_cast<F*>(p))(); return nullptr; }, &f);
    pthread_join(t, nullptr); pthread_attr_destroy(&a);
}
int fails = 0;
void expect(bool ok, const char* what) { if (!ok) { std::printf("FAIL: %s\n", what); ++fails; } }
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::vector<uint8_t> u(24, 0);
    put(u, 0, 16); u[15] = 200; put(u, 16, 42);
    show("user datum, no hook", check_image(u));
    show("user datum, refusing hook", check_image(u, ImageCheckOpts{refuse_200, nullptr}));
    show("user datum, accepting hook", check_image(u, ImageCheckOpts{accept_all, nullptr}));
    show("12 bytes", check_image(std::vector<uint8_t>(12, 0)));
    show("0 bytes", check_image(std::span<const uint8_t>()));
    for (size_t n = 4096; n <= 4098; ++n) {
        ImageCheckOpts o; o.max_depth = 4096;
        show("chain of " + std::to_string(n), check_image(chain(n), o));
    }
    {
        auto a = buffer_image(56, 12);
        a[15] = 100; put(a, 16, 1); put(a, 24, 1); put(a, 44, 259);
        show("array, buffer at 44", check_image(a));
        auto t = buffer_image(48, 10);
        t[15] = 224; t[14] = 0x37; t[13] = 0x08; put(t, 16, 1); put(t, 24, 1);
        show("u32 array, buffer at 42", check_image(t));
        put(t, 32, 12);
        show("u32 array, buffer at 44", check_image(t));
        auto m = buffer_image(56, 12);
        m[15] = 98; put(m, 16, 1ull | (1ull << 52) | (1ull << 58)); put(m, 44, 259);
        show("tiny map, buffer at 44", check_image(m));
        show("map of 4 slots, 3 keys, count 3", check_image(map_image(4, 3, 3)));
        show("map of 4 slots, 3 keys, count 1", check_image(map_image(4, 3, 1)));
        show("map of 4 slots, 4 keys, count 1", check_image(map_image(4, 4, 1)));
        show("map of 4 slots, 4 keys, count 4", check_image(map_image(4, 4, 4)));
        show("map of 3 slots, 2 keys, count 2", check_image(map_image(3, 2, 2)));
    }

    // A map with no free slot, read without the check (from_bytes trusts it): a
    // lookup of an absent key ends, none; a put of a new key grows the map. Its line
    // is the fixture's last; the 8 slots are C++'s alone (Logos keeps cap private).
    {
        auto img = map_image(4, 4, 1);
        auto d = WritCtr::from_bytes(img.data(), img.size(), ArenaMode::MultiChunk);   // grows without moving
        expect(bool(d), "the full map reads");
        if (d) {
            auto mv = d->root_object().as_map();
            expect(mv.get("zz").is_null() && !mv.has("zz"), "an absent key in a full map: none, and the lookup ends");
            expect(!mv.get("c").is_null(), "a present key in a full map is found");
            const bool absent = mv.get("zz").is_null();
            auto* om = reinterpret_cast<ObjectMap*>(const_cast<uint8_t*>(d->root().resolve()));
            const bool put_ok = om->put("zz", AnyVal::from_value(int32_t(5)), d->arena()).has_value();
            expect(put_ok && om->capacity() == 8, "a new key put into a full map grows it to 8 slots");
            const bool kept = !om->get("a").is_null() && !om->get("b").is_null() && !om->get("c").is_null() && !om->get("d").is_null();
            out += std::format("full map: absent key none {}, set zz {}, a..d kept {}\n", absent,
                               Object(om->get("zz"), d->holder()).as_i64().value_or(0), kept);
        }
    }

    // C++-only: the heap stack and its limits.
    expect(!check_image(chain(4098)), "without max_depth a chain of 4098 is sound");
    {
        const auto deep = chain(100000);
        std::optional<CheckFault> f = CheckFault{"", "not run"};
        on_small_stack([&] { f = check_image(deep); });
        expect(!f, "a chain of 100,000 is sound, on 64 KiB of the thread's stack");
        ImageCheckOpts o; o.stack_limit = 1 << 20;
        on_small_stack([&] { f = check_image(deep, o); });
        expect(f && f->what == "nesting past the stack limit", "a stack_limit of 1 MiB refuses a chain of 100,000");
        expect(f && f->path.size() > 3000 && f->path.size() < 3 * 100000 && f->path.rfind("$[0][0][0]", 0) == 0
               && f->path.find_first_not_of("[0]", 1) == std::string::npos, "the limit's path goes down the chain to where it stopped");
        ImageCheckOpts d; d.max_depth = 10;
        f = check_image(chain(12), d);
        expect(f && f->what == "nesting deeper than 10", "max_depth 10 refuses a chain of 12");
        expect(!check_image(chain(11), d), "max_depth 10 lets a chain of 11 pass");
    }
    {   // An array that holds itself, and one whose two elements are one array: each
        // object is checked once, so both are sound.
        std::vector<uint8_t> cyc(48, 0);
        put(cyc, 0, 16); cyc[15] = 100;
        put(cyc, 16, 1); put(cyc, 24, 1); put(cyc, 32, 8); put(cyc, 40, uint64_t(-24));
        expect(!check_image(cyc), "an array that holds itself is sound");
        std::vector<uint8_t> two(88, 0);
        put(two, 0, 16); two[15] = 100;
        put(two, 16, 2); put(two, 24, 2); put(two, 32, 8); put(two, 40, 24); put(two, 48, 16);
        two[63] = 100;
        expect(!check_image(two), "an array whose two elements are one array is sound");
        two[63] = 0;
        auto f = check_image(two);
        expect(f && f->what == "unknown type code" && f->path == "$[0]", "the shared one is checked: a bad tag is found at its first reach");
    }
    {   // The node budget (max_nodes): values as a tree, a shared object at each reach.
        ImageCheckOpts b;
        b.max_nodes = 15;
        expect(!check_image(ladder(3), b), "a ladder of 3 is 15 values as a tree: within 15");
        b.max_nodes = 14;
        auto f = check_image(ladder(3), b);
        expect(f && f->what == "more than 14 values as a tree" && f->path == "$[1]",
               "a ladder of 3 is more than 14, refused where the count passes it");
        expect(!check_image(ladder(3)), "without a budget the ladder is sound");
        const auto tall = ladder(64);                   // 3 KiB, 2^65 - 1 values
        b.max_nodes = uint64_t(1) << 24;
        f = check_image(tall, b);
        expect(f && f->what == "more than 16777216 values as a tree", "a ladder of 64 passes 2^24 (and is refused at once)");
        b.max_nodes = ~uint64_t(0);
        f = check_image(tall, b);
        expect(f && f->what.find("values as a tree") != std::string::npos, "and the largest budget: the count does not wrap");
        b.max_nodes = (uint64_t(1) << 63) - 1;
        expect(!check_image(ladder(62), b), "a ladder of 62 is 2^63 - 1 values: within it, counted in one pass");

        std::vector<uint8_t> cyc(48, 0);                // an array that holds itself
        put(cyc, 0, 16); cyc[15] = 100;
        put(cyc, 16, 1); put(cyc, 24, 1); put(cyc, 32, 8); put(cyc, 40, uint64_t(-24));
        b.max_nodes = 1000;
        f = check_image(cyc, b);
        expect(f && f->what == "a cycle" && f->path == "$[0]", "with a budget a cycle is refused, where it closes");

        const auto ob = one_buffer(100, 100);           // no object twice, 10,101 values
        b.max_nodes = 10101;
        expect(!check_image(ob, b), "arrays over one buffer: 10,101 values, within 10,101");
        b.max_nodes = 10100;
        expect(bool(check_image(ob, b)), "and refused at 10,100: values are counted, not objects");

        // A document of no shared object is within its words: a value a slot.
        auto tree = text_parse(R"({"a": [1, "two", {"b": null, "c": [true, 2.5]}], "d": [[], {}]})");
        expect(bool(tree), "the tree parses");
        if (tree) {
            bool twice = true;
            CompactifyOpts co; co.reached_twice = &twice;
            auto ti = compactify(*tree, co);
            expect(bool(ti) && !twice, "the tree compactifies, reaching no object twice");
            if (ti) {
                b.max_nodes = ti->blob_size() / 8 + 1;
                expect(!check_image(*ti, b), "a tree is within its words + 1");
                b.max_nodes = 12;
                expect(!check_image(*ti, b), "this one is 12 values");
                b.max_nodes = 11;
                expect(bool(check_image(*ti, b)), "and not 11");
            }
        }
        {   // A copy of a shared object says so.
            bool twice = false;
            auto sh = WritCtr::make(256);
            if (sh) {
                Arena& a = sh->arena();
                auto in = ObjectArray::create(a, 1);
                auto top = ObjectArray::create(a, 2);
                if (in && top) {
                    (void)(*in)->push_back(AnyVal::pod(1, tc::WA_I56), a);
                    AnyVal r; r.set_ref(*in);
                    (void)(*top)->push_back(r, a);
                    (void)(*top)->push_back(r, a);
                    AnyVal root; root.set_ref(*top);
                    sh->set_root(root);
                    CompactifyOpts co; co.reached_twice = &twice;
                    (void)compactify(*sh, co);
                }
            }
            expect(twice, "a copy of an array whose two elements are one array reached it twice");
        }
    }
    if (fails) return 6;

    // C++-only: the WritCtr overload.
    auto src = text_parse(R"({"a": [1, "two", {"b": null}], "c": 2.5})");
    if (!src) return 3;
    auto imm = compactify(*src);
    if (!imm || check_image(*imm)) { std::printf("FAIL: a compactified document is not sound\n"); return 4; }
    auto multi = WritCtr::make(64);
    for (int i = 0; multi && i < 64; ++i) (void)multi->make_string("long enough to need a second chunk");
    auto mf = check_image(*multi);
    if (!mf || mf->what != "not a single image") { std::printf("FAIL: a multi-chunk document\n"); return 5; }

    const std::string expected = slurp(argv[1]), head = "exit: 0\nstdout:\n";
    if (expected.rfind(head, 0) != 0 || expected.substr(head.size()) != out) {
        std::printf("writ_exerciser_image_check: differs from Writ/Logos\n--- C++:\n%s--- Logos:\n%s", out.c_str(), expected.c_str());
        return 1;
    }
    std::printf("writ_exerciser_image_check: ok, %zu bytes alike\n", out.size());
    return 0;
}
