// Logos project — https://github.com/victor-smirnov/logos
//
// Structural check of a Writ document image (ADR 0062 R7f, Hermes
// HermesCtr::check / CheckStructureState): the bytes may come from anywhere (a
// received message, R7d from_buffer; a file), so every read is bounds-checked
// before it is made. Checked: the image is whole words; every Ref lands inside the
// image past its type tag, 8-aligned unless it is a string; each object's body and out-of-line buffer
// lie inside; size <= capacity; map keys are strings; parameter names are strings;
// Pod codes are known (shared objects and cycles are legal and checked once). The
// walk's frames are in a HeapStack (logos/core/heap_stack.hpp), not on the thread's
// stack: an image as deep as its bytes allow is checked, within `stack_limit` bytes,
// or refused at it; `max_depth`, when set, refuses nesting deeper (HRPC sets 4096,
// the depth its messages carry); `max_nodes`, when set, refuses a document whose walk as a
// tree (stringify, hash, equal) would visit more values than that, or never end (a cycle).
// Writ/Logos keeps a fixed 4096. A type code no layout here knows (a user datatype) goes
// to the hook; with no hook it is opaque and legal, as writ_check has it.
// Writ/Logos mem.writ.image_check gives the same fault for the same bytes, within
// 4096 levels.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace logos::writ {

class WritCtr;

// Where and why: `path` from the root `$` (`[i]` array element, `.key` map value,
// `<k>` tiny-map field, `(c)` row column, `{i}` typed-map value, `.type` / `.params`
// / `.init` typed-value fields, `.name` / `.value` parameter fields).
struct CheckFault {
    std::string path;
    std::string what;
    bool operator==(const CheckFault&) const = default;
};

// A user datatype's check: `obj` its first byte, `avail` the image bytes from
// `obj` on. Return a reason to refuse it, or nullptr to accept.
using TypeCheckHook = const char* (*)(void* ctx, uint64_t type_code, const uint8_t* obj, size_t avail);

struct ImageCheckOpts {
    TypeCheckHook hook = nullptr;
    void*         hook_ctx = nullptr;
    // Bytes of the heap the walk's frames may take; past them the image is refused,
    // "nesting past the stack limit". About 200 bytes a level.
    size_t        stack_limit = size_t(64) << 20;
    // Nesting deeper than this is refused, "nesting deeper than N"; 0: no such limit.
    int           max_depth = 0;
    // The node budget: more values than this in the document walked as a tree (the
    // root and every element, map value, field and column, a shared object counted at
    // each reach: what stringify, writ_hash, writ_equal and writ_order visit) is
    // refused, "more than N values as a tree", and so is a cycle, "a cycle", a tree
    // without end. 0: no budget, and shared objects and cycles are sound. Each object
    // is still checked once: a document of a few KiB that is 2^40 values as a tree is
    // refused as soon as its count passes N.
    uint64_t      max_nodes = 0;
};

[[nodiscard]] std::optional<CheckFault> check_image(std::span<const uint8_t> image,
                                                    const ImageCheckOpts& opts = {}) noexcept;

// A single-chunk document's image (from_bytes / over_bytes / from_buffer / compactify);
// a document in more than one chunk is refused as "not a single image".
[[nodiscard]] std::optional<CheckFault> check_image(const WritCtr& doc, const ImageCheckOpts& opts = {}) noexcept;

} // namespace logos::writ
