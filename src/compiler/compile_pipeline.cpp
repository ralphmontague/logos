// Shared MLIR/LLVM lowering tail. See compile_pipeline.hpp for the contract.
//
// Body extracted verbatim from the duplicated chunks at the end of
// main.cpp's user pipeline and emit_module.cpp's compile_to_object.
#include "compile_pipeline.hpp"
#include "target.hpp"
#include "jobserver.hpp"
#include "mlir_gen.hpp"
#include "layout_law.hpp"
#include <llvm/IR/Attributes.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <mlir/Conversion/SCFToControlFlow/SCFToControlFlow.h>

#include <mlir/Interfaces/FunctionInterfaces.h>
#include <mlir/IR/MLIRContext.h>
#include <mlir/IR/BuiltinOps.h>
#include <mlir/Dialect/Func/IR/FuncOps.h>
#include <mlir/Dialect/Arith/IR/Arith.h>
#include <mlir/Dialect/SCF/IR/SCF.h>
#include <mlir/Dialect/ControlFlow/IR/ControlFlowOps.h>
#include <mlir/Dialect/LLVMIR/LLVMDialect.h>
#include <mlir/Dialect/DLTI/DLTI.h>
#include <mlir/Pass/Pass.h>
#include <mlir/Pass/PassManager.h>
#include <mlir/Transforms/RegionUtils.h>
#include <mlir/Conversion/FuncToLLVM/ConvertFuncToLLVMPass.h>
#include <mlir/Conversion/ArithToLLVM/ArithToLLVM.h>
#include <mlir/Conversion/SCFToControlFlow/SCFToControlFlow.h>
#include <mlir/Conversion/ControlFlowToLLVM/ControlFlowToLLVM.h>
#include <mlir/Conversion/ReconcileUnrealizedCasts/ReconcileUnrealizedCasts.h>
#include <mlir/Target/LLVMIR/Dialect/LLVMIR/LLVMToLLVMIRTranslation.h>
#include <mlir/Target/LLVMIR/Dialect/Builtin/BuiltinToLLVMIRTranslation.h>
#include <mlir/Target/LLVMIR/Export.h>

#include <pthread.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <llvm/IR/Module.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/PassManager.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>
#include <mutex>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>

#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/Analysis/ModuleSummaryAnalysis.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/ModuleSummaryIndex.h>
#include <llvm/LTO/Config.h>
#include <llvm/LTO/LTO.h>
#include <llvm/Support/SHA1.h>
#include <llvm/Transforms/IPO/FunctionImport.h>
#include <llvm/Transforms/Utils/FunctionImportUtils.h>

#include <atomic>
#include <cstdio>
#include <map>
#include <thread>
#include <vector>

namespace logos::compiler {

bool mlir_multithreading() {
    static const bool on = std::getenv("LOGOS_MLIR_THREADS") != nullptr;
    return on;
}


std::string resolve_target_cpu(const std::string& target_cpu)
{
    return resolve_target_cpu_for(target_cpu, target_triple());
}

std::string resolve_target_cpu_for(const std::string& target_cpu, const std::string& triple)
{
    std::string cpu = target_cpu.empty() ? "native" : target_cpu;
    // "native" is the host's CPU, so only for the host: another target's code is
    // for its baseline unless -C target-cpu names one of its CPUs.
    if (cpu == "native")
        cpu = triple == host_triple() ? std::string(llvm::sys::getHostCPUName()) : std::string("generic");
    return cpu;
}

bool target_cpu_has_bmi2(const std::string& target_cpu)
{
    std::string cpu = resolve_target_cpu(target_cpu);
    if (cpu == "generic")
        return false;
    // Query the backend's own feature table for the named CPU so the answer
    // matches exactly what the TargetMachine created from `cpu` will accept.
    init_llvm_targets();
    std::string triple = target_triple();
    std::string err;
    auto* target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target)
        return false;
    std::unique_ptr<llvm::MCSubtargetInfo> sti(
        target->createMCSubtargetInfo(triple, cpu, ""));
    if (!sti)
        return false;
    return sti->checkFeatures("+bmi2");
}

std::string target_data_layout_string(const std::string& target_cpu)
{
    init_llvm_targets();
    std::string triple = target_triple();
    std::string err;
    auto* target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target) return {};
    llvm::TargetOptions tmopts;
    std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
        llvm::Triple(triple), resolve_target_cpu(target_cpu), "", tmopts, llvm::Reloc::PIC_));
    if (!tm) return {};
    return tm->createDataLayout().getStringRepresentation();
}

static void materialise_vtables(mlir::ModuleOp mod) {
    // ── Materialise static vtable globals (Rust-style .rodata vtables) ──
    // mlir-gen emitted, per (trait,type), a zero-init `constant [N x ptr]`
    // placeholder vtable global + recorded its ordered method symbols in the
    // `logos.vtable_specs` module attr. NOW (post func→llvm) the methods are
    // `llvm.func`, so `llvm.mlir.addressof` of them is valid — rebuild each
    // placeholder's initializer as a static array of method addresses. The
    // result is a read-only relocated constant; no heap, no runtime init
    // (vs. the former malloc-per-coercion vtable leak).
    {
        if (auto specs = mod->getAttrOfType<mlir::ArrayAttr>("logos.vtable_specs")) {
            mlir::OpBuilder b(mod.getContext());
            auto ptr_t = mlir::LLVM::LLVMPointerType::get(mod.getContext());
            for (auto specAttr : specs) {
                auto one = mlir::cast<mlir::ArrayAttr>(specAttr);
                if (one.empty()) continue;
                auto sym = mlir::cast<mlir::StringAttr>(one[0]).getValue();
                auto glob = mod.lookupSymbol<mlir::LLVM::GlobalOp>(sym);
                if (!glob) continue;  // coercion site DCE'd → global unused
                size_t n = one.size() - 1;
                auto arr_type = mlir::LLVM::LLVMArrayType::get(ptr_t, n ? n : 1);
                auto& ir = glob.getInitializerRegion();
                ir.getBlocks().clear();
                auto* blk = b.createBlock(&ir);
                b.setInsertionPointToStart(blk);
                auto loc = glob.getLoc();
                mlir::Value arr = b.create<mlir::LLVM::ZeroOp>(loc, arr_type);
                for (size_t i = 0; i < n; ++i) {
                    auto m = mlir::cast<mlir::StringAttr>(one[i + 1]).getValue();
                    if (m.empty()) continue;  // object-unsafe sentinel → null slot
                    // Rust-faithful vtable header carries usize size/align as
                    // ptr-sized slots — encoded by build_inline_vtable as
                    // `__logos_lit__<N>` strings; here we emit IntToPtr of the
                    // constant instead of AddressOf, keeping the table homogeneous.
                    static constexpr llvm::StringRef LIT_PFX = "__logos_lit__";
                    if (m.starts_with(LIT_PFX)) {
                        int64_t lit = 0;
                        m.substr(LIT_PFX.size()).getAsInteger(10, lit);
                        auto c = b.create<mlir::LLVM::ConstantOp>(
                            loc, b.getI64IntegerAttr(lit));
                        mlir::Value pv = b.create<mlir::LLVM::IntToPtrOp>(loc, ptr_t, c.getResult());
                        arr = b.create<mlir::LLVM::InsertValueOp>(
                            loc, arr, pv, llvm::ArrayRef<int64_t>{(int64_t)i});
                        continue;
                    }
                    // Stored super-vtable pointer (Rust trait-upcasting): the
                    // slot is the address of ANOTHER vtable GLOBAL (not a func),
                    // emitted by ensure_vtable_global for each supertrait so an
                    // `&dyn Sub → &dyn Super` upcast can recover Super's vtable.
                    static constexpr llvm::StringRef VTREF_PFX = "__logos_vtref__";
                    if (m.starts_with(VTREF_PFX)) {
                        auto gsym = m.substr(VTREF_PFX.size());
                        if (!mod.lookupSymbol<mlir::LLVM::GlobalOp>(gsym)) continue;
                        mlir::Value ga = b.create<mlir::LLVM::AddressOfOp>(loc, ptr_t, gsym);
                        // The super vtable's address point, after its type-document slot (ADR 0060 R7).
                        ga = b.create<mlir::LLVM::GEPOp>(loc, ptr_t, ptr_t, ga, llvm::ArrayRef<mlir::LLVM::GEPArg>{int32_t(1)});
                        arr = b.create<mlir::LLVM::InsertValueOp>(
                            loc, arr, ga, llvm::ArrayRef<int64_t>{(int64_t)i});
                        continue;
                    }
                    // ADR 0060 R7: the type document's address, `__logos_tydoc__<offset>:<global>`.
                    static constexpr llvm::StringRef TYDOC_PFX = "__logos_tydoc__";
                    if (m.starts_with(TYDOC_PFX)) {
                        auto [off_s, gsym] = m.substr(TYDOC_PFX.size()).split(':');
                        int64_t off = 0;
                        off_s.getAsInteger(10, off);
                        if (!mod.lookupSymbol<mlir::LLVM::GlobalOp>(gsym)) continue;
                        mlir::Value ga = b.create<mlir::LLVM::AddressOfOp>(loc, ptr_t, gsym);
                        ga = b.create<mlir::LLVM::GEPOp>(loc, ptr_t, b.getI8Type(), ga, llvm::ArrayRef<mlir::LLVM::GEPArg>{int32_t(off)});
                        arr = b.create<mlir::LLVM::InsertValueOp>(
                            loc, arr, ga, llvm::ArrayRef<int64_t>{(int64_t)i});
                        continue;
                    }
                    if (!mod.lookupSymbol<mlir::LLVM::LLVMFuncOp>(m)) continue;
                    mlir::Value fa = b.create<mlir::LLVM::AddressOfOp>(loc, ptr_t, m);
                    arr = b.create<mlir::LLVM::InsertValueOp>(
                        loc, arr, fa, llvm::ArrayRef<int64_t>{(int64_t)i});
                }
                b.create<mlir::LLVM::ReturnOp>(loc, arr);
            }
            mod->removeAttr("logos.vtable_specs");
        }
    }

}

bool lower_mlir_to_llvm_dialect(mlir::ModuleOp module) {
    // A match whose early arm is irrefutable leaves the later arms' blocks with
    // no predecessors — a surgical dead-block sweep, no folding of live code
    // (unlike a full canonicalize).
    // Every function: a closure body is an `llvm.func` already.
    mlir::IRRewriter rewriter(module.getContext());
    module.walk([&](mlir::FunctionOpInterface fn) {
        if (!fn.getFunctionBody().empty())
            (void)mlir::eraseUnreachableBlocks(rewriter, fn.getFunctionBody());
    });
    // The private declarations nothing references (every binary-linked stdlib
    // fn is declared, ~6700) go before they are converted and translated. A
    // vtable slot is named only in `logos.vtable_specs` (materialised after
    // lowering), so those names are kept; definitions are never touched.
    {
        std::unordered_set<std::string> used;
        // Every symbol reference in every op's attributes (SymbolTable::
        // getSymbolUses gives up on an op it cannot classify).
        for_each_symbol_use(module, [&](llvm::StringRef n) { used.insert(n.str()); });
        if (auto specs = module->getAttrOfType<mlir::ArrayAttr>("logos.vtable_specs"))
            for (auto one : specs)
                if (auto arr = mlir::dyn_cast<mlir::ArrayAttr>(one))
                    for (auto e : arr)
                        if (auto s = mlir::dyn_cast<mlir::StringAttr>(e)) used.insert(s.str());
        std::vector<mlir::func::FuncOp> dead;
        for (auto f : module.getOps<mlir::func::FuncOp>())
            if (f.isExternal() && f.isPrivate() && !used.count(f.getName().str())) dead.push_back(f);
        for (auto f : dead) f.erase();
    }
    mlir::PassManager pm(module.getContext());
    pm.addPass(mlir::createSCFToControlFlowPass());
    pm.addPass(mlir::createConvertControlFlowToLLVMPass());
    pm.addPass(mlir::createArithToLLVMConversionPass());
    pm.addPass(mlir::createConvertFuncToLLVMPass());
    pm.addPass(mlir::createReconcileUnrealizedCastsPass());
    if (mlir::failed(pm.run(module))) return false;
    materialise_vtables(module);
    return true;
}

namespace {

// L-IR → MLIR → LLVM IR in `llvm_ctx`. Null with *rc set when the caller is done:
// rc 0 after an --emit-mlir print, non-zero on a failure (already reported).
std::unique_ptr<llvm::Module> lower_to_llvm_ir(lir::LProgram& prog, const LowerEmitOpts& opts,
                                               llvm::LLVMContext& llvm_ctx, int* rc) {
    *rc = 1;
    mlir::MLIRContext mlir_ctx(mlir_multithreading() ? mlir::MLIRContext::Threading::ENABLED
                                                     : mlir::MLIRContext::Threading::DISABLED);
    mlir_ctx.getOrLoadDialect<mlir::func::FuncDialect>();
    mlir_ctx.getOrLoadDialect<mlir::arith::ArithDialect>();
    mlir_ctx.getOrLoadDialect<mlir::scf::SCFDialect>();
    mlir_ctx.getOrLoadDialect<mlir::cf::ControlFlowDialect>();
    mlir_ctx.getOrLoadDialect<mlir::LLVM::LLVMDialect>();
    mlir_ctx.getOrLoadDialect<mlir::DLTIDialect>();

    auto mlir_module = mlir_gen(mlir_ctx, prog, opts.debug_info, opts.source_path,
                                opts.overflow_checks,
                                target_cpu_has_bmi2(opts.target_cpu),
                                opts.target_cpu,
                                opts.shard_index, opts.shard_count, /*metaprog_round=*/false,
                                /*body_roots=*/nullptr, opts.rtti);
    if (std::getenv("LOGOS_DUMP_MLIR")) mlir_module->dump();
    if (!mlir_module) {
        std::fprintf(stderr, "logosc: MLIR generation failed\n");
        return nullptr;
    }

    // --dump-metaprog phase 2: post-mono MLIR snapshot.
    if (!opts.dump_metaprog_dir.empty()) {
        std::string mlir_text;
        {
            llvm::raw_string_ostream os(mlir_text);
            mlir_module->print(os);
        }
        std::string path = opts.dump_metaprog_dir + "/_global_post_mono.mlir";
        if (FILE* f = std::fopen(path.c_str(), "w")) {
            std::fwrite(mlir_text.data(), 1, mlir_text.size(), f);
            std::fclose(f);
        }
    }

    if (opts.emit_mlir) { mlir_module->dump(); *rc = 0; return nullptr; }

    // ── MLIR → LLVM dialect ────────────────────────────────────
    if (std::getenv("LOGOS_DUMP_MLIR")) mlir_module->dump();
    if (!lower_mlir_to_llvm_dialect(*mlir_module)) {
        std::fprintf(stderr, "logosc: MLIR lowering failed\n");
        return nullptr;
    }

    // ── MLIR LLVM dialect → LLVM IR ────────────────────────────
    mlir::registerBuiltinDialectTranslation(mlir_ctx);
    mlir::registerLLVMDialectTranslation(mlir_ctx);
    auto llvm_module = mlir::translateModuleToLLVMIR(*mlir_module, llvm_ctx);
    if (!llvm_module) {
        std::fprintf(stderr, "logosc: LLVM IR translation failed\n");
        return nullptr;
    }
    // A `#![no_main]` object's initializer (mlir_gen pass 3b) as an ELF constructor.
    if (auto ctor = (*mlir_module)->getAttrOfType<mlir::StringAttr>("logos.program_ctor"))
        if (auto* fn = llvm_module->getFunction(ctor.getValue()))
            llvm::appendToGlobalCtors(*llvm_module, fn, 65535);

    // --dump-metaprog phase 3: post-mlirgen LLVM IR snapshot.
    if (!opts.dump_metaprog_dir.empty()) {
        std::string ll_text;
        {
            llvm::raw_string_ostream os(ll_text);
            llvm_module->print(os, nullptr);
        }
        std::string path = opts.dump_metaprog_dir + "/_global_post_mlirgen.ll";
        if (FILE* f = std::fopen(path.c_str(), "w")) {
            std::fwrite(ll_text.data(), 1, ll_text.size(), f);
            std::fclose(f);
        }
    }

    // Drop glue is LinkOnceODR from mlir_gen on (emit_drop_in_place_glue): every
    // object (unit, archive, program) whose vtable names it emits it.

    llvm_module->setTargetTriple(llvm::Triple(target_triple()));
    *rc = 0;
    return llvm_module;
}

std::unique_ptr<llvm::TargetMachine> make_target_machine(llvm::Module& m, const LowerEmitOpts& opts) {
    init_llvm_targets();

    std::string err;
    auto* target = llvm::TargetRegistry::lookupTarget(m.getTargetTriple(), err);
    if (!target) {
        std::fprintf(stderr, "logosc: target lookup failed: %s\n", err.c_str());
        return nullptr;
    }
    auto llvm_opt = [&]() -> llvm::CodeGenOptLevel {
        switch (opts.opt_level) {
            case 1: return llvm::CodeGenOptLevel::Less;
            case 2: return llvm::CodeGenOptLevel::Default;
            case 3: return llvm::CodeGenOptLevel::Aggressive;
            default: return llvm::CodeGenOptLevel::None;
        }
    }();
    llvm::TargetOptions tmopts;
    tmopts.FunctionSections = opts.function_sections;
    tmopts.DataSections     = opts.function_sections;
    // Target CPU: "native" (default — the host CPU: popcnt, BMI2, AVX/AVX2/AVX-512
    // as the host has them; a C++ build with -march=native is the floor we are
    // priced against) unless the caller asked for another via `-C target-cpu=`;
    // "generic" is the portable x86-64 baseline (SSE2). The CPU name alone enables that CPU's
    // default feature set in the backend.
    std::string cpu = resolve_target_cpu_for(opts.target_cpu, m.getTargetTriple().str());
    auto tm = std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
        m.getTargetTriple(), cpu, "", tmopts, llvm::Reloc::PIC_, std::nullopt, llvm_opt));
    m.setDataLayout(tm->createDataLayout());
    return tm;
}

// A phi or select of a small first-class aggregate made only of scalars (nested arrays and structs
// included: a payload enum's `{ i32, [1 x i64] }`), split into one phi / select per scalar leaf and the
// aggregate rebuilt after it. Logos returns an enum or a
// struct by value (`Option<&T>` is `{ptr}`); SimplifyCFG merges a function's returns into
// `phi %Option [insertvalue(poison, p, 0), zeroinitializer]`, which InstCombine leaves
// alone (it sinks an insertvalue through a phi only when every incoming is one). Inlined,
// that phi hides `p == null` from the caller's `match` until SimplifyCFG has already
// speculated the arm into selects: a slice `for` loop's index became `i + zext(i < n)`,
// no induction variable, no trip count. clang and rustc pass such a type as its scalar,
// so the phi is a `ptr` from the start; this does the same inside the function, without
// touching any signature. Runs at the peephole point (after each InstCombine).
struct SplitScalarAggregatePhis : llvm::PassInfoMixin<SplitScalarAggregatePhis> {
    // The scalar leaves of a small aggregate, as extractvalue index paths: a payload enum is
    // `{ i32, [1 x i64] }` (`Option<i64>`, `Result<u32, E>`), its leaves {0} and {1, 0}. Null for a
    // type with a non-scalar leaf or more than four leaves.
    using Path = llvm::SmallVector<unsigned, 3>;
    static bool leaves(llvm::Type* t, Path& at, llvm::SmallVectorImpl<Path>& out, int depth = 0) {
        if (t->isIntegerTy() || t->isPointerTy() || t->isFloatingPointTy()) {
            if (depth == 0) return false;   // a scalar is no aggregate
            out.push_back(at);
            return out.size() <= 4;
        }
        if (depth > 3) return false;
        if (auto* st = llvm::dyn_cast<llvm::StructType>(t)) {
            if (st->getNumElements() == 0) return false;
            for (unsigned k = 0; k < st->getNumElements(); ++k) {
                at.push_back(k);
                if (!leaves(st->getElementType(k), at, out, depth + 1)) return false;
                at.pop_back();
            }
            return true;
        }
        if (auto* at_ = llvm::dyn_cast<llvm::ArrayType>(t)) {
            if (depth == 0 || at_->getNumElements() == 0 || at_->getNumElements() > 4) return false;
            for (unsigned k = 0; k < at_->getNumElements(); ++k) {
                at.push_back(k);
                if (!leaves(at_->getElementType(), at, out, depth + 1)) return false;
                at.pop_back();
            }
            return true;
        }
        return false;
    }
    static bool splittable(llvm::Type* t, llvm::SmallVectorImpl<Path>& out) {
        Path at;
        out.clear();
        return llvm::isa<llvm::StructType>(t) && leaves(t, at, out) && !out.empty();
    }
    llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager&) {
        llvm::SmallVector<llvm::Instruction*, 8> work;
        llvm::SmallVector<Path, 4> ps;
        for (auto& bb : f)
            for (auto& i : bb)
                if ((llvm::isa<llvm::PHINode>(i) || llvm::isa<llvm::SelectInst>(i)) && splittable(i.getType(), ps))
                    work.push_back(&i);
        if (work.empty()) return llvm::PreservedAnalyses::all();
        for (auto* inst : work) {
            splittable(inst->getType(), ps);
            llvm::Type* ty = inst->getType();
            llvm::Value* agg = llvm::PoisonValue::get(ty);
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
                llvm::IRBuilder<> rb(phi->getParent(), phi->getParent()->getFirstInsertionPt());
                for (unsigned k = 0; k < ps.size(); ++k) {
                    llvm::Type* lt = llvm::ExtractValueInst::getIndexedType(ty, ps[k]);
                    auto* np = llvm::PHINode::Create(lt, phi->getNumIncomingValues(),
                                                     phi->getName() + ".f" + llvm::Twine(k), phi->getIterator());
                    for (unsigned j = 0; j < phi->getNumIncomingValues(); ++j) {
                        auto* in = phi->getIncomingValue(j);
                        auto* from = phi->getIncomingBlock(j);
                        llvm::IRBuilder<> eb(from->getTerminator());
                        np->addIncoming(eb.CreateExtractValue(in, ps[k]), from);
                    }
                    agg = rb.CreateInsertValue(agg, np, ps[k]);
                }
            } else {
                auto* sel = llvm::cast<llvm::SelectInst>(inst);
                llvm::IRBuilder<> b(sel);
                for (unsigned k = 0; k < ps.size(); ++k) {
                    auto* tv = b.CreateExtractValue(sel->getTrueValue(), ps[k]);
                    auto* fv = b.CreateExtractValue(sel->getFalseValue(), ps[k]);
                    agg = b.CreateInsertValue(agg, b.CreateSelect(sel->getCondition(), tv, fv), ps[k]);
                }
            }
            inst->replaceAllUsesWith(agg);
            inst->eraseFromParent();
        }
        llvm::PreservedAnalyses pa;
        pa.preserveSet<llvm::CFGAnalyses>();
        return pa;
    }
};

// ── Inferred function attributes across archives ─────────────────────────────
// A consumer sees an archive's function as a bare declaration, so LLVM knows nothing
// of it: a `&mut String` passed to `String::grow_slow` escapes, and every later load of
// the string's length must be redone after any byte store (strbuild: 857M instructions;
// 700M once the declaration says `nocapture`). rustc gets those facts by instantiating
// the generic callee in the caller's crate and inferring them there. Here the archive's
// own compile publishes what FunctionAttrs inferred for each of its Logos functions (a
// `.logos.fnattr` section, SHF_EXCLUDE: the linker drops it), and a consumer puts the
// same attributes on its declarations before optimising. Only External definitions with
// a mangled (`$`) name: one definition, the one analysed, is what the call reaches.
namespace {
// The section both halves agree on (the producer writes it, the consumer reads it).
constexpr llvm::StringLiteral kFnAttrSection(".logos.fnattr");
enum : unsigned { FnNoUnwind = 1, FnWillReturn = 2, FnNoFree = 4, FnNoSync = 8 };
enum : unsigned { PNoCapture = 1, PReadOnly = 2, PReadNone = 4, PWriteOnly = 8, PNoFree = 16 };
enum : unsigned { RNoAlias = 1, RNonNull = 2 };
struct FnAttrRec { unsigned fn = 0; uint32_t mem = 0; unsigned ret = 0; std::vector<unsigned> params; };
std::mutex                                 attr_archives_mu;
std::vector<std::string>                   attr_archives;
std::once_flag                             attr_once;
std::unordered_map<std::string, FnAttrRec> attr_recs;

bool published_name(llvm::StringRef n) { return n.contains('$'); }

void parse_attr_section(llvm::StringRef text) {
    while (!text.empty()) {
        auto [line, rest] = text.split('\n');
        text = rest;
        llvm::SmallVector<llvm::StringRef, 5> f;
        line.split(f, '\t');
        if (f.size() != 5) continue;
        FnAttrRec r;
        if (f[1].getAsInteger(10, r.fn) || f[2].getAsInteger(10, r.mem) || f[3].getAsInteger(10, r.ret)) continue;
        bool bad = false;
        if (!f[4].empty()) {
            llvm::SmallVector<llvm::StringRef, 8> ps;
            f[4].split(ps, ',');
            for (auto p : ps) { unsigned b; if (p.getAsInteger(10, b)) { bad = true; break; } r.params.push_back(b); }
        }
        if (!bad) attr_recs.emplace(f[0].str(), std::move(r));
    }
}

void load_attr_archives() {
    std::vector<std::string> paths;
    { std::lock_guard<std::mutex> g(attr_archives_mu); paths = attr_archives; }
    for (const auto& path : paths) {
        auto buf = llvm::MemoryBuffer::getFile(path, /*IsText=*/false, /*RequiresNullTerminator=*/false);
        if (!buf) continue;
        auto ar = llvm::object::Archive::create((*buf)->getMemBufferRef());
        if (!ar) { llvm::consumeError(ar.takeError()); continue; }
        llvm::Error err = llvm::Error::success();
        for (auto& child : (*ar)->children(err)) {
            auto bin = child.getAsBinary();
            if (!bin) { llvm::consumeError(bin.takeError()); continue; }
            auto* obj = llvm::dyn_cast<llvm::object::ObjectFile>(bin->get());
            if (!obj) continue;
            for (const auto& sec : obj->sections()) {
                auto name = sec.getName();
                if (!name) { llvm::consumeError(name.takeError()); continue; }
                if (*name != kFnAttrSection) continue;
                auto c = sec.getContents();
                if (!c) { llvm::consumeError(c.takeError()); continue; }
                parse_attr_section(*c);
            }
        }
        if (err) llvm::consumeError(std::move(err));
    }
}

// The consumer half: the archives' inferred attributes onto this module's declarations.
void apply_archive_fn_attrs(llvm::Module& m) {
    std::call_once(attr_once, load_attr_archives);
    if (attr_recs.empty()) return;
    for (auto& f : m) {
        if (!f.isDeclaration() || f.isIntrinsic() || !published_name(f.getName())) continue;
        auto it = attr_recs.find(f.getName().str());
        if (it == attr_recs.end()) continue;
        const auto& r = it->second;
        if (r.params.size() != f.arg_size()) continue;
        if (r.fn & FnNoUnwind)   f.addFnAttr(llvm::Attribute::NoUnwind);
        if (r.fn & FnWillReturn) f.addFnAttr(llvm::Attribute::WillReturn);
        if (r.fn & FnNoFree)     f.addFnAttr(llvm::Attribute::NoFree);
        if (r.fn & FnNoSync)     f.addFnAttr(llvm::Attribute::NoSync);
        f.setMemoryEffects(f.getMemoryEffects() & llvm::MemoryEffects::createFromIntValue(r.mem));
        auto* rt = f.getReturnType();
        if (rt->isPointerTy()) {
            if (r.ret & RNoAlias) f.addRetAttr(llvm::Attribute::NoAlias);
            if (r.ret & RNonNull) f.addRetAttr(llvm::Attribute::NonNull);
        }
        for (unsigned i = 0; i < f.arg_size(); ++i) {
            if (!f.getArg(i)->getType()->isPointerTy()) continue;
            unsigned b = r.params[i];
            if (b & PNoCapture) f.addParamAttr(i, llvm::Attribute::getWithCaptureInfo(f.getContext(), llvm::CaptureInfo::none()));
            if (b & PNoFree)    f.addParamAttr(i, llvm::Attribute::NoFree);
            if ((b & PReadNone) && !f.hasParamAttribute(i, llvm::Attribute::ReadOnly) &&
                !f.hasParamAttribute(i, llvm::Attribute::WriteOnly))
                f.addParamAttr(i, llvm::Attribute::ReadNone);
            else if ((b & PReadOnly) && !f.hasParamAttribute(i, llvm::Attribute::WriteOnly) &&
                     !f.hasParamAttribute(i, llvm::Attribute::ReadNone))
                f.addParamAttr(i, llvm::Attribute::ReadOnly);
            else if ((b & PWriteOnly) && !f.hasParamAttribute(i, llvm::Attribute::ReadOnly) &&
                     !f.hasParamAttribute(i, llvm::Attribute::ReadNone))
                f.addParamAttr(i, llvm::Attribute::WriteOnly);
        }
    }
}

// The producer half: after optimising, what was inferred for each published definition.
void publish_fn_attrs(llvm::Module& m) {
    std::string out;
    for (auto& f : m) {
        if (f.isDeclaration() || f.getLinkage() != llvm::GlobalValue::ExternalLinkage ||
            !published_name(f.getName()) || f.getName().contains('\t') || f.getName().contains('\n'))
            continue;
        unsigned fb = (f.doesNotThrow() ? FnNoUnwind : 0) | (f.willReturn() ? FnWillReturn : 0) |
                      (f.doesNotFreeMemory() ? FnNoFree : 0) | (f.hasNoSync() ? FnNoSync : 0);
        unsigned rb = (f.returnDoesNotAlias() ? RNoAlias : 0) |
                      (f.hasRetAttribute(llvm::Attribute::NonNull) ? RNonNull : 0);
        out += f.getName().str();
        out += '\t' + std::to_string(fb) + '\t' + std::to_string(f.getMemoryEffects().toIntValue()) + '\t' +
               std::to_string(rb) + '\t';
        for (unsigned i = 0; i < f.arg_size(); ++i) {
            unsigned b = 0;
            if (f.getArg(i)->getType()->isPointerTy()) {
                if (f.getArg(i)->hasNoCaptureAttr())                    b |= PNoCapture;
                if (f.hasParamAttribute(i, llvm::Attribute::ReadOnly))  b |= PReadOnly;
                if (f.hasParamAttribute(i, llvm::Attribute::ReadNone))  b |= PReadNone;
                if (f.hasParamAttribute(i, llvm::Attribute::WriteOnly)) b |= PWriteOnly;
                if (f.hasParamAttribute(i, llvm::Attribute::NoFree))    b |= PNoFree;
            }
            if (i) out += ',';
            out += std::to_string(b);
        }
        out += '\n';
    }
    if (out.empty()) return;
    auto* init = llvm::ConstantDataArray::getString(m.getContext(), out, /*AddNull=*/false);
    auto* g = new llvm::GlobalVariable(m, init->getType(), /*isConstant=*/true,
                                       llvm::GlobalValue::PrivateLinkage, init, "__logos_fnattr");
    g->setSection(kFnAttrSection);
    g->setAlignment(llvm::Align(1));
    g->setMetadata(llvm::LLVMContext::MD_exclude, llvm::MDNode::get(m.getContext(), {}));
    llvm::appendToCompilerUsed(m, {g});
}
} // namespace

// A function returning an aggregate of over 1 KiB by value returns it through an explicit `sret`
// pointer instead. LLVM demotes such a return to a hidden sret argument anyway (the same register,
// so a caller in another module still calling the by-value form is compatible), but it lowers the
// `ret` of a loaded value as a load and a store per element: a future holding a 100 KB array
// (`AsyncBlock::new` returns it) crashed SelectionDAG, whenever FastISel gave the function up. With
// the pointer explicit, the return is a memcpy, and a call writes the aggregate into a temporary of
// its caller's, whose copy onward the pass below makes a memcpy.
static void demote_large_returns(llvm::Module& m) {
    const llvm::DataLayout& dl = m.getDataLayout();
    llvm::SmallVector<llvm::Function*, 8> todo;
    for (auto& f : m) {
        if (f.isDeclaration() || f.isVarArg() || f.hasFnAttribute(llvm::Attribute::Naked)) continue;
        llvm::Type* rt = f.getReturnType();
        if (!rt->isAggregateType() || dl.getTypeStoreSize(rt).getFixedValue() <= 1024) continue;
        bool ok = true;
        for (auto& u : f.uses())
            if (auto* cb = llvm::dyn_cast<llvm::CallBase>(u.getUser()))
                if (cb->isCallee(&u) && (!llvm::isa<llvm::CallInst>(cb) || cb->isMustTailCall())) { ok = false; break; }
        if (ok) todo.push_back(&f);
    }
    for (auto* f : todo) {
        llvm::Type* rt = f->getReturnType();
        const uint64_t size = dl.getTypeStoreSize(rt).getFixedValue();
        const llvm::Align al = dl.getABITypeAlign(rt);
        llvm::SmallVector<llvm::Type*, 8> ps{llvm::PointerType::get(m.getContext(), 0)};
        for (auto& a : f->args()) ps.push_back(a.getType());
        auto* nty = llvm::FunctionType::get(llvm::Type::getVoidTy(m.getContext()), ps, false);
        auto* nf = llvm::Function::Create(nty, f->getLinkage(), f->getAddressSpace(), "", &m);
        nf->copyAttributesFrom(f);
        // Attributes: the function's own, none on the return, each parameter's shifted by one.
        llvm::AttributeList old = f->getAttributes();
        llvm::SmallVector<llvm::AttributeSet, 8> pas{llvm::AttributeSet::get(m.getContext(),
            llvm::ArrayRef<llvm::Attribute>{llvm::Attribute::getWithStructRetType(m.getContext(), rt),
                                            llvm::Attribute::get(m.getContext(), llvm::Attribute::NoAlias)})};
        for (unsigned i = 0; i < f->arg_size(); ++i) pas.push_back(old.getParamAttrs(i));
        nf->setAttributes(llvm::AttributeList::get(m.getContext(), old.getFnAttrs(), llvm::AttributeSet(), pas));
        nf->setComdat(f->getComdat());
        nf->setSubprogram(f->getSubprogram());
        nf->splice(nf->begin(), f);
        llvm::Argument* out = nf->getArg(0);
        for (unsigned i = 0; i < f->arg_size(); ++i) {
            f->getArg(i)->replaceAllUsesWith(nf->getArg(i + 1));
            nf->getArg(i + 1)->takeName(f->getArg(i));
        }
        llvm::SmallVector<llvm::ReturnInst*, 4> rets;
        for (auto& bb : *nf)
            if (auto* r = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator())) rets.push_back(r);
        for (auto* r : rets) {
            llvm::IRBuilder<> b(r);
            llvm::Value* v = r->getReturnValue();
            auto* ld = llvm::dyn_cast<llvm::LoadInst>(v);
            if (ld && ld->isSimple() && ld->hasOneUse() && ld->getParent() == r->getParent()) {
                b.CreateMemCpy(out, al, ld->getPointerOperand(), ld->getAlign(), size);
                b.CreateRetVoid();
                r->eraseFromParent();
                ld->eraseFromParent();
            } else {
                b.CreateAlignedStore(v, out, al);
                b.CreateRetVoid();
                r->eraseFromParent();
            }
        }
        // The calls: into a temporary of the caller's, read back where the value is used (a store of
        // it, the common case, becomes a memcpy in the copy pass).
        llvm::SmallVector<llvm::CallInst*, 8> calls;
        for (auto& u : f->uses())   // the calls of it (not a call passing its address: that is a use of the value)
            if (auto* c = llvm::dyn_cast<llvm::CallInst>(u.getUser()); c && c->isCallee(&u)) calls.push_back(c);
        for (auto* c : calls) {
            llvm::Function* caller = c->getFunction();
            llvm::IRBuilder<> eb(&*caller->getEntryBlock().getFirstInsertionPt());
            auto* tmp = eb.CreateAlloca(rt);
            tmp->setAlignment(al);
            llvm::IRBuilder<> b(c);
            llvm::SmallVector<llvm::Value*, 8> args{tmp};
            for (auto& a : c->args()) args.push_back(a.get());
            auto* nc = b.CreateCall(nty, nf, args);
            nc->setCallingConv(c->getCallingConv());
            nc->setDebugLoc(c->getDebugLoc());
            llvm::AttributeList ca = c->getAttributes();
            llvm::SmallVector<llvm::AttributeSet, 8> cpas{nf->getAttributes().getParamAttrs(0)};
            for (unsigned i = 0; i < c->arg_size(); ++i) cpas.push_back(ca.getParamAttrs(i));
            nc->setAttributes(llvm::AttributeList::get(m.getContext(), ca.getFnAttrs(), llvm::AttributeSet(), cpas));
            if (!c->use_empty()) {
                auto* back = b.CreateAlignedLoad(rt, tmp, al);
                c->replaceAllUsesWith(back);
            }
            c->eraseFromParent();
        }
        nf->takeName(f);
        f->replaceAllUsesWith(nf);   // the address taken (a table of functions): ABI-compatible, as above
        f->eraseFromParent();
    }
    // Every other call returning such an aggregate (through a pointer, a vtable, or to a function of
    // another module) takes the same form at its site: the callee, demoted or not, receives the
    // hidden pointer in the same register either way.
    llvm::SmallVector<llvm::CallInst*, 8> sites;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& i : bb)
                if (auto* c = llvm::dyn_cast<llvm::CallInst>(&i)) {
                    llvm::Type* rt = c->getType();
                    if (!rt->isAggregateType() || dl.getTypeStoreSize(rt).getFixedValue() <= 1024) continue;
                    if (c->isInlineAsm() || c->isMustTailCall() || c->getFunctionType()->isVarArg()) continue;
                    if (auto* cf = c->getCalledFunction(); cf && cf->isIntrinsic()) continue;
                    sites.push_back(c);
                }
    for (auto* c : sites) {
        llvm::Type* rt = c->getType();
        const llvm::Align al = dl.getABITypeAlign(rt);
        llvm::Function* caller = c->getFunction();
        llvm::IRBuilder<> eb(&*caller->getEntryBlock().getFirstInsertionPt());
        auto* tmp = eb.CreateAlloca(rt);
        tmp->setAlignment(al);
        llvm::FunctionType* oty = c->getFunctionType();
        llvm::SmallVector<llvm::Type*, 8> ps{llvm::PointerType::get(m.getContext(), 0)};
        for (auto* t : oty->params()) ps.push_back(t);
        auto* nty = llvm::FunctionType::get(llvm::Type::getVoidTy(m.getContext()), ps, false);
        llvm::IRBuilder<> b(c);
        llvm::SmallVector<llvm::Value*, 8> args{tmp};
        for (auto& a : c->args()) args.push_back(a.get());
        auto* nc = b.CreateCall(nty, c->getCalledOperand(), args);
        nc->setCallingConv(c->getCallingConv());
        nc->setDebugLoc(c->getDebugLoc());
        llvm::AttributeList ca = c->getAttributes();
        llvm::SmallVector<llvm::AttributeSet, 8> cpas{llvm::AttributeSet::get(m.getContext(),
            llvm::ArrayRef<llvm::Attribute>{llvm::Attribute::getWithStructRetType(m.getContext(), rt),
                                            llvm::Attribute::get(m.getContext(), llvm::Attribute::NoAlias)})};
        for (unsigned i = 0; i < c->arg_size(); ++i) cpas.push_back(ca.getParamAttrs(i));
        nc->setAttributes(llvm::AttributeList::get(m.getContext(), ca.getFnAttrs(), llvm::AttributeSet(), cpas));
        if (!c->use_empty()) c->replaceAllUsesWith(b.CreateAlignedLoad(rt, tmp, al));
        c->eraseFromParent();
    }
}

// A large aggregate moved by a first-class `load` and a `store` of the loaded value (a generic
// `T` moved by value: `AsyncBlock::new(body)` moving an async body's env, or a future whose frame
// holds an array) is a `memcpy`. At -O0 nothing else rewrites it, and SelectionDAG splits the pair
// into a load and a store per element: a 20 KB array in an async body took minutes to compile
// (ADR 0069, adversarial round), 100 KB crashed the DAG. The pair must be in one block with nothing
// that may write memory between the two.
static void large_aggregate_copies_to_memcpy(llvm::Module& m) {
    const llvm::DataLayout& dl = m.getDataLayout();
    llvm::SmallVector<llvm::LoadInst*, 8> loads;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& i : bb)
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&i))
                    if (ld->isSimple() && ld->getType()->isAggregateType() &&
                        dl.getTypeStoreSize(ld->getType()).getFixedValue() > 256)
                        loads.push_back(ld);
    for (auto* ld : loads) {
        llvm::SmallVector<llvm::StoreInst*, 2> stores;
        bool ok = !ld->use_empty();
        for (auto* u : ld->users()) {
            auto* st = llvm::dyn_cast<llvm::StoreInst>(u);
            if (!st || !st->isSimple() || st->getValueOperand() != ld || st->getParent() != ld->getParent()) {
                ok = false;
                break;
            }
            stores.push_back(st);
        }
        if (!ok) continue;
        for (auto* st : stores) {
            // Nothing between the load and the store may write memory.
            bool clean = true, found = false;
            for (auto it = std::next(ld->getIterator()); it != ld->getParent()->end(); ++it) {
                if (&*it == st) { found = true; break; }
                if (it->mayWriteToMemory()) { clean = false; break; }
            }
            if (!found || !clean) { ok = false; break; }
        }
        if (!ok) continue;
        const uint64_t size = dl.getTypeStoreSize(ld->getType()).getFixedValue();
        for (auto* st : stores) {
            llvm::IRBuilder<> b(st);
            b.CreateMemCpy(st->getPointerOperand(), st->getAlign(), ld->getPointerOperand(), ld->getAlign(), size);
            st->eraseFromParent();
        }
        ld->eraseFromParent();
    }
}

enum class OptStage { PerModule, ThinPreLink, ThinBackend };

// The LLVM pipeline at opts.opt_level. ThinPreLink also returns the module's summary;
// ThinBackend reads the combined index `import`.
std::unique_ptr<llvm::ModuleSummaryIndex> optimise(llvm::Module& m, llvm::TargetMachine& tm,
                                                   const LowerEmitOpts& opts, OptStage stage,
                                                   const llvm::ModuleSummaryIndex* import = nullptr) {
    auto pb_opt = [&]() -> llvm::OptimizationLevel {
        switch (opts.opt_level) {
            case 1: return llvm::OptimizationLevel::O1;
            case 2: return llvm::OptimizationLevel::O2;
            case 3: return llvm::OptimizationLevel::O3;
            default: return llvm::OptimizationLevel::O0;
        }
    }();
    llvm::LoopAnalysisManager     lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager    cgam;
    llvm::ModuleAnalysisManager   mam;
    // The default PipelineTuningOptions leave SLP vectorization off; clang and
    // rustc run both vectorizers at O2+.
    llvm::PipelineTuningOptions pto;
    pto.LoopVectorization = opts.opt_level > 1;
    pto.SLPVectorization  = opts.opt_level > 1;
    llvm::PassBuilder pb(&tm, pto);
    pb.registerPeepholeEPCallback([](llvm::FunctionPassManager& fpm, llvm::OptimizationLevel) {
        fpm.addPass(SplitScalarAggregatePhis());
    });
    demote_large_returns(m);
    large_aggregate_copies_to_memcpy(m);
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);
    switch (stage) {
        case OptStage::PerModule:   pb.buildPerModuleDefaultPipeline(pb_opt).run(m, mam); return nullptr;
        case OptStage::ThinBackend: pb.buildThinLTODefaultPipeline(pb_opt, import).run(m, mam); return nullptr;
        case OptStage::ThinPreLink: break;
    }
    pb.buildThinLTOPreLinkDefaultPipeline(pb_opt).run(m, mam);
    return std::make_unique<llvm::ModuleSummaryIndex>(
        std::move(mam.getResult<llvm::ModuleSummaryIndexAnalysis>(m)));
}

int emit_object_file(llvm::Module& m, llvm::TargetMachine& tm, const std::string& output_path) {
    std::error_code ec;
    llvm::raw_fd_ostream out(output_path, ec, llvm::sys::fs::OF_None);
    if (ec) {
        std::fprintf(stderr, "logosc: cannot open output '%s': %s\n",
                     output_path.c_str(), ec.message().c_str());
        return 1;
    }
    llvm::legacy::PassManager pass;
    if (tm.addPassesToEmitFile(pass, out, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        std::fprintf(stderr, "logosc: target cannot emit object file\n");
        return 1;
    }
    pass.run(m);
    out.flush();
    return 0;
}

// IRMover maps a source module's named struct type onto any isomorphic type of the
// destination, so an imported body can call a function through a type that differs
// from the callee's only in the names of identical layouts. LLVM then treats the call
// as indirect and never inlines it. Such a call is retyped to its callee's type; a
// value whose type changes goes through a stack slot, which SROA removes.
bool same_layout(llvm::Type* a, llvm::Type* b) {
    if (a == b) return true;
    if (auto *sa = llvm::dyn_cast<llvm::StructType>(a), *sb = llvm::dyn_cast<llvm::StructType>(b); sa && sb) {
        if (sa->isOpaque() || sb->isOpaque() || sa->isPacked() != sb->isPacked() ||
            sa->getNumElements() != sb->getNumElements())
            return false;
        for (unsigned i = 0; i < sa->getNumElements(); ++i)
            if (!same_layout(sa->getElementType(i), sb->getElementType(i))) return false;
        return true;
    }
    if (auto *aa = llvm::dyn_cast<llvm::ArrayType>(a), *ab = llvm::dyn_cast<llvm::ArrayType>(b); aa && ab)
        return aa->getNumElements() == ab->getNumElements() &&
               same_layout(aa->getElementType(), ab->getElementType());
    return false;
}

void retype_calls_to_callee(llvm::Module& m) {
    std::vector<llvm::CallInst*> calls;
    for (auto& f : m)
        for (auto& bb : f)
            for (auto& inst : bb) {
                auto* c = llvm::dyn_cast<llvm::CallInst>(&inst);
                auto* callee = c ? llvm::dyn_cast<llvm::Function>(c->getCalledOperand()) : nullptr;
                if (!callee || c->getFunctionType() == callee->getFunctionType()) continue;
                auto *have = c->getFunctionType(), *want = callee->getFunctionType();
                bool ok = have->getNumParams() == want->getNumParams() && have->isVarArg() == want->isVarArg() &&
                          same_layout(have->getReturnType(), want->getReturnType());
                for (unsigned i = 0; ok && i < have->getNumParams(); ++i)
                    ok = same_layout(have->getParamType(i), want->getParamType(i));
                if (ok) calls.push_back(c);
            }
    for (auto* c : calls) {
        auto* callee = llvm::cast<llvm::Function>(c->getCalledOperand());
        auto* want = callee->getFunctionType();
        auto& entry = c->getFunction()->getEntryBlock();
        // The slot's alignment is stated, not asked of the DataLayout (only the layout
        // oracle may ask). A slot aligned above its type is valid for any type.
        auto convert = [&](llvm::IRBuilder<>& b, llvm::Value* v, llvm::Type* to) -> llvm::Value* {
            if (v->getType() == to) return v;
            const llvm::Align a(16);
            auto* slot = new llvm::AllocaInst(to, 0, nullptr, a, "", entry.getFirstInsertionPt());
            new llvm::StoreInst(v, slot, false, a, b.GetInsertPoint());
            return new llvm::LoadInst(to, slot, "", false, a, b.GetInsertPoint());
        };
        llvm::IRBuilder<> b(c);
        std::vector<llvm::Value*> args;
        for (unsigned i = 0; i < c->arg_size(); ++i) args.push_back(convert(b, c->getArgOperand(i), want->getParamType(i)));
        auto* nc = b.CreateCall(want, callee, args);
        nc->setAttributes(c->getAttributes());
        nc->setCallingConv(c->getCallingConv());
        nc->setTailCallKind(c->getTailCallKind());
        nc->setDebugLoc(c->getDebugLoc());
        if (!c->getType()->isVoidTy()) {
            b.SetInsertPoint(c->getNextNode());
            c->replaceAllUsesWith(convert(b, nc, c->getType()));
        }
        c->eraseFromParent();
    }
}

} // namespace

void note_attr_archive(const std::string& archive_path) {
    std::lock_guard<std::mutex> g(attr_archives_mu);
    attr_archives.push_back(archive_path);
}

// The non-local definitions of `m`, as lowered (ADR 0049 R3 P1). An
// available_externally body defines nothing. A linkonce function of an
// optimised archive is published (`.symx`), so it becomes weak_odr: the
// optimiser may no longer drop it when nothing in the module calls it.
static void collect_defined(llvm::Module& m, const LowerEmitOpts& o) {
    if (!o.defined_out) return;
    if (o.opt_level > 0)
        for (auto& f : m)
            if (!f.isDeclaration() && f.hasLinkOnceODRLinkage()) f.setLinkage(llvm::GlobalValue::WeakODRLinkage);
    for (const auto& g : m.global_values())
        if (!g.isDeclaration() && !g.hasLocalLinkage() && !g.hasAvailableExternallyLinkage())
            (llvm::isa<llvm::GlobalVariable>(g) && g.hasLinkOnceLinkage() ? o.discardable_out : o.defined_out)
                ->push_back(g.getName().str());
}

// A program's object is linked against archives that were built before it, so
// nothing outside it calls one of its Logos-mangled functions: rustc gives a binary
// crate's items internal linkage for the same reason. Internal, a function is seen
// whole by the optimiser: IPSCCP folds an argument every caller passes the same
// constant (bench/parity spectral's `n`), dead-argument elimination and inlining of
// a single caller follow.
//
// Only an external definition is the program's own (a non-generic item of its
// packages). A mono instance (weak_odr) or glue (linkonce_odr) may also be defined
// by an archive, and the two copies must stay one function: an internal copy would
// have an address of its own. Kept external besides: `main` and
// every name the program or the runtime chose (`extern`, `#[no_mangle]`,
// `#[export_name]`: no `$`, which only the mangler writes), and anything in an
// explicit section or `llvm.used` (gathered by section or kept by name).
// Variables keep their linkage: a stdlib static re-emitted here is one object with
// the archive's copy.
static int internalize_program_functions(llvm::Module& m) {
    llvm::SmallVector<llvm::GlobalValue*, 8> used_vec;
    llvm::collectUsedGlobalVariables(m, used_vec, /*CompilerUsed=*/false);
    llvm::collectUsedGlobalVariables(m, used_vec, /*CompilerUsed=*/true);
    const llvm::SmallPtrSet<const llvm::GlobalValue*, 8> used(used_vec.begin(), used_vec.end());
    int n = 0;
    for (auto& f : m) {
        if (f.isDeclaration() || f.hasLocalLinkage() || f.hasSection() || used.count(&f)) continue;
        if (f.getLinkage() != llvm::GlobalValue::ExternalLinkage) continue;
        const llvm::StringRef name = f.getName();
        if (name.find('$') == llvm::StringRef::npos) continue;
        f.setLinkage(llvm::GlobalValue::InternalLinkage);
        f.setVisibility(llvm::GlobalValue::DefaultVisibility);
        f.setComdat(nullptr);
        f.setDSOLocal(true);
        ++n;
    }
    return n;
}

int physical_cores() {
    static const int n = [] {
#if defined(__linux__)
        std::set<std::pair<std::string, std::string>> cores;   // (package, core) of each online cpuN
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator("/sys/devices/system/cpu", ec)) {
            const std::string name = e.path().filename().string();
            if (name.size() < 4 || name.compare(0, 3, "cpu") != 0 ||
                name.find_first_not_of("0123456789", 3) != std::string::npos) continue;
            std::ifstream pk(e.path() / "topology/physical_package_id"), co(e.path() / "topology/core_id");
            std::string p, k;
            if (pk >> p && co >> k) cores.insert({p, k});
        }
        if (!cores.empty()) return int(cores.size());
#endif
        // macOS (sysctl hw.physicalcpu) and Windows (GetLogicalProcessorInformationEx) go here.
        const unsigned hw = std::thread::hardware_concurrency();
        return hw ? int(hw) : 1;
    }();
    return n;
}

int knee_workers() {
    unsigned hw = std::thread::hardware_concurrency();
    int workers = int(hw ? (hw > 2 ? hw / 2 : 1) : 4);
    if (const char* e = std::getenv("LOGOS_EMIT_WORKERS")) {
        int v = std::atoi(e);
        if (v >= 1) workers = v;
    }
    if (hw && workers > int(hw)) workers = int(hw);
    return workers;
}

int emit_workers() {
    const unsigned hw = std::thread::hardware_concurrency();
    if (!std::getenv("LOGOS_EMIT_WORKERS") && hw && jobserver::inherited()) return int(hw);
    return knee_workers();
}

void on_pool_impl(int n, int workers, const std::function<void(int)>& f) {
    std::atomic<int> next{0};
    auto run = [&] { for (int i; (i = next.fetch_add(1)) < n;) f(i); };
    const int extra = std::min(workers, n) - 1;
    if (extra <= 0) { run(); return; }
    const int cancel = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    std::vector<std::thread> pool;   // written by the acquirer only, joined after it
    // The acquirer holds no token and runs no item; samplers skip it by name. It is
    // born with the name (a thread inherits its creator's), the caller wearing it only
    // around the spawn, and a worker renames itself before its first item.
    char own[16] = "logosc";
    ::pthread_getname_np(::pthread_self(), own, sizeof own);
    ::pthread_setname_np(::pthread_self(), "logosc-jsacq");
    std::thread acquirer([&] {
        jobserver::block_signals();   // and the workers it starts inherit the mask
        while (int(pool.size()) < extra && next.load() < n) {
            const int tok = jobserver::try_acquire();
            if (tok < 0) { if (jobserver::wait(cancel)) return; continue; }
            pool.emplace_back([&run, tok] {
                ::pthread_setname_np(::pthread_self(), "logosc-jswork");
                run(); jobserver::release(tok);
            });
        }
    });
    ::pthread_setname_np(::pthread_self(), own);
    run();
    const uint64_t one = 1;
    if (cancel >= 0 && ::write(cancel, &one, sizeof one) < 0) {}
    acquirer.join();
    for (auto& t : pool) t.join();
    if (cancel >= 0) ::close(cancel);
}

int lower_and_emit_object(lir::LProgram& prog,
                           const std::string& output_path,
                           const LowerEmitOpts& opts)
{
    llvm::LLVMContext llvm_ctx;
    int rc = 0;
    auto llvm_module = lower_to_llvm_ir(prog, opts, llvm_ctx, &rc);
    if (!llvm_module) return rc;
    collect_defined(*llvm_module, opts);

    if (opts.emit_llvm) { llvm_module->print(llvm::outs(), nullptr); return 0; }
    if (opts.jit_module_out) { *opts.jit_module_out = std::move(llvm_module); return 0; }

    auto target_machine = make_target_machine(*llvm_module, opts);
    if (!target_machine) return 1;
    if (opts.opt_level == 0) {   // optimise() does both above 0
        demote_large_returns(*llvm_module);
        large_aggregate_copies_to_memcpy(*llvm_module);
    }
    if (opts.opt_level > 0) {
        if (opts.internalize_program && llvm_module->getFunction("main") &&
            !llvm_module->getFunction("main")->isDeclaration())
            internalize_program_functions(*llvm_module);
        // Only a program imports its archives' attributes. A library publishes what it
        // infers from its OWN code: were it to import too, its archive would depend on
        // which of its dependencies' archives were final when it was built (a pipelined
        // build reads metadata archives, which carry no attributes; pipeline_gate).
        if (opts.internalize_program) apply_archive_fn_attrs(*llvm_module);
        optimise(*llvm_module, *target_machine, opts, OptStage::PerModule);
        if (!opts.internalize_program) publish_fn_attrs(*llvm_module);
    }

    // Post-optimization IR dump (counterpart to the PRE-opt --emit-llvm above).
    if (opts.emit_llvm_opt) { llvm_module->print(llvm::outs(), nullptr); return 0; }

    // SURVEY-A instrumentation (temporary, env-gated): per-LLVM-function
    // instruction count AFTER the opt pipeline — the closest cheap proxy for
    // "how much object code does this function cost". Joined offline with
    // LOGOS_DUMP_FN_FILES (symbol → source_file) to see how a per-source-file
    // split would divide the backend's work.
    if (const char* dump = std::getenv("LOGOS_DUMP_FN_SIZES")) {
        std::error_code dec;
        llvm::raw_fd_ostream df(dump, dec, llvm::sys::fs::OF_Text);
        if (!dec) {
            for (auto& f : *llvm_module) {
                if (f.isDeclaration()) continue;
                size_t n = 0;
                for (auto& bb : f) n += bb.size();
                df << f.getName() << "\t" << n << "\n";
            }
        }
    }
    return emit_object_file(*llvm_module, *target_machine, output_path);
}

struct LoweredUnits {
    std::vector<std::string> out_paths, ids;
    LowerEmitOpts opts;
    int workers = 1;
    std::vector<std::unique_ptr<llvm::LLVMContext>> ctx;
    std::vector<std::unique_ptr<llvm::Module>> mods;
};
void LoweredUnitsDeleter::operator()(LoweredUnits* u) const { delete u; }

LoweredUnitsPtr lower_codegen_units(lir::LProgram& prog, const std::vector<std::string>& out_paths,
                                    const LowerEmitOpts& opts, const std::string& module_id, int workers,
                                    const std::vector<std::string>& jit_paths) {
    const int n = int(out_paths.size());
    // The target registry is process-global: initialise it before the threads start.
    init_llvm_targets();
    LoweredUnitsPtr lu(new LoweredUnits);
    lu->out_paths = out_paths;
    lu->opts = opts;
    lu->opts.defined_out = lu->opts.discardable_out = nullptr;
    lu->workers = workers;
    lu->ids.resize(size_t(n));
    lu->ctx.resize(size_t(n));
    lu->mods.resize(size_t(n));
    std::vector<std::vector<std::string>> defined_by_unit(static_cast<size_t>(n)), discardable_by_unit(defined_by_unit);
    std::atomic<bool> failed{false};

    // A unit's id names its LLVM module and source file, so its locals' GUIDs differ
    // from another unit's, and its hash suffixes the locals ThinLTO promotes
    // (`.llvm.<hash>`). Both are functions of the module and the unit index only.
    std::vector<layout::UnitRecords> recs(static_cast<size_t>(n));
    on_pool(n, workers, [&](int i) {
        if (failed.load()) return;
        struct Records {
            explicit Records(layout::UnitRecords* u) { layout::set_unit_records(u); }
            ~Records() { layout::set_unit_records(nullptr); }
        } records(&recs[size_t(i)]);
        lu->ids[size_t(i)] = module_id + "#" + std::to_string(i);
        LowerEmitOpts u = opts;
        u.shard_index = i;
        u.shard_count = n;
        u.defined_out = opts.defined_out ? &defined_by_unit[size_t(i)] : nullptr;
        u.discardable_out = &discardable_by_unit[size_t(i)];
        auto& ctx = lu->ctx[size_t(i)] = std::make_unique<llvm::LLVMContext>();
        int rc = 0;
        auto m = lower_to_llvm_ir(prog, u, *ctx, &rc);
        if (!m) { failed.store(true); return; }
        collect_defined(*m, u);
        m->setModuleIdentifier(lu->ids[size_t(i)]);
        m->setSourceFileName(lu->ids[size_t(i)]);
        if (!jit_paths.empty()) {   // the JIT object: this unit as lowered, at -O0, no LTO
            LowerEmitOpts j = u;
            j.opt_level = 0;
            auto c = llvm::CloneModule(*m);
            // A dependent's metaprograms run it in the compiler's JIT: the host's code
            // whatever --target is (target.hpp: the target lays scalars out as the host).
            if (!target_is_host()) {
                c->setTargetTriple(llvm::Triple(host_triple()));
                j.target_cpu = "native";
            }
            auto tm = make_target_machine(*c, j);
            if (!tm || emit_object_file(*c, *tm, jit_paths[size_t(i)]) != 0) { failed.store(true); return; }
        }
        lu->mods[size_t(i)] = std::move(m);
    });
    for (auto& r : recs) {
        layout::ledger().insert(layout::ledger().end(), r.ledger.begin(), r.ledger.end());
        layout::declines().insert(layout::declines().end(), r.declines.begin(), r.declines.end());
        std::fputs(r.out.c_str(), stderr);
        if (!r.fatal.empty()) llvm::report_fatal_error(llvm::StringRef(r.fatal));
    }
    layout::end_gen_round();
    if (failed.load()) return nullptr;
    for (int i = 0; opts.defined_out && i < n; ++i) {
        auto& d = defined_by_unit[size_t(i)];
        auto& v = discardable_by_unit[size_t(i)];
        opts.defined_out->insert(opts.defined_out->end(), d.begin(), d.end());
        opts.discardable_out->insert(opts.discardable_out->end(), v.begin(), v.end());
    }
    return lu;
}

int finish_codegen_units(LoweredUnits& lu) {
    const int n = int(lu.out_paths.size());
    const auto& opts = lu.opts;
    const int workers = lu.workers;
    const auto& ids = lu.ids;
    const auto& out_paths = lu.out_paths;
    std::vector<llvm::SmallVector<char, 0>> bitcode(static_cast<size_t>(n));
    std::atomic<bool> failed{false};

    // 1. Each unit: the ThinLTO prelink pipeline, bitcode with its summary.
    on_pool(n, workers, [&](int i) {
        if (failed.load()) return;
        auto& m = lu.mods[size_t(i)];
        auto tm = make_target_machine(*m, opts);
        if (!tm) { failed.store(true); return; }
        // A library's units import no archive attributes (see lower_and_emit_object).
        auto summary = optimise(*m, *tm, opts, OptStage::ThinPreLink);
        llvm::raw_svector_ostream os(bitcode[size_t(i)]);
        llvm::WriteBitcodeToFile(*m, os, false, summary.get());
        m.reset();
        lu.ctx[size_t(i)].reset();
    });
    if (failed.load()) return 1;

    // 2. The combined index: one prevailing copy per symbol (the lowest unit's), the
    //    import lists, and promotion of the locals an import reaches. Every external
    //    symbol is a root and stays external (ADR 0049 D3): nothing is internalized.
    llvm::ModuleSummaryIndex index(/*HaveGVs=*/false);
    std::vector<llvm::BitcodeModule> bms;
    for (int i = 0; i < n; ++i) {
        llvm::MemoryBufferRef ref(llvm::StringRef(bitcode[size_t(i)].data(), bitcode[size_t(i)].size()),
                                  ids[size_t(i)]);
        auto bml = llvm::getBitcodeModuleList(ref);
        if (!bml || bml->size() != 1) {
            if (!bml) llvm::consumeError(bml.takeError());
            return 1;
        }
        auto* bm = &bml->front();
        auto digest = llvm::SHA1::hash(llvm::arrayRefFromStringRef(ids[size_t(i)]));
        llvm::ModuleHash h{};
        for (size_t w = 0; w < h.size(); ++w)
            h[w] = uint32_t(digest[4 * w]) << 24 | uint32_t(digest[4 * w + 1]) << 16 |
                   uint32_t(digest[4 * w + 2]) << 8 | uint32_t(digest[4 * w + 3]);
        index.addModule(ids[size_t(i)], h);
        if (auto e = bm->readSummary(index, ids[size_t(i)])) {
            llvm::consumeError(std::move(e));
            return 1;
        }
        bms.push_back(*bm);
    }
    llvm::DenseMap<llvm::StringRef, llvm::GVSummaryMapTy> defined;
    index.collectDefinedGVSummariesPerModule(defined);
    llvm::DenseMap<llvm::GlobalValue::GUID, llvm::StringRef> prevailing;
    for (int i = 0; i < n; ++i)
        if (auto d = defined.find(llvm::StringRef(ids[size_t(i)])); d != defined.end())
            for (auto& [guid, s] : d->second)
                if (!llvm::GlobalValue::isLocalLinkage(s->linkage())) prevailing.try_emplace(guid, s->modulePath());
    llvm::DenseSet<llvm::GlobalValue::GUID> roots;
    for (auto& [guid, mod] : prevailing) roots.insert(guid);
    auto is_prevailing = [&](llvm::GlobalValue::GUID g, const llvm::GlobalValueSummary* s) {
        auto it = prevailing.find(g);
        return it == prevailing.end() || it->second == s->modulePath();
    };
    llvm::computeDeadSymbolsWithConstProp(
        index, roots,
        [&](llvm::GlobalValue::GUID g) {
            return prevailing.count(g) ? llvm::PrevailingType::Yes : llvm::PrevailingType::Unknown;
        },
        /*ImportEnabled=*/true);
    llvm::thinLTOResolvePrevailingInIndex(llvm::lto::Config(), index, is_prevailing,
                                          [](llvm::StringRef, llvm::GlobalValue::GUID,
                                             llvm::GlobalValue::LinkageTypes) {},
                                          roots);
    llvm::FunctionImporter::ImportListsTy imports{static_cast<size_t>(n)};
    llvm::DenseMap<llvm::StringRef, llvm::FunctionImporter::ExportSetTy> exports;
    llvm::ComputeCrossModuleImport(index, defined, is_prevailing, imports, exports);
    llvm::thinLTOInternalizeAndPromoteInIndex(
        index,
        [&](llvm::StringRef mod, llvm::ValueInfo vi) {
            if (roots.count(vi.getGUID())) return true;
            auto e = exports.find(mod);
            return e != exports.end() && e->second.contains(vi);
        },
        is_prevailing);

    // 3. Each unit: promote, import from the others, the ThinLTO backend pipeline,
    //    codegen. The index is shared read-only.
    std::map<llvm::StringRef, int> unit_of;
    for (int i = 0; i < n; ++i) unit_of[ids[size_t(i)]] = i;
    on_pool(n, workers, [&](int i) {
        if (failed.load()) return;
        llvm::LLVMContext ctx;
        auto fail = [&](llvm::Error e) {
            std::fprintf(stderr, "logosc: codegen unit %d/%d: %s\n", i, n,
                         llvm::toString(std::move(e)).c_str());
            failed.store(true);
        };
        auto m = bms[size_t(i)].parseModule(ctx);
        if (!m) return fail(m.takeError());
        auto tm = make_target_machine(**m, opts);
        if (!tm) { failed.store(true); return; }
        // As LTOBackend for a PIC ELF object: an imported declaration may be preempted.
        const bool clear_dso_local = true;
        llvm::renameModuleForThinLTO(**m, index, clear_dso_local);
        static const llvm::GVSummaryMapTy none;
        auto d = defined.find(llvm::StringRef(ids[size_t(i)]));
        llvm::thinLTOFinalizeInModule(**m, d == defined.end() ? none : d->second, /*PropagateAttrs=*/true);
        auto loader = [&](llvm::StringRef id) {
            return bms[size_t(unit_of.at(id))].getLazyModule(ctx, /*ShouldLazyLoadMetadata=*/true,
                                                              /*IsImporting=*/true);
        };
        llvm::FunctionImporter importer(index, loader, clear_dso_local);
        if (auto r = importer.importFunctions(**m, imports.lookup(ids[size_t(i)])); !r)
            return fail(r.takeError());
        retype_calls_to_callee(**m);
        optimise(**m, *tm, opts, OptStage::ThinBackend, &index);
        if (opts.opt_level > 0) publish_fn_attrs(**m);
        if (emit_object_file(**m, *tm, out_paths[size_t(i)]) != 0) failed.store(true);
    });
    return failed.load() ? 1 : 0;
}

} // namespace logos::compiler
