// reject: get_if points into the sum: keep the sum in a variable
// The same over the borrowed views: a `Shape::Ref`'s `get_if` points into that
// `Shape::Ref`, so it does not compile on the temporary one a `Pair::Ref` getter returns.
#include "idl_cxx_sum.hpp"

int first_radius(const idl_sum::Pair::Ref& p) {
    const auto* c = p.a().get_if<idl_sum::Circle::Ref>();
    return c ? int(c->r()) : 0;
}
