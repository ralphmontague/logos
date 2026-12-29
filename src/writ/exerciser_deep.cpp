// Logos project — https://github.com/victor-smirnov/logos
//
// Writ's walks as deep as their data (series writ-heap-stack): below their first
// levels they go on a stack in the heap (logos/core/heap_stack.hpp), so a document
// 100,000 deep is copied on a thread of 64 KiB of stack; a limit in bytes
// (stack_limit) or of depth (max_depth) refuses it as too_deep. Equality, order, hash,
// check, the binary codec and stringify keep the depth of Writ/Logos (4096, where a
// cycle ends), their walks in the heap below their first levels too. check_image's are in writ_exerciser_image_check.
#include <logos/writ/binary_codec.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/image_check.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/stringify.hpp>
#include <logos/writ/view.hpp>

#include <pthread.h>

#include <cstdio>

using namespace logos::writ;

namespace {
int fails = 0;
void expect(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++fails; }
    else std::printf("  [ok] %s\n", what);
}
template <typename F> void on_small_stack(F f) {
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 64 * 1024);
    pthread_t t;
    pthread_create(&t, &a, [](void* p) -> void* { (*static_cast<F*>(p))(); return nullptr; }, &f);
    pthread_join(t, nullptr); pthread_attr_destroy(&a);
}
// n arrays of one element in one another, the last holding 7.
WritCtr chain(int n) {
    auto d = WritCtr::make(64 * size_t(n) + 4096).value();
    AnyVal v = AnyVal::from_value(int32_t(7));
    for (int i = 0; i < n; ++i) { auto a = d.make_array(1).value(); a.push_back(v).value(); v = a.to_anyval(); }
    d.set_root(v);
    return d;
}
// How many arrays down to the 7 (-1: not that shape).
long depth_of(AnyVal v, MemHolder* h) {
    long n = 0;
    Object o(v, h);
    while (o.is_array()) { o = Object(o.as_array().get(0), h); ++n; }
    return o.tagged().is_pod() ? n : -1;
}
}

int main() {
    const auto deep = chain(100000);

    {   // compactify and clone, on a thread of 64 KiB of stack
        logos::expected<WritCtr> c = std::unexpected(logos::err(ErrCode::too_deep));
        on_small_stack([&] { c = compactify(deep); });
        expect(c && depth_of(c->root(), c->holder()) == 100000, "compactify copies a chain of 100,000 on 64 KiB of the thread's stack");
        expect(c && !check_image(*c), "and its image is sound");
        logos::expected<ClonedDoc> k = std::unexpected(logos::err(ErrCode::too_deep));
        on_small_stack([&] { k = clone(deep.root()); });
        expect(k && depth_of(k->root, k->holder) == 100000, "clone copies it too");
        if (k) k->holder->unref();
        auto dst = WritCtr::make(1 << 20).value();
        bool failed = true; int depth = -1; long got = -1;
        on_small_stack([&] {
            DeepCopyState s(dst.holder());
            const AnyVal r = deep_copy_anyval(deep.root(), s);
            failed = s.failed; depth = s.depth; got = depth_of(r, dst.holder());
        });
        expect(!failed && depth == 0 && got == 100000, "deep_copy_anyval too, its depth back at 0");
    }
    {   // the limits
        CompactifyOpts o; o.stack_limit = 1 << 20;
        logos::expected<WritCtr> c = WritCtr::make(64);
        on_small_stack([&] { c = compactify(deep, o); });
        expect(!c && c.error().code() == uint64_t(ErrCode::too_deep), "a stack_limit of 1 MiB refuses it, too_deep");
        CompactifyOpts m; m.max_depth = 4096;
        expect(compactify(chain(4096), m).has_value(), "max_depth 4096 copies 4096 arrays in one another");
        auto r = compactify(chain(4097), m);
        expect(!r && r.error().code() == uint64_t(ErrCode::too_deep), "and refuses 4097, too_deep");
        expect(compactify(chain(4097)).has_value(), "without max_depth 4097 are copied");
    }
    {   // equality, order, hash and check of 4000 levels, on 64 KiB of stack
        const auto a = chain(4000);
        auto b = compactify(a).value();
        bool eq = false, ne = true, chk = false, ord = false, past = true; uint64_t ha = 0, hb = 1;
        on_small_stack([&] {
            eq = writ_equal(a.root(), b.root());
            const auto c = chain(3999);
            ne = writ_equal(a.root(), c.root());
            chk = writ_check(a.root());
            const auto o = writ_order(a.root(), b.root());
            ord = o && *o == 0;
            ha = writ_hash(a.root()); hb = writ_hash(b.root());
            past = writ_check(chain(5000).root());
        });
        expect(eq && !ne, "writ_equal of 4000 levels on 64 KiB of stack: equal to its copy, not to 3999");
        expect(ord, "writ_order of 4000 levels: 0 with its copy");
        expect(ha == hb, "writ_hash of 4000 levels: its copy's");
        expect(chk && !past, "writ_check of 4000 levels: sound; 5000 past its depth, as Writ/Logos");
    }
    {   // the binary codec, 4096 levels on 64 KiB of stack; a stream of 100,000 refused
        const auto a = chain(4096);
        bool round = false, past = false, refused = false;
        on_small_stack([&] {
            auto e = binary_encode(a);
            auto d = e ? binary_decode(e->data(), e->size()) : logos::expected<WritCtr>(std::unexpected(logos::err(ErrCode::parse_error)));
            round = d && writ_equal(a.root(), d->root());
            past = !binary_encode(chain(4097)).has_value();
            std::vector<uint8_t> s;
            for (int i = 0; i < 100000; ++i) { s.push_back(2); s.push_back(uint8_t(tc::ARRAY)); s.push_back(1); }
            s.push_back(0);
            refused = !binary_decode(s.data(), s.size()).has_value();
        });
        expect(round, "binary_encode and binary_decode of 4096 levels on 64 KiB of stack: the same value");
        expect(past && refused, "4097 levels are not encoded, a stream of 100,000 is not decoded, as Writ/Logos");
    }
    {   // stringify, 4096 levels on 64 KiB of stack; deeper is `null`
        std::string t, u;
        on_small_stack([&] { t = stringify(chain(4096)); u = stringify(chain(5000)); });
        expect(t == std::string(4096, '[') + "7" + std::string(4096, ']'), "stringify of 4096 levels on 64 KiB of stack: the whole text");
        expect(u == std::string(4097, '[') + "null" + std::string(4097, ']'), "past 4096 levels a subtree is null, as Writ/Logos");
    }
    {   // an array that holds itself: the copy holds itself
        auto d = WritCtr::make(4096).value();
        auto a = d.make_array(2).value();
        a.push_back(AnyVal::from_value(int32_t(1))).value();
        a.push_back(a.to_anyval()).value();
        d.set_root(a.to_anyval());
        auto c = compactify(d);
        bool self = false;
        if (c) {
            Object o(c->root(), c->holder());
            self = o.is_array() && o.as_array().get(1).resolve() == o.tagged().resolve();
        }
        expect(self, "an array that holds itself is copied once, and the copy holds itself");
    }
    if (fails) { std::printf("writ_exerciser_deep: %d failed\n", fails); return 1; }
    std::printf("=== all tests passed ===\n");
    return 0;
}
