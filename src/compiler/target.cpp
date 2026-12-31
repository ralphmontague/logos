// Logos project — https://github.com/victor-smirnov/logos
#include "target.hpp"

#include <llvm/Config/Targets.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Type.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <format>
#include <memory>
#include <mutex>

namespace logos::compiler {
namespace {

std::string g_target;          // empty: the host

const std::string& host() {
    static const std::string h = llvm::Triple::normalize(llvm::sys::getDefaultTargetTriple());
    return h;
}

void init_backends() {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();   // inline asm (asm!) is parsed by the object streamer
#if defined(LLVM_HAS_AARCH64_TARGET)
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
        LLVMInitializeAArch64AsmParser();
#endif
#if defined(LLVM_HAS_X86_TARGET)
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
#endif
    });
}

std::unique_ptr<llvm::TargetMachine> machine(const std::string& triple, std::string* why) {
    std::string err;
    const llvm::Triple t(triple);
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(t, err);
    if (!target) { if (why) *why = err; return nullptr; }
    llvm::TargetOptions o;
    return std::unique_ptr<llvm::TargetMachine>(
        target->createTargetMachine(t, "generic", "", o, llvm::Reloc::PIC_));
}

// Where two data layouts lay a scalar out differently, or "".
std::string layout_difference(const llvm::DataLayout& a, const llvm::DataLayout& b) {
    if (a.isLittleEndian() != b.isLittleEndian()) return "byte order";
    llvm::LLVMContext ctx;
    struct Named { const char* name; llvm::Type* type; };
    const Named types[] = {
        {"i8", llvm::Type::getInt8Ty(ctx)},     {"i16", llvm::Type::getInt16Ty(ctx)},
        {"i32", llvm::Type::getInt32Ty(ctx)},   {"i64", llvm::Type::getInt64Ty(ctx)},
        {"i128", llvm::Type::getInt128Ty(ctx)}, {"f32", llvm::Type::getFloatTy(ctx)},
        {"f64", llvm::Type::getDoubleTy(ctx)},  {"ptr", llvm::PointerType::get(ctx, 0)},
    };
    for (const Named& n : types) {
        if (a.getTypeAllocSize(n.type) != b.getTypeAllocSize(n.type))
            return std::format("the size of {}", n.name);
        if (a.getABITypeAlign(n.type) != b.getABITypeAlign(n.type))
            return std::format("the alignment of {}", n.name);
    }
    return {};
}

} // namespace

const std::string& host_triple() { return host(); }
const std::string& target_triple() { return g_target.empty() ? host() : g_target; }
bool target_is_host() { return target_triple() == host(); }

void init_llvm_targets() { init_backends(); }

bool set_target_triple(const std::string& triple, std::string* why) {
    init_backends();
    const std::string norm = llvm::Triple::normalize(triple);
    std::string err;
    auto tm = machine(norm, &err);
    if (!tm) { if (why) *why = std::format("no backend for `{}`: {}", triple, err); return false; }
    auto hm = machine(host(), &err);
    if (!hm) { if (why) *why = std::format("no backend for the host `{}`: {}", host(), err); return false; }
    const std::string diff = layout_difference(tm->createDataLayout(), hm->createDataLayout());
    if (!diff.empty()) {
        if (why) *why = std::format("`{}` lays scalars out unlike the host `{}` ({} differs); the compiler "
                                    "computes layouts and runs metaprograms on the host", triple, host(), diff);
        return false;
    }
    g_target = norm;
    return true;
}

const TargetCfg& target_cfg() {
    static std::string for_triple;
    static TargetCfg cfg;
    if (for_triple == target_triple() && !cfg.arch.empty()) return cfg;
    const llvm::Triple t(target_triple());
    TargetCfg c;
    c.arch = std::string(llvm::Triple::getArchTypeName(t.getArch()));
    if (t.getArch() == llvm::Triple::x86) c.arch = "x86";
    if (t.isAndroid()) c.os = "android";
    else if (t.isOSLinux()) c.os = "linux";
    else if (t.isOSDarwin()) c.os = "macos";
    else if (t.isOSWindows()) c.os = "windows";
    else c.os = "unknown";
    if (t.isAndroid()) c.env = "";
    else if (t.isMusl()) c.env = "musl";
    else if (t.isGNUEnvironment()) c.env = "gnu";
    c.family = t.isOSWindows() ? "windows" : (t.isOSLinux() || t.isAndroid() || t.isOSDarwin() || t.isOSFreeBSD()) ? "unix" : "";
    c.endian = t.isLittleEndian() ? "little" : "big";
    c.pointer_width = t.isArch64Bit() ? "64" : t.isArch32Bit() ? "32" : "16";
    cfg = c;
    for_triple = target_triple();
    return cfg;
}

const char* target_objcopy() {
#if defined(LOGOS_LLVM_OBJCOPY)
    if (!target_is_host()) return LOGOS_LLVM_OBJCOPY;
#endif
    return "objcopy";
}

const char* target_objcopy_bfd() {
    const llvm::Triple t(target_triple());
    switch (t.getArch()) {
        case llvm::Triple::aarch64: return "elf64-littleaarch64";
        case llvm::Triple::x86_64:  return "elf64-x86-64";
        default:                    return "elf64-x86-64";
    }
}

} // namespace logos::compiler
