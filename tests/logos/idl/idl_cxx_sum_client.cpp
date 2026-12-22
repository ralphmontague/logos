// A C++ client of the Logos server tests/logos/idl/idl_cxx_sum.logos, through
// the header `logos-idl --cxx` generates from that file: sums over schemas
// (`schema enum`) as a result, as an argument, through `WRef<Shape>` fields, and
// one (`Node`) no interface names. Each line printed is checked against
// tests/logos/idl/idl_cxx_sum.expected; the values are derived by hand from the
// server's methods (noted per line).
#include "idl_cxx_sum.hpp"

// The probe a consumer tests before relying on the sums (runtime.hpp).
#if !defined(LOGOS_IDL_SUMS) || LOGOS_IDL_SUMS != 1
#error "logos/idl/runtime.hpp does not announce LOGOS_IDL_SUMS"
#endif

#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

extern "C" int64_t idl_sum_serve(const uint64_t* obj, const uint8_t* cmd, size_t len, uint8_t* out, size_t cap);
extern "C" void idl_sum_bootstrap(uint64_t* out);

namespace {

class Serve final : public logos::idl::Channel {
public:
    logos::expected<logos::writ::WritCtr> call(const logos::idl::ObjectId& object,
                                               std::span<const uint8_t> command) noexcept override {
        std::vector<uint64_t> out(8192);
        const int64_t n = idl_sum_serve(object.data(), command.data(), command.size(),
                                        reinterpret_cast<uint8_t*>(out.data()), out.size() * 8);
        if (n < 0) return std::unexpected(logos::err(logos::idl::ErrCode::transport));
        return logos::idl::document_of(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(out.data()), size_t(n)));
    }
};

using idl_sum::Shape;
using logos::idl::overloaded;

// Each variant by its handler: the visit is exhaustive, so dropping either
// lambda is a compile error naming the variant.
std::string describe(const Shape& s) {
    return s.visit(overloaded{
        [](const idl_sum::Circle& c) { return "circle " + std::to_string(c.r()); },
        [](const idl_sum::Rect& r) { return "rect " + std::to_string(r.w()) + "x" + std::to_string(r.h()); },
    });
}

const char* kind_name(std::optional<Shape::Kind> k) {
    if (!k) return "none";
    switch (*k) {
        case Shape::Kind::C: return "C";
        case Shape::Kind::R: return "R";
    }
    return "?";
}

}  // namespace

int main() {
    Serve ch;
    logos::idl::ObjectId id{};
    idl_sum_bootstrap(id.data());
    idl_sum::Shapes shapes(ch, id);

    // A sum as the result: the reply's document code picks the variant.
    // make(4): a circle of radius 4; make(5): a 5x6 rectangle.
    for (int64_t k : {4, 5}) {
        auto r = shapes.make_(k);
        if (!r) { std::puts("make: failed"); return 1; }
        const Shape& s = **r;
        std::printf("make %" PRId64 ": %s kind %s\n", k, describe(s).c_str(), kind_name(s.kind()));
    }

    // A sum as the argument, built from a variant's view: 3*2*2 = 12, 7*8 = 56.
    auto doc = logos::writ::WritCtr::make(512).get();
    auto c = idl_sum::Circle::make(doc).get();
    (void)c.set_r(2);
    auto rect = idl_sum::Rect::make(doc).get();
    (void)rect.set_w(7); (void)rect.set_h(8);
    std::printf("area circle %" PRId64 "\n", **shapes.area(Shape(c)));
    std::printf("area rect %" PRId64 "\n", **shapes.area(Shape(rect)));

    // Two sums through `WRef<Shape>` fields: 12 + 56 = 68; read back from the
    // client's own document, each field its variant.
    auto p = idl_sum::Pair::make(doc).get();
    (void)p.set_a(Shape(c));
    (void)p.set_b(Shape(rect));
    std::printf("total %" PRId64 "\n", **shapes.total(p));
    std::printf("pair %s, %s\n", describe(p.a()).c_str(), describe(p.b()).c_str());

    // view(): a document of a variant's code is that variant; another schema's
    // (a Pair) is none, as is a variant's document missing a required field.
    auto as_obj = [&](const logos::writ::TinyMapView& m) { return logos::writ::Object(m.to_anyval(), doc.holder()); };
    auto v1 = Shape::view(as_obj(rect.idl_map_));
    std::printf("view rect %d %s\n", int(v1.has_value()), v1 ? kind_name(v1->kind()) : "-");
    std::printf("view pair %d\n", int(Shape::view(as_obj(p.idl_map_)).has_value()));
    auto bare = idl_sum::Rect::make(doc).get();
    (void)bare.set_w(1);
    std::printf("view partial %d\n", int(Shape::view(as_obj(bare.idl_map_)).has_value()));
    // An empty sum: false, no kind, no document.
    Shape none;
    std::printf("empty %d %s %d\n", int(bool(none)), kind_name(none.kind()), int(none.idl_map().is_null()));

    // `Node`, exported alone: its variants' codes, and get_if on the one held.
    auto br = idl_sum::Branch::make(doc).get();
    (void)br.set_n(3); (void)br.set_tag(std::string_view("top"));
    auto n = idl_sum::Node::view(as_obj(br.idl_map_));
    std::printf("node %d leaf %d branch %" PRId64 " %.*s\n", int(n.has_value()), int(n->get_if<idl_sum::Leaf>() != nullptr),
                n->get_if<idl_sum::Branch>()->n(), int(n->get_if<idl_sum::Branch>()->tag().size()),
                n->get_if<idl_sum::Branch>()->tag().data());
    std::printf("codes %#" PRIx64 " %#" PRIx64 " category %#" PRIx64 "\n", uint64_t(idl_sum::Node::Kind::L),
                uint64_t(idl_sum::Node::Kind::B), idl_sum::Node::idl_category);
    return 0;
}
