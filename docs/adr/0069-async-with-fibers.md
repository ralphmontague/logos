# ADR 0069. async / .await as in Rust, at home on fibers

Status: PROPOSED (User asked for async that works well with fibers, 2026-12-31; Q1-Q3 answered the same
day, folded into D2, D4 and D5). R1 to R7 are implemented (Progress, below).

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
  warning, once per call site (as built in R7: once per operation of the stdlib that would park, the
  user's call site needing `#[track_caller]`).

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
- R6b. Recursion on a heap frame stack, as ADR 0070's parsers: a recursive async fn holds its
  callee's future behind a pointer (E0733), and a `FrameStack` keeps it, and the chain of polls, off
  the thread's stack: frames are cut from blocks (a segmented stack), a driver polls the topmost call
  alone, the stack has a byte limit, and past it a call fails, so deep recursion ends in an error the
  caller sees, not in exhausted memory or stack (User asked for it 2027-01-01).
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
- R2, series async-syntax (2026-12-31): the front end, as rustc's AST -> HIR lowering.
  - Grammar: `async fn` (also `pub`, `async unsafe fn`, `async extern "ABI" fn`; the qualifier rides in
    fn_kw's / unsafe_kw's node), `async { }` / `async move { }`, `.await`, `async |..|` (parsed, refused
    until R6). `async fn` in a trait declaration does not parse yet (R6).
  - HIR: an async block is `ASYNC_BLOCK { [move] |mut __task_context: ResumeTy| -> R { B } }` (the closure is
    the body: its captures are the future's, its `return` and `?` complete it); an `async fn`'s body is
    wrapped as `async move { B }` with R its written return type; `e.await` is
    `match IntoFuture::into_future(e) { mut aw => loop { let pin = unsafe { Pin::new_unchecked(&mut aw) };
    let cx = unsafe { get_context(__task_context) }; match Future::poll(pin, cx) { Poll::Ready(r) => break r,
    Poll::Pending => {} } __task_context = AWAIT_YIELD(__task_context); } }`, every name by lang item
    (`future_trait`, `into_future`, `Poll`, `pin`, `ResumeTy`, `get_context`; ResumeTy and get_context are
    rustc's, in logos.lang.future). AWAIT_YIELD is the suspension point R3 transforms. Refused lexically:
    `.await` outside an async body, in a closure or a fn item inside one (E0728), `break` / `continue`
    across an async block (E0267).
  - Sema: `async fn f(..) -> R` is the RPIT `-> impl Future<Output = R>` (ADR 0041), its hidden type the
    block's; an async block is an opaque `impl Future<Output = R>` keyed per block. Callers see only the
    bound (`f().get()` is R). `async fn main` is E0752; `async fn` in a trait impl is refused (R6), as is
    `async fn` returning `impl Trait` (R3). After type-checking, each async block and async fn body is
    refused: the coroutine transform that lays out the future is R3.
  - Sema bugs found on the way, fixed: a trait call `Tr::m(x)` whose receiver wraps Self (`self: Pin<&mut
    Self>`, `self: Box<Self>`) took Self as the argument less references, so `Future::poll(Pin::new(&mut f),
    cx)` returned `Poll<_::Output>`; Self is now what the receiver type binds against the argument. A
    projection spelled through a subtrait (`Self::Output` in `trait FiberGet: Future`) on an opaque or
    bounded type was not answered by the bound on the trait that declares the item. A compiler expansion's
    struct path (`logos.lang.pin::Pin`) was looked up in the user's scope, not by identity.
  - Not fixed (seen on the way): `unsafe { e }.m()` / `{ e }.m()` at the start of a statement does not
    parse, async or not (rustc continues the expression); a trait call through a bound whose receiver is an
    rvalue in a `match` scrutinee (`Future::poll(Pin::new(&mut opaque), cx)`) is not lowered through the
    bound; `.await` on a non-future says `IntoFuture` is not implemented rather than rustc's "is not a
    future".
- R3, series async-coro (2026-12-31): the coroutine transform; async code runs.
  - Where (R0's open question): after mono, in codegen, on the CFG of the async body's closure function,
    before LLVM — where every type is concrete and the control flow is explicit, as rustc's transform
    runs on MIR. Not LLVM's coroutine intrinsics (D2). The future is the lang struct
    `AsyncBlock<F> { body: AsyncBody<F>, state: u32 }` (logos.lang.future) over the body closure F the
    HIR builds (`AsyncBlock::new(|mut __task_context: ResumeTy| -> R { B })`); codegen appends the
    frame to its LLVM type after the declared fields. `Future::poll` is ordinary Logos code calling the
    intrinsic `coroutine_resume`, which codegen expands into a call of the body's resume function with
    the future as the closure's `self` (the env is the future's first field, at offset 0).
  - The transform (mlir_gen_coro.cpp): a new entry block switches on the state (0 the start, 3 + k the
    block after the k-th await point, anything else traps); each await point (`coroutine_suspend`, the
    HIR's yield) stores its state and returns, the rest of its block resuming; each return stores
    state 1; every alloca of the body moves into the frame, and every SSA value whose definition no
    longer dominates a use (live across an await point) is stored to a frame slot after its definition
    and loaded before the use (a constant, or an address computed from the arguments alone, is computed
    again instead). A body without an await point keeps its locals on the stack. The frame is one
    struct, its size known once the body is generated; codegen generates every async body right after
    declaring the functions (its callees are then declared) and before vtables and bodies ask its size,
    and on demand when one future's frame holds another's (a cycle is E0733: recursion needs boxing).
  - Drop: the body is an FnOnce body (its captures are dropped at its end, the ones it moved excepted);
    not started, dropping the future drops the captures; suspended, `Drop` resumes the body with a null
    context (`coroutine_drop`), and each await point leaves on it as a `return` does (`if
    coroutine_cancelled(cx) { return coroutine_cancel(); }`, the HIR's), so sema's drop elaboration drops
    what is live there in the order a return would; returned, nothing. An `async fn`'s parameters are
    moved into the body whole (`let p = p;` first, as rustc), so the future owns them even when the body
    reads only a Copy field of one (RFC 2229 would capture the field).
  - Pin: locals and the awaited futures live in the future, which is pinned once polled; a borrow
    across an await point is a pointer into it.
  - The async block's type is no longer an opaque `impl Future<Output = R>` (R2) but `AsyncBlock<F>`, whose
    `Future` impl gives the same bound; an async fn stays the RPIT over it. An async body whose returns
    name no type and whose tail is `()` has `()` returns (the cancel path's `return coroutine_cancel()`),
    as rustc unifies every return with the one return type.
  - The layout gate: sema's and mono's engines size `AsyncBlock<F>` from its declared fields, codegen
    with the frame; for a future only codegen's answer is checked against `llvm::DataLayout`.
  - Not done yet (R3 follow-ups): an enum or union holding a future by value (`Option<F>` of an async
    block's future) is refused — codegen lays enums out before it can generate async bodies; every local
    is in the frame, not only those live across an await point, and states do not share storage (rustc
    overlaps them); an async fn's pattern parameters and a by-value `self` are not moved into the body
    whole; a future's size in a const context (sema's and mono's engines) does not count its frame, and
    the layout gate checks only codegen's answer for a future; a non-generic async fn of a precompiled
    library held by value in another module needs its body there (untested).
  - Polling a completed future panics in `poll`, as rustc's; a state the body does not know traps.
- R4, series async-exec (2026-12-31): the executor on the fiber scheduler (logos.lcm.fiber, task.logos).
  - `spawn_task(f) -> JoinHandle<T>` puts the future on the heap as a task of this thread's executor: one
    fiber per scheduler, spawned by the first `spawn_task` and gone when no task is left. It polls the
    tasks ready at the start of a round, then yields to the other fibers of the thread (a task that wakes
    itself each poll cannot starve them); with none ready it parks. `JoinHandle` is a future (so a task
    awaits it, and a fiber waits with `get()`); dropping it detaches the task, which runs to completion,
    as tokio's. `is_finished()`. Panics with no scheduler on the thread.
  - A task's waker: states idle / scheduled / running / notified / done; a wake while the task runs
    queues it again after the poll. Woken on its own thread it goes to the executor's FIFO and resumes
    the executor fiber if that parked; woken on another worker of the pool it goes to a lock-free stack
    of the executor and, if the executor parked, through `logos_xwake` to its thread, as `get()`'s does.
    The executor and a remote waker race on one `idle` flag by read-modify-writes (the pair the thread
    pool's `sleeping` flag needed in R1). A waker woken on another thread of a task whose thread is not a
    pool worker panics: nothing could wake it.
  - Memory: a task is counted (the handle, each waker, one reference while queued or running), in one
    allocation with its output; the output is kept for the handle. A pending task that nothing can wake
    any more (no waker, no handle) is freed and its future dropped, as a dropped future is.
  - `on_fiber(g)` (D3): runs `g` on a fiber of its own, started at the first poll, and completes with its
    value; dropping the future does not stop the fiber (its value is then dropped). A task that calls
    fiber-blocking code directly parks the executor fiber and the thread's other tasks with it (D4).
  - D4's warning for a blocking call off any fiber belongs to the executor without fibers (R7): on the
    fiber scheduler every task runs on a fiber.
  - Fixed on the way: a match or `if let` binding that shadows the scrutinee it moves out of (`match w {
    Some(w) => consume(w) }`) double-dropped the outer `w`: its moved marks were made by name after the
    arm's bindings were in scope, so they went to the inner binding; they are now found by the
    variable's slot. `RawWakerVTable::new(..)` in a static was initialized at run time in the executable,
    and a library's metacall JIT found no definition: with no `const fn` yet the table's fields are
    public and the stdlib spells its tables as literals (constant data). The layout gate's exemption for a
    future (R3) covers every aggregate holding one by value (the task cell). `AtomicI64::swap`.
  - Not yet: a `JoinHandle::abort` (tokio) / cancel; `spawn_task` across threads (`submit_to`); a blocking
    `block_on` off fibers (R7); `Send` checks on what a task captures (R6's analysis).
- R5 (first part), series async-io (2027-01-01): async I/O on the reactor, with cancellation on drop
  (D5), for sockets, timers and files already open.
  - The completion record (std.rt.fiber, `IoOp`): a future holds it by value, so no allocation; it is
    submitted at the future's first poll, when the future is pinned. Its `user_data` is the record's
    address with bit 0 set, which tells it apart from a parked fiber's (fiber pointers are 8-aligned,
    and 0 stays the notify-fd poll's). The reactor stores the CQE's result in the record and wakes
    the stored waker: a task's re-queues the task, `get()`'s unparks the fiber. An operation in
    flight counts in the reactor's parked count like a parked fiber, so the thread pool's loop and
    `reactor_run` block in the reactor while only futures wait.
  - Cancellation: dropping a record whose operation is in flight submits IORING_OP_ASYNC_CANCEL for
    it, then drives this thread's reactor until the operation's own completion arrives (with
    -ECANCELED, or with its result when it finished first). Only then are the record and the
    borrowed buffer let go, so the kernel never writes into memory the caller got back. This is the
    Rust API D5 chose: borrowed buffers, not tokio-uring's owned ones. An accept that completed while
    being cancelled closes the new socket; a connect that was never handed out closes its socket.
  - The epoll engine (ADR 0068, thread_epoll.c) does ASYNC_CANCEL as the kernel does: a parked
    operation or a timeout with the target `user_data` completes with -ECANCELED; one whose
    completion is already queued is not found (-ENOENT). thread_uring.c: `logos_io_uring_prep_cancel64`.
  - logos.std.io.aio: `sleep(Duration)`, `sleep_ms` and `timeout(d, f) -> Result<F::Output, Elapsed>`
    (tokio's); `accept(&TcpListener)`, `connect(ip, port)`, `recv(&TcpStream, &mut [u8])` and
    `send(&TcpStream, &[u8])`; `read_at(&File, &mut [u8], off)`, `write_at` and `fsync`. Each
    operation is a named `!Unpin` future (`AcceptOp<'a>`, `RecvOp<'a>`, ...) that borrows what it
    reads or writes. Results are `Result<_, IoError>` (std.io.error). Polling with no reactor on the
    thread panics. The fiber-parking functions of std.io.net (`async_recv`, ...) stay as they were;
    they allocate nothing, while `get()` on a future allocates its wake state.
  - Tests: aio_sleep, aio_tcp (an echo server and three clients on one thread), aio_cancel (a
    timeout around an accept and a recv; a recv and a sleep polled once and dropped outside any task;
    the cancelled buffer stays untouched), aio_file, aio_pool (timers and cancellation on two
    workers of the thread pool). The first four, and aio_pool, are also in the Android gate, so the
    epoll engine's cancellation runs under qemu.
  - Compiler bugs found on the way, both not async-specific, fixed:
    - A closure that named a package-level `let` or static captured it as if it were a local. The
      env then held a slot with no source place, and the borrow checker's lowering aborted (an ICE on
      any closure or async body reading such a constant). It is now named, not captured, as rustc
      captures only upvars.
    - A path call of an associated fn (`Tr::m(&mut w)`, `W::st(&mut w)`, `Future::poll(p, cx)`)
      compared the argument with the impl's lifetime parameter as written: `impl<'a> Tr for W<'a>` at
      `W<'static>` was refused with a variance mismatch. The impl's binders are now instantiated from
      the arguments, as the method-call site does.
  - Seen, not changed: a closure inside an `unsafe` block does not inherit the unsafe context
    (fail/unsafe_closure_inherit pins this), while rustc's unsafety is lexical and lets such a
    closure call an unsafe fn. The aio futures put `unsafe` inside their closures.
- R5 (second part), series async-io2 (2027-01-01): the rest of what a program waits on, so that a
  task never needs a fiber for I/O.
  - Files: `open_file(path)`, `create_file(path)`, `open_file_with(path, flags, mode)` (close-on-exec
    added, as on the epoll engine) give a `File` (IORING_OP_OPENAT; std.io.fs `file_from_raw_fd`
    wraps the descriptor); `close_file(f)` closes one (IORING_OP_CLOSE, `File::into_raw_fd`). An
    open that completed while its future was dropped closes the new descriptor; a close future
    dropped before it ran, or cancelled, closes synchronously, so a descriptor is never leaked.
  - Paths: `remove_file`, `remove_dir`, `create_dir`, `rename`, as Rust's std::fs
    (IORING_OP_UNLINKAT, MKDIRAT, RENAMEAT; the epoll engine does them at once, as it does a
    regular file's read). A path with a NUL byte of its own is refused with InvalidInput, as Rust's.
    Each future owns its NUL-terminated copy of the path.
  - Vectored I/O: `read_vectored_at` / `write_vectored_at` on a `File`, `recv_vectored` /
    `send_vectored` on a `TcpStream`, over `&mut [&mut [u8]]` and `&[&[u8]]` (IORING_OP_READV,
    WRITEV). The future builds its `iovec` array when it is made (one allocation); Rust's
    `IoSlice` / `IoSliceMut` are not there yet, as the stdlib's `IoSlice` (logos.lcm.io.write) has
    no lifetime.
  - UDP: `recv_from(&UdpSocket, &mut [u8]) -> Result<(usize, SockAddr4), IoError>` and
    `send_to(&UdpSocket, &[u8], SockAddr4)` (IORING_OP_RECVMSG, SENDMSG). The `msghdr` points into
    the future, so it is filled in at the first poll, once the future is pinned. std.io.net gained
    `SockAddr4::ip()` / `port()` (host order), `Copy` for `SockAddr4` and `UdpSocket::raw_fd`.
  - Processes: `wait_child(&mut Child) -> Result<ExitStatus, IoError>`, as tokio's `Child::wait`:
    a child that has exited is reaped at the first poll; otherwise a pidfd of the child is polled
    on the reactor (IORING_OP_POLL_ADD) and the child reaped when it becomes readable. Dropping the
    future cancels the poll and closes the pidfd; the child stays to be waited for again.
  - Readiness: `readable(fd)` / `writable(fd)` wait for a descriptor the caller keeps open (a
    child's pipe, a descriptor from C).
  - The epoll engine gained recvmsg, sendmsg, unlinkat, mkdirat and renameat; thread_uring.c the
    matching `logos_io_uring_prep_*` wrappers; fs_meta.c `logos_errno` for an extern call that
    reports failure as -1 (pidfd_open).
  - Tests: aio_open (create, write, close, reopen read-only; a missing file, a NUL path, a close
    future dropped unpolled), aio_udp (an answering server and two clients; a recv_from cut short
    by a timeout leaves its buffer untouched), aio_vectored (a file and a socket pair), aio_child
    (two children waited for while a timer task runs; a child already exited; a wait cut short by a
    timeout, then a second wait; a child's stdout pipe becoming readable), aio_paths. All five are
    in the Android gate too.
  - Not in R5: a `File` still opens an io_uring of its own for its synchronous calls, so an async
    open pays for one ring per file (std.io.fs's design, unchanged); statx / metadata, splice and
    sendfile, IPv6 and Unix-domain sockets. The fiber-parking functions of std.io.net are as before.
- R6 (first part), series async-trait (2027-01-01): `async fn` in traits, as Rust 1.75's.
  - Grammar: a trait method takes `async fn` / `async unsafe fn`; the qualifier's node is the FN's
    FN_QUAL (trait_fn_kw / unsafe_kw), which fn_node_is_async_ already reads.
  - Sema: a trait's `async fn m(..) -> R` is `fn m(..) -> impl Future<Output = R>`, an RPITIT (ADR
    0041 D6): an opaque type of the trait over Self, the trait's and the method's parameters,
    capturing the method's lifetimes, so a future borrowing `&self` holds the borrow until it is
    awaited or dropped (E0506 on a write meanwhile). An impl supplies it with an `async fn` (the
    refusal of R2 is gone) or a plain fn returning `impl Future<Output = R>`, or the reverse. A
    default async body works, as any default RPITIT body now does. Calls through a bound, on the
    concrete type and by path (`Tr::m(&x)`, `<T as Tr>::m(&x)`) all see the future; `self:
    Box<Self>` and an associated `async fn` without a receiver too. Such a trait is not dyn
    compatible (E0038), as rustc's.
  - RPITIT gaps found on the way, fixed (not async-specific):
    - A trait method returning `impl Trait` with a default body kept its own transparent return, so a
      call through a bound met a type with no bounds (E0599 on `m.mk().get()`). The trait declares
      its opaque type whether or not the method has a body; each impl that keeps the default
      supplies the hidden type through the default's copy.
    - An impl returning a concrete type where the trait returns `impl Trait` (rustc's refining impl)
      registered no hidden type, and mono met an unresolved call (an ICE). The concrete type is now
      the trait opaque type's hidden type at that Self.
    - Nothing checked the impl's return against the trait's `impl Trait` bounds: `impl Get<i64>`
      for the trait's `impl Get<i32>`, `async fn -> i64` for the trait's `-> i32`, or a concrete
      type that does not implement the bound were all accepted. The impl's type at each `impl Trait`
      position must now meet the trait's bounds (E0277; E0271 for an associated type, as rustc's).
    - An `impl Trait` nested in the trait's return (`(impl Get, i64)`) failed the signature
      comparison against the impl's; the opaque positions are now compared apart.
  - Not done: rustc's `refining_impl_trait` warning on a refining impl; `Send` bounds on a trait's
    futures (`-> impl Future<Output = R> + Send`, the trait-variant pattern) wait for R6's `Send`
    analysis.
  - Tests: async_fn_in_trait, rpitit_default_and_refine (rustc 1.100.1 prints the same lines);
    fail/async_fn_trait_output_mismatch, rpitit_impl_bound_mismatch, rpitit_refine_unmet_bound,
    async_fn_trait_dyn_refused, async_fn_trait_borrow_held. fail/async_fn_trait_impl_refused is
    gone.
- R6 (second part), series async-closure (2027-01-01): async closures and `AsyncFn*` bounds, as Rust
  1.85's.
  - HIR: `async [move] |p..| [-> R] B` is a closure (it keeps IS_ASYNC; origin AsyncClosure) whose
    body is `AsyncBlock::new(|mut __task_context: ResumeTy| -> R { let p = p; ..; B })`, the
    lowering of an `async move` block over the parameters. A parameter that is a pattern is not moved
    whole into the future; its bindings are, as the block captures them.
  - Sema: the inner body moves every binding of the async closure's frame into the future (its
    parameters and the locals of B), and takes the closure's captures as the closure holds them. The
    closure's type records that it is async and whether it LENDS: its future borrows the closure when
    the future reaches a capture through the closure (a capture the closure owns, or one it holds by
    `&mut`); a shared-reference capture is copied into the future, which then does not borrow the
    closure (rustc's "captures state from its environment").
  - A lending closure implements no `Fn*` trait (rustc's refusal, with its sentence), since
    `Fn::call`'s output cannot borrow the callee; a non-lending one is an ordinary `Fn*` closure
    returning its future. Called directly, a lending closure's future holds the call's autoref of
    the closure: `drop(f)` while the future lives, or two live futures of a mutating closure, are
    E0505 / E0499 as in rustc.
  - `AsyncFn(A..) -> R`, `AsyncFnMut`, `AsyncFnOnce` are lang items in logos.lang.ops and in the
    prelude, as rustc's 2024 prelude. Sema reads the bound as the Fn-family bound of the same level
    whose output is a type parameter of its own bounded `Future<Output = R>`
    (`desugar_async_fn_bounds_`, appended after the written parameters; rustc's `CallRefFuture`).
    Async closures (lending ones by their family), closures returning futures and async fns meet it.
    Through the bound, a call's future may hold the borrow of `f`.
  - Instance-checked: the borrow checker judges a generic body at its instances, so `drop(f)` with a
    future of `f(..)` alive is refused where the future borrows (a lending closure), and accepted
    where it does not; rustc refuses it in the generic body. The same holds for an RPIT that captures
    a lifetime its hidden type does not use (DIVERGENCES A4).
  - Not yet: a lending closure through `AsyncFnOnce`, and a lending closure whose body moves a
    capture out (rustc's AsyncFnOnce-only closure): both refused with "not supported yet (ADR 0069
    R6)"; `async` closures as `dyn AsyncFn*` objects.
  - Found on the way, fixed (not async-specific):
    - An opaque type's identity was its name only: `wrap(a)` and `wrap(b)` over two closure literals
      interned as one `impl Trait` type, and the second call ran the first closure. An opaque
      instance is now its key and its arguments (closure identity included).
    - A grammar rule that spread another's keys dropped IS_MOVE from `async move |..|`: the spread
      skipped the span keys by code, and RAW_LINE shares its code with IS_MOVE (peg_gen_cpp now skips
      them only where the rule itself does not set that code).
  - Tests: async_closure_call, async_fn_bound, rpit_closure_arg_identity; fail/async_closure_fn_bound_lending
    (was async_closure_refused), async_closure_future_outlives, async_closure_mut_calls_overlap,
    async_closure_capture_outlived, async_fn_mut_bound_overlap, async_fn_bound_future_outlives,
    async_fn_once_bound_lending, async_closure_lending_once, rpit_closure_arg_distinct.
- R6 (third part), series async-send (2027-01-01): `Send` analysis of futures, as rustc's coroutine
  witness.
  - Sema records, at each await point of an async body (the HIR's `coroutine_suspend` call), the body's
    bindings in scope; when the body is done it keeps those live there as the body's INTERIOR: a value
    not definitely moved out that has drop glue (it is dropped after the await point), or one read after
    it, on this pass or on a later pass of a loop that encloses the await point and not the binding.
    Reads are stamped on a clock by every name lookup while an async body is lowered (a lookup that is
    no read only makes a value live, the safe direction). The awaited future is such a value, so a
    future awaiting one that is not Send is not Send.
  - The interior rides on the body closure's type (CLOSURE_INTERIOR, beside the captures): substituted
    per instance, persisted in an archive, part of the type's identity. Sema's and mono's auto-trait
    rules require it of a future as they require the captures (mono had no closure rule at all: every
    closure was `!Send` there). The diagnostic names the value: "the future holds a value of type
    'Rc<i32>' across an await point, and that type is not Send".
  - A trait's `-> impl Future<Output = R> + Send` now binds an impl's `async fn`: the type sweep's probe
    of an opaque type whose hidden type is not known yet registers the deferred check it registers
    outside a probe. The auto-trait cycle guard keyed types by their printed form, and every async body
    prints `|ResumeTy| -> R`: a second body read as a cycle and passed; a type holding a closure is now
    keyed by its interned identity too.
  - Divergences (DIVERGENCES A4): a value moved out before the await point is not held even if it was
    borrowed first (rustc keeps such a local live and refuses); the temporaries of the statement around
    an `.await` are not counted yet.
  - Tests: async_send; fail/async_send_rc_read_after, async_send_rc_dropped_after,
    async_send_awaited_future, async_send_ptr_in_loop, async_send_trait_future,
    async_send_generic_instance (rustc 1.100.1 gives the same verdicts, `dropped_before` excepted).
- R6b, series async-frames (2027-01-01): recursion, boxed and on a heap frame stack.
  - Boxing works as rustc's remedy for E0733: `Box::pin(f(n - 1)).await`. core's `impl Future for
    Pin<P>` cannot be written over every `P: DerefMut<T>` (Logos's `Deref` takes its target as a
    parameter, which such an impl would leave unconstrained), so the pointers are spelled out:
    `Pin<&mut F>` (logos.lang.future) and `Pin<Box<F, A>>`, with `Box<F, A>` for an Unpin `F`
    (logos.mem.boxed, beside `Box::try_new_in`, `pin_in`, `into_pin`).
  - The coroutine transform moved every stack slot of a body into its frame, so the recursive call's
    future, on its way into the box, made the frame contain itself. A slot that holds a future of an
    async body now stays on the stack if no await point lies between two of its uses (through the
    addresses computed from it; a held future's drop is such a use): any body's, not only its own,
    since with mutual recursion boxed on one side the other body's frame may be laid out first and
    would then hold the boxing body's future by value. A slot live across an await point whose type
    holds the body's own frame, through the frames laid out so far, is E0733, as before. Mono revealed the opaque types in a body's interior (R6's third
    part), and a recursive body's interior holds its own future: each level unfolded the body again
    (exponentially, for two recursive awaits). The interior now keeps them opaque, with their arguments
    substituted, and mono's auto-trait rule reveals one when it judges it.
  - Boxed futures still nest their polls: each level's poll calls the next one's on the thread's stack
    (a fiber's 256 KiB held some 180 levels at -O0), and a wake polls the whole chain. logos.mem.frames
    does for futures what ADR 0070's frame stack does for C++ coroutines. `fs.call(fut)` puts the
    callee's future in a frame of a `FrameStack`; awaited under `fs.run(root)`, the call goes on the
    run stack instead of being polled, the caller returns Pending, and the driver polls the topmost
    call alone; when it completes the driver pops it and resumes its caller, which takes the output.
    The thread's stack stays flat at any depth (100000 levels in 40 MB of frames, 0.03 s at -O2), and
    a wake polls only the frame that waits. Frames are cut from 64 KiB blocks by a moving top (a
    segmented stack; a larger frame gets a block of its own; an emptied block is kept as the one spare),
    and freed from the top (one freed under a live one is marked and given back when the top comes down
    to it). Past the byte limit (64 MiB by default) `call` gives `AllocError`, and so does every later
    one until `clear_exhausted`. Dropping a run drops the calls' futures from the top, each drop
    shallow. Awaited outside a run, a call is polled in place, as a box. Calls on one stack run one at a
    time, the later one first. `FrameStack` is also an `Allocator`, for `Box::try_new_in(f, &fs)`.
  - Tests: async_frame_stack, async_recursion_boxed; fail/async_recursion_held, async_recursion_mutual.
- R7, series async-loop (2027-01-02): an executor without fibers, driven from a plain loop.
  - The executor of R4 gets a second mode: a thread with no fiber scheduler has a loop executor (the
    same tasks, queues and wakers, no executor fiber), made on first use and kept in a thread-local
    slot of the runtime (`logos_loop_exec_*`: x86-64 assembly, C elsewhere). `spawn_task` with no
    scheduler puts the task there. Whoever drives the loop polls a round (`loop_run_round`); a task
    woken on another thread goes to the stack of remote wakes and, if the driver waits, through the
    `unpark` hook the driver installed. Nothing in lcm depends on the OS: on a target without a
    context switch (WebAssembly) the target's event loop is the driver and brings its own wait.
  - `block_on(f)` (std.rt.fiber) is the driver for a thread of the OS: it polls `f` and the loop
    executor's tasks, and while none is ready it waits on the thread's reactor (made if the thread has
    none), where an eventfd of the thread is polled too: a wake from another thread that finds the
    loop waiting writes it. So timers, sockets and files work off fibers as on them. The driver, the
    eventfd and a reactor it made last for the thread, as the loop executor does. On a fiber
    `block_on(f)` is `f.get()`: it parks the fiber, not the thread.
  - D4: a fiber-blocking call off any fiber blocks the thread, with a warning on stderr once per
    operation. The reactor's park (`reactor_submit_and_park`, under the TCP calls and `fiber_sleep_*`)
    gave -EINVAL off a fiber; it now takes the completion on a record on the stack and drives the
    reactor until it arrives. A `block_on` inside another one runs, blocking the outer loop, and warns.
    The user's call site would need `#[track_caller]`: the warning is keyed by the stdlib operation.
    `get()` stays a panic off fibers (D3), and the fiber scheduler's channels and latches do not
    block a thread yet.
  - Fixed on the way: every task leaked its 16-byte table of operations (R4): it is freed with the
    task.
  - Tests: async_block_on (timers, `timeout`, tasks, a wake from another OS thread for the root and
    for a task, D4's blocking sleep and nested `block_on`), async_block_on_tcp (aio_tcp's echo server
    with no fiber anywhere).
