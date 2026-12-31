// Logos project — https://github.com/victor-smirnov/logos
//
// target — the machine logosc emits code for: `--target=<triple>`, or the host.
//
// Only the code of the program or library being built is the target's. Everything
// else stays the host's: the compiler computes layouts, runs metaprograms and
// metacalls in its JIT, and reads the stdlib's metadata, all on the host. So a
// target is admitted only when it lays scalars out as the host does (the same size
// and ABI alignment of every integer, float and pointer, the same byte order):
// aarch64 Linux or Android from x86-64 Linux, for one.
#pragma once

#include <string>

namespace logos::compiler {

// The target's normalized triple: --target's, or the host's.
const std::string& target_triple();
// The host's (the JIT's): LLVM's default triple.
const std::string& host_triple();
bool target_is_host();

// --target: refuses a triple LLVM has no backend for, or whose scalars are laid
// out unlike the host's; *why says which. Call before anything is lowered.
bool set_target_triple(const std::string& triple, std::string* why);

// Registers the host's backend and the target's, once (each lowering calls it).
void init_llvm_targets();

// The target as `cfg` sees it (Rust's names): target_arch "x86_64" / "aarch64",
// target_os "linux" / "android" / "macos", target_env "gnu" / "musl" / "",
// target_family "unix", target_endian, target_pointer_width.
struct TargetCfg {
    std::string arch, os, env, family, endian, pointer_width;
};
const TargetCfg& target_cfg();

// The objcopy that writes the target's objects: GNU objcopy for the host (as
// before), LLVM's (built with every backend) for another target.
const char* target_objcopy();
// objcopy's BFD name for a relocatable ELF object of the target (the archive's
// metadata members): "elf64-x86-64", "elf64-littleaarch64".
const char* target_objcopy_bfd();

} // namespace logos::compiler
