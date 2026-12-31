# ADR 0069. async / .await as in Rust, at home on fibers

Status: PROPOSED (User asked for async that works well with fibers, 2026-12-31; Q1-Q3 answered the same
day, folded into D2, D4 and D5). Nothing here is implemented.

## Problem

Logos has stackful fibers (lcm.rt.fiber: a scheduler per thread, `spawn`, futures as one-shot slots,
channels, latches) and a reactor that parks a fiber on an I/O completion (std.rt.fiber.reactor, io_uring or
the epoll engine of ADR 0068). It has no `async fn`, no `.await`, no `Future` trait: the compiler has no
coroutine of any kind. Rust code that is async cannot be written, and a library cannot hold ten thousand
pending operations without ten thousand fiber stacks.

## Scope

Fibers and async are used together. Fibers stay the general model; async serves the code for which a fiber
of its own is too much (a server's many mostly idle connections: a fiber carries a stack and a context), and
is the only model where switching stacks is not available at all (WebAssembly, and any target without a
context switch). So async I/O covers whatever is needed, not only sockets: on a target without fibers
nothing else can wait.

The colouring rule of async functions is broken where it gets in the way, explicitly: `future.get()` waits
for a future by blocking the current fiber's stack; off any fiber it panics. Code on a fiber can thus call
async code without becoming async, and async code reaches fiber-blocking code through `on_fiber` (D3).

The resulting model is Seastar's: a scheduler and a reactor per thread (Seastar: per core), shared nothing,
cross-thread work by message (the thread's inbox and `logos_xwake`; Seastar: `smp::submit_to`), and
stackful threads beside futures where `future.get()` blocks the thread and is refused outside one (Seastar:
`seastar::thread`). The difference is the future: Seastar's are eager, with heap-allocated `.then()`
continuations and no cancellation; Logos's are Rust's, lazy and polled, laid out by the compiler, awaited
with `.await`, cancelled by drop. As in Seastar, tasks stay on their thread: no work stealing by default.

## Decision (proposed)

**D1. The language is Rust's.** `async fn`, `async { }` / `async move { }`, `.await`, async closures and
`AsyncFn*` (Rust 2024), `async fn` in traits, and `core::future` / `core::task` as in Rust: `Future` with
`poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output>`, `IntoFuture`, `Poll`, `Context`,
`Waker` / `RawWaker` / `RawWakerVTable`, `ready`, `pending`, `poll_fn`. `.await` desugars as rustc's does
(`IntoFuture::into_future`, then a loop of `Pin::new_unchecked(&mut f).poll(cx)` and a yield on `Pending`).

**D2. A future is a state machine the compiler lays out, as rustc's coroutine transform does.** `async fn
f(..) -> T` is `fn f(..) -> impl Future<Output = T>` (the opaque type of ADR 0041) whose hidden type is an
anonymous coroutine: a struct holding the state number and the locals live across each await point, with
`poll` a switch over the states. It is `Sized` and its size is known at compile time: a future is a value,
held inline by its caller, allocated by nobody. Self-references across await points are what `Pin` is for.
User chose this over LLVM's coroutine intrinsics, which allocate the frame on the heap and learn its size
only after optimisation (every `async fn` call would allocate, and `size_of` of a future would not exist at
mono time).

**D3. Fibers and futures meet in both directions; neither colours the other.**

- *A fiber waits for a future*: `get()` (a method of every future, as an extension trait) polls it with a
  `Waker` that names the current fiber; on `Pending` it parks the fiber; `wake` puts the fiber back on its
  scheduler (same thread) or through the cross-thread hook (`logos_xwake`), as `future_complete` does
  today. Off any fiber `get()` panics: there is no stack to park, and a hidden event loop is not started
  behind the caller's back.
- *A future waits for a fiber*: `on_fiber(|| blocking_code())` runs the closure on a new fiber and returns a
  future that completes with its result. Any fiber-blocking code (the existing std.io, channels, latches)
  can be awaited without a rewrite. Not on a target without fibers.

**D4. The executor is the fiber scheduler's, and nothing starts a fiber behind the code's back.**
`spawn_task(f)` boxes the future into a task the scheduler polls; a task's `Waker` re-queues the task. A
task that calls a fiber-blocking function:

- on a fiber, parks that fiber (the other tasks it was polling wait with it), as any fiber-blocking call
  does; no diagnostic;
- off any fiber (an executor driven from a plain thread), blocks the thread: allowed, with a run-time
  warning, once per call site.

No fiber is started implicitly to run such a task (User's decision): `on_fiber` (D3) is the explicit way.
Multi-thread: the thread pool of std.rt.fiber.thread, a task stays on the thread that spawned it (shared
nothing, as Seastar); moving work between threads is explicit.

**D5. Async I/O on the reactor, with borrowed buffers, as Rust's API.** A completion's `user_data` names either a parked fiber (today) or a
completion record of a pinned future (tagged pointer): the reactor stores the result in the record and calls
its `Waker`. Dropping an I/O future with an operation in flight cancels it and keeps the buffer alive until
the kernel lets go (io_uring: an `ASYNC_CANCEL` and its completion; epoll: unpark), because otherwise the
kernel writes into freed memory.

## Plan (each a series)

- R0. Pair review of this ADR; the coroutine transform's place in the pipeline (sema LIR vs. after mono) and
  its layout (all saved locals in one struct first; overlapping per-state storage later, as rustc).
- R1. `core::future` / `core::task` in stdlib/lang, hand-written futures (`poll_fn`, `ready`), a waker for a
  fiber, `get()` (panics off a fiber). No compiler change; tests poll hand-written futures.
- R2. Parser and HIR: `async fn`, `async` blocks, `.await` (rejected outside `async`, rustc's E0728).
- R3. The coroutine transform and `impl Future` for the coroutine type; `async fn` without borrows across
  awaits first, then borrows (Pin), then drop order of locals at completion and on drop mid-way.
- R4. The executor on the fiber scheduler, `spawn_task`, `on_fiber`, wakers across threads.
- R5. Async I/O on the reactor with cancellation: sockets and timers first, then files, processes and
  the rest, so that a target without fibers can wait on all of them.
- R6. `async fn` in traits, async closures, `Send` analysis of futures (locals across awaits).
- R7. An executor without fibers, driven from a plain loop, for targets without a context switch
  (WebAssembly).

## Answered (2026-12-31)

- Q1 (D2): the state machine laid out by the compiler, as Rust's.
- Q2 (D4): a blocking call off a fiber is allowed with a warning; no implicit fibers.
- Later the same day: fibers and async are used together; `future.get()` blocks the fiber's stack and
  panics off a fiber (D3); async I/O covers everything needed, and is the only model on targets without
  stack switching, such as WebAssembly (Scope, R5, R7).
- Q3 (D5): borrowed buffers with cancellation on drop, as Rust's API (not tokio-uring's owned buffers).

## Progress

- R1, series async-core (2026-12-31):
  - stdlib/lang/task (`Poll`, `Context`, `Waker`, `RawWaker`, `RawWakerVTable`, `Waker::noop`) and
    stdlib/lang/future (`Future`, `IntoFuture`, `Ready`/`ready`, `Pending`/`pending`, `PollFn`/`poll_fn`,
    `impl Future for &mut F`), as core's; `Future` and `IntoFuture` in the prelude, as rustc's 2024
    prelude. `Pin::as_mut` and `Pin::set`.
  - `get()` (logos.lcm.fiber, extension trait `FiberGet`): the wake state is on the heap, counted, so a
    waker kept past the call never points into a reused stack; a wake enqueues the fiber once until it
    polls again; on `Ready` the state closes (a stale waker wakes nothing) and a resume queued by a wake
    during that last poll is consumed inside `get()`, not by the fiber's next park. Woken from another
    thread it goes through `logos_xwake`. Off any fiber it panics.
  - Compiler bugs the prototypes hit, fixed on the way: a generic impl's target pattern applied twice to
    inferred parameter values (`impl<T> W<&mut T>` at `W<&mut &mut i32>` gave T = `i32`); an impl
    parameter named only by a Fn bound's result never bound (C-OBL takes `F: FnMut() -> T` as
    `Output = T`); a result typed `-> Self::Out` / `-> T` tied to the receiver's elided `&mut self`
    borrow; mono's auto-trait rule answered Unpin as Send/Sync (a raw-pointer field made a struct
    `!Unpin` and `Pin::get_mut` had no instance); a static whose initializer takes another static's
    address (`&NOOP_VTABLE`) was not constant data, so a library left it to the executable and the
    metacall JIT found no definition.
  - The thread pool's cross-thread wake lost wakes (std.rt.fiber.thread): the worker's `sleeping` flag
    and the SPSC inbox indices were plain loads and stores on both sides of a Dekker pair. Measured 19
    hangs in 100 runs of a 200-round cross-thread `get()`; 0 in 600 with atomics.
