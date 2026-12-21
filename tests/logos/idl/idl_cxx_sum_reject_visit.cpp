// reject: Shape::visit: no handler for the variant `R`
// A sum's `visit` is exhaustive, as a Logos `match`: a handler missing for a
// variant (here `R(Rect)`) is a compile error that names it.
#include "idl_cxx_sum.hpp"

int area(const idl_sum::Shape& s) {
    return int(s.visit([](const idl_sum::Circle& c) { return 3 * c.r() * c.r(); }));
}
