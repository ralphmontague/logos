// reject: get_if points into the sum: keep the sum in a variable
// A sum's `get_if` returns a pointer into the sum: on a temporary (here the sum a
// `WRef<Shape>` field's getter returns) it would dangle at the end of the full
// expression, so it does not compile; the sum must be held in a variable.
#include "idl_cxx_sum.hpp"

int first_radius(const idl_sum::Pair& p) {
    const auto* c = p.a().get_if<idl_sum::Circle>();
    return c ? int(c->r()) : 0;
}
