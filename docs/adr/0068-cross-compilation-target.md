# ADR 0068. logosc --target: code for another machine, starting with Android

Status: PROPOSED (User asked what building programs for Android takes, then to start, 2026-12-31). Series
`android-target`.

## Problem

logosc emitted code for the machine it ran on only: `getDefaultTargetTriple()` and `InitializeNativeTarget()`
at each lowering, the `cfg` keys `target_arch` / `target_os` from the compiler's own `#if`s, the archive
metadata wrapped by GNU objcopy as `elf64-x86-64`. A program for Android (an arm64 tablet on Android 16 is
the first device) could not be built.

## Decision

**D1. `--target=<triple>` names the machine of the emitted code, and nothing else.** The compiler's own work
stays the host's: it computes layouts, runs metaprograms and metacalls in its JIT, and reads the stdlib's
metadata, all on the host. The JIT runs only in the compiler; nothing is compiled on the device.

**D2. A target is admitted only when it lays scalars out as the host.** The same size and ABI alignment of
i8 … i128, f32, f64 and a pointer, and the same byte order (`target.cpp`, from the two backends' data
layouts). Then every size and offset computed on the host is the target's. aarch64 Linux and Android pass from
x86-64 Linux; i686 is refused ("the alignment of i64 differs"), and so is a triple without a backend.

**D3. What follows the target.** The module's triple and data layout; the backend CPU (`native` is the host's
CPU for the host only, another target gets its `generic` unless `-C target-cpu` names one of its CPUs); the
`cfg` keys, by Rust's names (`target_arch`, `target_os` "android" / "linux", `target_env`, `target_family`,
`target_endian`, `target_pointer_width`); the ELF of the archive's metadata members (LLVM's objcopy, which has
every backend, for another target). What stays the host's: the metaprogram and metacall modules, and the -O0
JIT objects of a pipelined build's metadata archive (a dependent's metaprograms run them). `Jit::add_module`
gives every module the JIT's triple and data layout, so a module lowered for the target is taken (D2 makes that
sound).

**D4. The stdlib for a target is built for the linker only.** `LOGOS_TARGETS` (e.g. `aarch64-linux-android29`)
builds each stdlib layer with `--target` from the host's metadata archives, into `lib/logos/<triple>/`, and the
C runtime with the clang of the same LLVM against the target's sysroot (`LOGOS_ANDROID_NDK` for an Android
triple, `LOGOS_TARGET_SYSROOT` otherwise). A program for the target is compiled against the host's stdlib and
linked, with the NDK for Android, against these. The metadata of a target archive is the host's: the stdlib
has no `cfg` on the target.

## Not yet (the next steps)

- The C++ reactor's x86-64 assembly (`src/reactor/fiber_switch.S`, `morestack.S`): logos::reactor is not
  built for a target.

## The runtime on AArch64 (series `android-fibers`)

- `fiber_ctx_aarch64.S`: the switch saves x19..x28, x29, x30 and d8..d15 in a 160-byte frame on the
  fiber's own stack and keeps only sp in `FiberCtx` (word 6). `FiberCtx` is seven opaque words in Logos;
  `logos_fiber_ctx_init(ctx, top, f, arg)` (one per architecture, x86-64 included) prepares a new fiber,
  so the Logos side no longer knows the registers.
- `fiber_tls.c` (the per-thread pointers and the wake hook) and `atomic_ops.c` (C11) stand for the x86-64
  assembly on every other target.
- The target's `metaprog_stubs.c` is built without the weak fiber stubs (`LOGOS_RT_NO_FIBER_STUBS`):
  they serve the host JIT only, and a link that reached them first took them for the real accessors.
- Of the corpus's fiber and atomics programs, all below the I/O reactor run as expected under qemu and on
  the device; ten needed the reactor (io_uring), see the next section.

## I/O without io_uring (series `android-epoll`)

Android does not let applications use io_uring (`io_uring_setup` gives EACCES on the device, ENOSYS under
qemu-user). The stdlib reaches io_uring only through the C functions of `thread_uring.c`, with opaque ring,
SQE and CQE pointers, so `thread_epoll.c` gives the same functions over epoll and a user-space submission
and completion queue, and the Logos side does not change. A target's C runtime has it in place of
`thread_uring.c`.

- An operation on a descriptor that can wait (socket, pipe, eventfd, terminal) is parked until epoll says
  the descriptor is ready, then done with the non-blocking form of its call; on a regular file (epoll
  refuses one, EPERM) it is done at once, as io_uring's worker would. Several operations parked on one
  descriptor share its registration (the union of what they wait for).
- A multishot poll is edge-triggered: one completion per wakeup, as io_uring's. Level-triggered, the
  thread reactor's drain of completions, which reads its eventfd only afterwards, found a new one on
  every pass and never slept.
- A timeout is a deadline that bounds `epoll_wait` and completes with -ETIME.
- `connect` is done at once, blocking: a non-blocking one would leave O_NONBLOCK on a socket the Logos
  side does not expect it on.
- `android_compat.c`: a weak `pidfd_open` over the system call for an API level below 31, where Bionic
  has none (std.process).

The gate's list grown by every corpus program that builds without fixtures and uses fibers, threads,
sockets, HTTP, processes or files (309, to 390) ran as each `.expected` says under qemu, in 14 minutes; the
gate keeps 110 of them (35 s). On the device, linked dynamically at API 29: net_basic, http_roundtrip,
http_workers_basic, http_keepalive, http_serve_bounded, process_basic, process_lines, fiber_thread_future,
fiber_sleep_ms and fs_basic exit as expected.

## asm! on AArch64 (series `asm-aarch64`)

`asm!` follows rustc's AArch64 rules (rustc_target asm/aarch64.rs, rustc_codegen_llvm asm.rs) when the target
is aarch64:

- Classes `reg` (i8..i64), `vreg` and `vreg_low16` (i8..i64, f32, f64); `preg` is refused, as the x86-only
  classes are unknown.
- Explicit registers x0..x30 / w0..w30 and v/b/h/s/d/q0..31. Refused as rustc does: x19 (LLVM's), x29 / fp,
  x30 / lr, sp, xzr; x18 on Android, Darwin, Windows and Fuchsia (the platform register).
- Modifiers `x` (default) and `w` on `reg`; `b h s d q v` on vector registers.
- Without `preserves_flags` the clobber is `cc` (NZCV); the dialect is LLVM's only one (`att_syntax` is
  refused, x86 only).
- Codegen as rustc's: an explicit vector register is named by the operand's width (`{d0}` for an f64), and a
  scalar in `vreg_low16`, or an i8 in `vreg`, goes in as lane 0 of a 128-bit vector, since LLVM takes
  neither directly.

`pass/inline_asm_aarch64` computes the same values with AArch64 and x86-64 `asm!` under `cfg(target_arch)`;
the host suite runs the x86-64 arm, the Android gate the AArch64 one under qemu, and checks six refusals.

## Measured (2026-12-31)

- 300 corpus programs drawn at random, compiled for `aarch64-linux-android29`, linked statically, run under
  qemu-aarch64: 294 as their `.expected`, 2 do not link (fibers: the uring wrappers), 4 need fixture archives
  the sample did not pass (they pass on the host).
- `hello` linked dynamically (`-z max-page-size=16384`) runs on the device (14 KiB).
- The stdlib for the target: seven layers, about 2.5 minutes at -O2.

## Gate

`logos_09_android_cross` (`tests/logos/android_cross_gate.sh`): the 56 programs of `android_cross.list`
compiled for the build's Android target and run under qemu-aarch64, each as its `.expected` says; the object is
aarch64; i686 is refused for its layout. Skipped (77) without an Android target or qemu-aarch64.
