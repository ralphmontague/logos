// logos/writ/peg_frames.hpp — the heap frame stack a peg_gen_cpp parser runs its rules on.
//
// A generated parser does not recurse on the system stack. Each rule that can reach a
// recursive rule is a C++20 coroutine (`peg::Rule<T>`): its locals — captures, saved
// positions, fold accumulators — live in a coroutine frame, and every frame comes from the
// parser's FrameStack, a LIFO stack of heap chunks. A call of a sub-rule suspends the
// caller and hands the callee to the parser's driver loop (`peg::run`), which resumes
// whichever frame is next; a finished rule hands control back to its caller the same way.
// No resume happens inside another, so the system stack stays one frame deep however
// deep the text nests, with or without the compiler's tail calls.
//
// The depth of a parse is bounded by the bytes its frames hold, a limit the caller gives
// (`set_frame_limit`). Past it the next frame is not allocated: the call yields a failed
// match at once, every later call does too, and the parser stops trying alternatives, so
// the parse fails and `nested_too_deep()` tells that apart from a syntax error.
#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <utility>

namespace logos::peg {

// LIFO heap stack for coroutine frames. Chunks are never moved or freed while a parse runs
// (a frame is addressed by pointer); a chunk emptied by returns is kept as a spare, so the
// steady state of a parse allocates nothing.
class FrameStack {
    struct Chunk {
        Chunk* prev;
        size_t size;   // bytes of data
        size_t used;
        alignas(std::max_align_t) unsigned char data[1];
    };
    static constexpr size_t kAlign = alignof(std::max_align_t);
    static constexpr size_t kHeader = (sizeof(FrameStack*) + kAlign - 1) / kAlign * kAlign;
    static constexpr size_t kChunk = 64 * 1024;

    Chunk* top_ = nullptr;
    Chunk* spare_ = nullptr;
    size_t used_ = 0;     // bytes held by live frames, headers included
    size_t peak_ = 0;
    size_t limit_ = size_t(64) << 20;
    bool exhausted_ = false;

    static size_t round_(size_t n) noexcept { return (n + kAlign - 1) / kAlign * kAlign; }
    static Chunk* make_(size_t size) noexcept {
        void* m = std::malloc(offsetof(Chunk, data) + size);
        if (!m) return nullptr;
        Chunk* c = static_cast<Chunk*>(m);
        c->prev = nullptr; c->size = size; c->used = 0;
        return c;
    }

public:
    FrameStack() = default;
    FrameStack(const FrameStack&) = delete;
    FrameStack& operator=(const FrameStack&) = delete;
    ~FrameStack() {
        for (Chunk* c = top_; c;) { Chunk* p = c->prev; std::free(c); c = p; }
        std::free(spare_);
    }

    // The most bytes the frames of one parse may hold. 0 means no limit but memory.
    void set_limit(size_t bytes) noexcept { limit_ = bytes; }
    size_t limit() const noexcept { return limit_; }
    size_t used() const noexcept { return used_; }
    size_t peak() const noexcept { return peak_; }
    // The limit was reached (or memory ran out): no frame is allocated from here on.
    bool exhausted() const noexcept { return exhausted_; }
    void exhaust() noexcept { exhausted_ = true; }

    void* alloc(size_t n) noexcept {
        if (exhausted_) return nullptr;
        const size_t need = kHeader + round_(n);
        if (limit_ && used_ + need > limit_) { exhausted_ = true; return nullptr; }
        if (!top_ || top_->size - top_->used < need) {
            Chunk* c = nullptr;
            if (spare_ && spare_->size >= need) { c = spare_; spare_ = nullptr; }
            else c = make_(need > kChunk ? need : kChunk);
            if (!c) { exhausted_ = true; return nullptr; }
            c->used = 0;
            c->prev = top_;
            top_ = c;
        }
        unsigned char* p = top_->data + top_->used;
        top_->used += need;
        used_ += need;
        if (used_ > peak_) peak_ = used_;
        *reinterpret_cast<FrameStack**>(p) = this;
        return p + kHeader;
    }
    // Frames are released in the reverse order of their allocation (a callee before its
    // caller), so a release pops the top.
    static void release(void* ptr, size_t n) noexcept {
        unsigned char* p = static_cast<unsigned char*>(ptr) - kHeader;
        FrameStack* self = *reinterpret_cast<FrameStack**>(p);
        const size_t need = kHeader + round_(n);
        Chunk* c = self->top_;
        c->used -= need;
        self->used_ -= need;
        if (c->used == 0 && c->prev) {   // an emptied chunk: keep one as the spare
            self->top_ = c->prev;
            if (!self->spare_ || self->spare_->size < c->size) { std::free(self->spare_); self->spare_ = c; }
            else std::free(c);
        }
    }
};

// What a parser owns to run its rules: the frame stack and the next frame to resume.
struct Sched {
    FrameStack frames;
    std::coroutine_handle<> next;
};

// A rule's coroutine, resulting in T (an AST-mode rule's `AnyVal`, a value-mode rule's
// `std::optional<V>`). A value-initialized T is a failed match. A Rule with no frame is
// READY: a memoized result, or the failure of a frame that could not be allocated.
template <class T>
struct Rule {
    struct promise_type {
        T value{};
        std::coroutine_handle<> parent;
        Sched* sched;

        // The parser is a member coroutine's implicit object parameter: its Sched gives
        // the frame (and the driver loop the frame is handed to).
        template <class P, class... A>
        explicit promise_type(P& parser, A&...) noexcept : sched(&parser.peg_sched_) {}
        template <class P, class... A>
        static void* operator new(size_t n, P& parser, A&...) noexcept {
            return parser.peg_sched_.frames.alloc(n);
        }
        static void operator delete(void* p, size_t n) noexcept { FrameStack::release(p, n); }
        static Rule get_return_object_on_allocation_failure() noexcept { return Rule{}; }

        Rule get_return_object() noexcept {
            return Rule{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct Final {
            bool await_ready() noexcept { return false; }
            void await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                h.promise().sched->next = h.promise().parent;
            }
            void await_resume() noexcept {}
        };
        Final final_suspend() noexcept { return {}; }
        void return_value(T v) noexcept { value = std::move(v); }
        void unhandled_exception() noexcept { std::terminate(); }
    };
    using handle = std::coroutine_handle<promise_type>;

    handle h{};
    T ready{};

    Rule() noexcept = default;
    explicit Rule(handle hh) noexcept : h(hh) {}
    static Rule of(T v) noexcept { Rule r; r.ready = std::move(v); return r; }
    Rule(Rule&& o) noexcept : h(std::exchange(o.h, {})), ready(std::move(o.ready)) {}
    Rule& operator=(Rule&&) = delete;
    Rule(const Rule&) = delete;
    ~Rule() { if (h) h.destroy(); }

    // `co_await rule_x()`: the caller suspends, the driver resumes the callee, and the
    // callee's end resumes the caller with its result.
    bool await_ready() const noexcept { return !h; }
    void await_suspend(std::coroutine_handle<> caller) noexcept {
        h.promise().parent = caller;
        h.promise().sched->next = h;
    }
    T await_resume() noexcept {
        if (!h) return std::move(ready);
        T v = std::move(h.promise().value);
        h.destroy();
        h = {};
        return v;
    }
};

// The driver loop: run a rule's coroutine to its end, resuming one frame at a time.
template <class T>
T run(Sched& s, Rule<T> r) {
    if (!r.h) return std::move(r.ready);
    r.h.promise().parent = nullptr;
    s.next = r.h;
    while (std::coroutine_handle<> h = std::exchange(s.next, nullptr)) h.resume();
    return r.await_resume();
}

} // namespace logos::peg
