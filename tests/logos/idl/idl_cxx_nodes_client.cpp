// Documents of schemas exported with no interface, both ways (the Logos side:
// tests/logos/idl/idl_cxx_nodes.logos). `Expr` is a sum over schemas whose
// variants hold `WRef<Expr>` edges; the generated getters and setters of those
// fields read and write the sum. Each line printed is checked against
// tests/logos/idl/idl_cxx_nodes.expected (values derived by hand, noted per line).
#include "idl_cxx_nodes.hpp"

// The probe a consumer tests before compiling views generated since 0.199.0, which
// call idl::set_field and TinyMapView::at (runtime.hpp).
#if !defined(LOGOS_IDL_FIELD_SLOTS) || LOGOS_IDL_FIELD_SLOTS != 1
#error "logos/idl/runtime.hpp does not announce LOGOS_IDL_FIELD_SLOTS"
#endif

#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

extern "C" int64_t idl_nodes_build(uint8_t* out, size_t cap);
extern "C" int64_t idl_nodes_eval(const uint8_t* img, size_t len);

namespace {

using idl_nodes::Expr;
using logos::idl::overloaded;

// The tree as text: one handler per variant (the visit is exhaustive).
std::string show(const Expr& e) {
    return e.visit(overloaded{
        [](const idl_nodes::Num& n) { return std::to_string(n.v()); },
        [](const idl_nodes::Add& a) { return "(" + show(a.l()) + " + " + show(a.r()) + ")"; },
        [](const idl_nodes::Neg& g) { return "-" + show(g.e()); },
    });
}

int64_t eval(const Expr& e) {
    return e.visit(overloaded{
        [](const idl_nodes::Num& n) { return n.v(); },
        [](const idl_nodes::Add& a) { return eval(a.l()) + eval(a.r()); },
        [](const idl_nodes::Neg& g) { return -eval(g.e()); },
    });
}

// The same over the borrowed views (LOGOS_IDL_BORROWED_VIEWS): no ref on the document
// per node. `refs` is the document's count, checked unchanged at every leaf.
int32_t g_refs = 0;
bool g_refs_moved = false;
int64_t eval_ref(const Expr::Ref& e) {
    return e.visit(overloaded{
        [](const idl_nodes::Num::Ref& n) {
            if (n.idl_map_.holder()->use_count() != g_refs) g_refs_moved = true;
            return n.v();
        },
        [](const idl_nodes::Add::Ref& a) { return eval_ref(a.l()) + eval_ref(a.r()); },
        [](const idl_nodes::Neg::Ref& g) { return -eval_ref(g.e()); },
    });
}

}  // namespace

int main() {
    // The tree the Logos side built, read from its image: ((1 + -2) + 40) = 39.
    std::vector<uint64_t> buf(1024);
    const int64_t n = idl_nodes_build(reinterpret_cast<uint8_t*>(buf.data()), buf.size() * 8);
    if (n < 0) { std::puts("build: failed"); return 1; }
    auto doc = logos::idl::document_of(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(buf.data()), size_t(n)));
    if (!doc) { std::puts("build: not an image"); return 1; }
    auto root = Expr::view(doc->root_object());
    if (!root) { std::puts("build: the root is no Expr"); return 1; }
    std::printf("logos built %s = %" PRId64 " kind %s\n", show(*root).c_str(), eval(*root),
                root->kind() == Expr::Kind::A ? "A" : "other");

    // Borrowed: the root through `idl_borrow()` and through `Expr::Ref::view`, the same node.
    {
        const Expr::Ref br = root->idl_borrow();
        const auto bv = Expr::Ref::view(doc->root_object());
        g_refs = br.idl_map().holder()->use_count();
        const int64_t v = eval_ref(br);
        const auto* add = br.get_if<idl_nodes::Add::Ref>();
        const bool same = bv && *bv == br && add && add->l() == add->l() && !(add->l() == add->r());
        const Expr::Ref none;
        const idl_nodes::Num::Ref no_num;
        std::printf("borrowed = %" PRId64 " kind %s, same node %s, refs taken %s, null %s %s, own %s\n", v,
                    br.kind() == Expr::Kind::A ? "A" : "other", same ? "yes" : "no", g_refs_moved ? "some" : "none",
                    none ? "set" : "null", no_num ? "set" : "null", eval(br.idl_own()) == v ? "agrees" : "differs");
    }

    // A tree built here, evaluated there: -(5 + 7) = -12.
    auto own = logos::writ::WritCtr::make(512).get();
    auto five = idl_nodes::Num::make(own).get();
    (void)five.set_v(5);
    auto seven = idl_nodes::Num::make(own).get();
    (void)seven.set_v(7);
    auto sum = idl_nodes::Add::make(own).get();
    (void)sum.set_l(Expr(five));
    (void)sum.set_r(Expr(seven));
    auto neg = idl_nodes::Neg::make(own).get();
    (void)neg.set_e(Expr(sum));
    own.set_root(Expr(neg).idl_map().to_anyval());
    auto img = logos::idl::image_of(own);
    if (!img) { std::puts("image: failed"); return 1; }
    std::printf("c++ built %s, logos evaluates %" PRId64 "\n", show(Expr(neg)).c_str(),
                idl_nodes_eval(reinterpret_cast<const uint8_t*>(img->data()), img->size() * 8));

    // A sequence read borrowed: range-for over SeqRef, its elements `Num::Ref`.
    {
        auto nums = logos::idl::Seq<idl_nodes::Num>::make(own).get();
        (void)nums.push_back(five);
        (void)nums.push_back(seven);
        auto ints = logos::idl::Seq<int64_t>::make(own).get();
        for (int64_t k = 1; k <= 4; ++k) (void)ints.push_back(k * 10);
        int64_t t = 0, u = 0;
        for (const idl_nodes::Num::Ref& x : nums.idl_borrow()) t += x.v();
        for (int64_t x : ints.idl_borrow()) u += x;
        std::printf("seq borrowed: %" PRId64 " over %" PRIu64 ", %" PRId64 " over %" PRIu64 "\n", t, nums.idl_borrow().size(), u,
                    ints.idl_borrow().size());
    }

    // Fields named `own`, `borrow`, `Ref`, `id`, `view`, `idl_own`: `own()` and `borrow()` keep
    // their names, the rest (generated members' names) read with a `_`; the same on `Names::Ref`.
    {
        auto nm = idl_nodes::Names::make(own).get();
        (void)nm.set_own(1); (void)nm.set_borrow(2); (void)nm.set_Ref(3);
        (void)nm.set_id(4); (void)nm.set_view(5); (void)nm.set_idl_own(6);
        const idl_nodes::Names::Ref r = nm.idl_borrow();
        const int64_t b = r.own() + r.borrow() + r.Ref_() + r.id_() + r.view_() + r.idl_own_();
        std::printf("names: own %" PRId64 " borrow %" PRId64 " Ref %" PRId64 " id %" PRId64 " view %" PRId64
                    " idl_own %" PRId64 ", borrowed sum %" PRId64 ", own again %" PRId64 "\n",
                    nm.own(), nm.borrow(), nm.Ref_(), nm.id_(), nm.view_(), nm.idl_own_(), b, r.idl_own().own());
    }
    return 0;
}
