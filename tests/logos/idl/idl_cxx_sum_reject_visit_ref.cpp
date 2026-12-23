// reject: Shape::Ref::visit: no handler for the variant `R`
// A borrowed sum's `visit` is exhaustive as the owning one's: a handler missing for a
// variant's borrowed view (here `R(Rect)`) is a compile error that names it.
#include "idl_cxx_sum.hpp"

int area(const idl_sum::Shape::Ref& s) {
    return int(s.visit([](const idl_sum::Circle::Ref& c) { return 3 * c.r() * c.r(); }));
}
