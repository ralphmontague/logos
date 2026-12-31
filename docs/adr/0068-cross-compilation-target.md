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

- The x86-64 assembly of the runtime: `stdlib/rt/fiber_ctx.S`, `atomic_ops.S` (and the C++ reactor's
  `fiber_switch.S`, `morestack.S`). Without them a program with fibers does not link for aarch64.
- An I/O engine on epoll: the stdlib's reactor, sockets, files and processes are on io_uring, which Android
  does not let applications use (`io_uring_setup` gives EACCES on the device, ENOSYS under qemu-user);
  `thread_uring.c` is not built for an Android target.
- `asm!` knows x86-64 registers only.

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
