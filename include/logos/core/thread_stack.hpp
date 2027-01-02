// logos/core/thread_stack.hpp — how much of the current thread's system stack is in use.
//
// For a pass that recurses over a tree it did not build itself (a syntax tree whose depth
// the input decides): it checks, at the recursion's hub, that the nesting has not eaten
// too much of the stack, and reports the input as nested too deeply instead of running
// into the guard page.
#pragma once

#include <cstddef>
#include <pthread.h>

namespace logos {

// Threads that exist only to launch the compiler on a thread of its own and wait for
// it (logosc's main): a fork from the compiler's thread leaves them behind harmlessly,
// so a check for other live threads before a fork does not count them.
inline int launcher_threads = 0;

struct ThreadStack {
    const char* top = nullptr;   // the stack's high end (it grows down)
    size_t size = 0;             // 0: unknown (no check can be made)
};

// The current thread's stack, read once per thread.
inline const ThreadStack& thread_stack() noexcept {
    thread_local const ThreadStack ts = [] {
        ThreadStack s;
        pthread_attr_t a;
        if (pthread_getattr_np(pthread_self(), &a) != 0) return s;
        void* lo = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&a, &lo, &sz) == 0 && lo && sz) {
            s.top = static_cast<const char*>(lo) + sz;
            s.size = sz;
        }
        pthread_attr_destroy(&a);
        return s;
    }();
    return ts;
}

// Bytes of the current thread's stack between its top and the caller's frame.
inline size_t thread_stack_used() noexcept {
    const ThreadStack& s = thread_stack();
    if (!s.size) return 0;
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    return here < s.top ? size_t(s.top - here) : 0;
}

// True when the caller has used more than `num / den` of its thread's stack.
inline bool thread_stack_past(size_t num, size_t den) noexcept {
    const ThreadStack& s = thread_stack();
    return s.size && thread_stack_used() > s.size / den * num;
}

} // namespace logos
