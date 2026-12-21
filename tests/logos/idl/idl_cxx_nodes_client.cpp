// Documents of schemas exported with no interface, both ways (the Logos side:
// tests/logos/idl/idl_cxx_nodes.logos). `Expr` is a sum over schemas whose
// variants hold `WRef<Expr>` edges; the generated getters and setters of those
// fields read and write the sum. Each line printed is checked against
// tests/logos/idl/idl_cxx_nodes.expected (values derived by hand, noted per line).
#include "idl_cxx_nodes.hpp"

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
    return 0;
}
