// Logos project — https://github.com/victor-smirnov/logos
//
// No Writ entry point hands memcpy a null pointer, even to copy zero bytes:
// memcpy's pointer arguments are declared nonnull, so a null one is undefined
// behaviour at any size, and a compiler may assume the pointer non-null after the
// call. Built, together with the library's sources, with
// -fsanitize=nonnull-attribute -fsanitize-trap=all (src/writ/CMakeLists.txt): a
// violation stops the program on a trap instruction, so the test needs no
// sanitizer runtime.
//
// The null sources (Memoria's UBSan run, 0.199.0):
//   - ArenaString::create / make_str_in / a string field set from a default
//     std::string_view, whose data() is null;
//   - Arena::from_bytes(nullptr, 0), an empty image.

#include <logos/writ/arena_string.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>

#include <cstdio>
#include <string_view>

using namespace logos::writ;

#define CHECK(cond, code) do { if (!(cond)) { std::printf("FAIL %d: %s\n", (code), #cond); return (code); } } while (0)

int main() {
    const std::string_view empty{};   // data() == nullptr

    {
        auto d = WritCtr::make();
        CHECK(d.has_value(), 1);
        auto s = ArenaString::create(d->arena(), empty);
        CHECK(s.has_value(), 2);
        CHECK((*s)->view().empty(), 3);
        auto a = make_str_in(d->arena(), empty);
        CHECK(a.has_value(), 4);
        CHECK(as_string(*a, d->holder()).view().empty(), 5);
    }
    {
        auto a = Arena::from_bytes(nullptr, 0);
        CHECK(a.has_value(), 6);
    }
    std::printf("writ_exerciser_nonnull: ok\n");
    return 0;
}
