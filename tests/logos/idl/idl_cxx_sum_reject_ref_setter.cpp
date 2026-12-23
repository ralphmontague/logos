// reject: no member named
// A borrowed view reads: its document is changed through the owning view, so a
// borrowed schema has no setters.
#include "idl_cxx_sum.hpp"

void grow(idl_sum::Circle::Ref c) { (void)c.set_r(c.r() + 1); }
