// src/compiler/llvm_compat.hpp
//
// Thin shims over the handful of LLVM/MLIR C++ APIs that changed signature
// across the LLVM releases Logos supports. Logos builds against the
// distribution's STOCK LLVM/MLIR (series 20 and 22). The version split is
// centralised here, gated on LLVM_VERSION_MAJOR, so the rest of the compiler
// stays version-agnostic. The `>= 22` splits were written against 22 with 20 on
// the other side; series 21 (refused by CMake as KNOWN_BAD) was not rebuilt, so
// some of its APIs may sit on either side.
#pragma once

#include <memory>

#include <llvm/Config/llvm-config.h>
#include <llvm/ADT/APFloat.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <mlir/Conversion/SCFToControlFlow/SCFToControlFlow.h>
#include <mlir/Dialect/Arith/IR/Arith.h>
#include <mlir/Dialect/LLVMIR/LLVMAttrs.h>
#include <mlir/Dialect/LLVMIR/LLVMDialect.h>
#include <mlir/IR/Builders.h>
#include <mlir/IR/BuiltinAttributes.h>
#include <mlir/IR/BuiltinTypes.h>
#include <mlir/Pass/Pass.h>

namespace logos::compat {

// SCF→ControlFlow lowering pass: `createConvertSCFToCFPass` (≤20) was renamed
// to `createSCFToControlFlowPass` (≥21).
inline std::unique_ptr<mlir::Pass> create_scf_to_cf_pass() {
#if LLVM_VERSION_MAJOR >= 21
    return mlir::createSCFToControlFlowPass();
#else
    return mlir::createConvertSCFToCFPass();
#endif
}

// llvm::Module::setTargetTriple took a StringRef (≤20) and switched to
// llvm::Triple (≥21).
inline void set_default_target_triple(llvm::Module& m) {
    std::string triple = llvm::sys::getDefaultTargetTriple();
#if LLVM_VERSION_MAJOR >= 21
    m.setTargetTriple(llvm::Triple(triple));
#else
    m.setTargetTriple(triple);
#endif
}

// arith::ConstantFloatOp::build swapped its (value, type) parameter order
// between 20 and 21. Route through the version-stable arith::ConstantOp +
// FloatAttr, which is identical in effect and needs no version split.
inline mlir::Value const_float(mlir::OpBuilder& b, mlir::Location loc,
                               mlir::FloatType ty, const llvm::APFloat& v) {
    return b.create<mlir::arith::ConstantOp>(loc, mlir::FloatAttr::get(ty, v));
}

// An integer constant of type `ty`. ConstantIntOp's (value, Type) builder became
// (Type, value) in 22; arith::ConstantOp over an IntegerAttr is the same op on
// either side.
inline mlir::Value const_int(mlir::OpBuilder& b, mlir::Location loc, mlir::Type ty, int64_t v) {
    return b.create<mlir::arith::ConstantOp>(loc, mlir::IntegerAttr::get(ty, v));
}

// Mark a GEP `inbounds`: a UnitAttr through 20 (`setInbounds`), a bit of
// GEPNoWrapFlags in 22.
inline void set_gep_inbounds(mlir::LLVM::GEPOp gep) {
#if LLVM_VERSION_MAJOR >= 22
    gep.setNoWrapFlags(gep.getNoWrapFlags() | mlir::LLVM::GEPNoWrapFlags::inbounds);
#else
    gep.setInbounds(true);
#endif
}

// The DWARF compile unit. 22 added `splitDebugFilename` (none here).
inline mlir::LLVM::DICompileUnitAttr di_compile_unit(
        mlir::MLIRContext* ctx, mlir::DistinctAttr id, unsigned lang, mlir::LLVM::DIFileAttr file,
        mlir::StringAttr producer, bool optimized, mlir::LLVM::DIEmissionKind kind) {
#if LLVM_VERSION_MAJOR >= 22
    return mlir::LLVM::DICompileUnitAttr::get(ctx, id, lang, file, producer, optimized, kind,
                                              mlir::LLVM::DINameTableKind::Default, mlir::StringAttr{});
#else
    return mlir::LLVM::DICompileUnitAttr::get(ctx, id, lang, file, producer, optimized, kind,
                                              mlir::LLVM::DINameTableKind::Default);
#endif
}

// A composite debug type with no Fortran-style dataLocation / rank / allocated /
// associated expressions. 22 moved `elements` after those four.
inline mlir::LLVM::DICompositeTypeAttr di_composite(
        mlir::MLIRContext* ctx, unsigned tag, mlir::StringAttr name, mlir::LLVM::DIFileAttr file,
        uint32_t line, mlir::LLVM::DIScopeAttr scope, mlir::LLVM::DITypeAttr base,
        mlir::LLVM::DIFlags flags, uint64_t size_bits, uint64_t align_bits,
        llvm::ArrayRef<mlir::LLVM::DINodeAttr> elements) {
    const mlir::LLVM::DIExpressionAttr none{};
#if LLVM_VERSION_MAJOR >= 22
    return mlir::LLVM::DICompositeTypeAttr::get(ctx, tag, name, file, line, scope, base, flags,
                                                size_bits, align_bits, none, none, none, none, elements);
#else
    return mlir::LLVM::DICompositeTypeAttr::get(ctx, tag, name, file, line, scope, base, flags,
                                                size_bits, align_bits, elements, none, none, none, none);
#endif
}

// Inline asm. 22 added a tail-call kind after `is_align_stack`.
inline mlir::LLVM::InlineAsmOp inline_asm(
        mlir::OpBuilder& b, mlir::Location loc, mlir::Type res, mlir::ValueRange ins,
        llvm::StringRef tpl, llvm::StringRef cons, bool side_effects, bool align_stack,
        mlir::LLVM::AsmDialectAttr dialect) {
#if LLVM_VERSION_MAJOR >= 22
    return b.create<mlir::LLVM::InlineAsmOp>(loc, res, ins, tpl, cons, side_effects, align_stack,
                                             mlir::LLVM::tailcallkind::TailCallKind::None, dialect,
                                             mlir::ArrayAttr{});
#else
    return b.create<mlir::LLVM::InlineAsmOp>(loc, res, ins, tpl, cons, side_effects, align_stack,
                                             dialect, mlir::ArrayAttr{});
#endif
}

// `nocapture` on parameter `i`: an enum attribute through 20, `captures(none)`
// (a CaptureInfo) in 22. Reading it is Argument::hasNoCaptureAttr on both.
inline void add_param_nocapture(llvm::Function& f, unsigned i) {
#if LLVM_VERSION_MAJOR >= 22
    f.addParamAttr(i, llvm::Attribute::getWithCaptureInfo(f.getContext(), llvm::CaptureInfo::none()));
#else
    f.addParamAttr(i, llvm::Attribute::NoCapture);
#endif
}

// TargetMachine for a triple string: the parameter is a StringRef through 20 and
// an llvm::Triple in 22.
inline llvm::TargetMachine* create_target_machine(
        const llvm::Target& t, const std::string& triple, llvm::StringRef cpu, llvm::StringRef features,
        const llvm::TargetOptions& opts, std::optional<llvm::Reloc::Model> rm) {
#if LLVM_VERSION_MAJOR >= 22
    return t.createTargetMachine(llvm::Triple(triple), cpu, features, opts, rm);
#else
    return t.createTargetMachine(triple, cpu, features, opts, rm);
#endif
}

} // namespace logos::compat
