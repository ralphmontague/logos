// Logos project — https://github.com/victor-smirnov/logos
//
// mlir_gen_coro.cpp — ADR 0069 R3: the coroutine transform.
//
// An async block / async fn body reaches codegen as the closure
// `|__task_context: ResumeTy| -> R { B }` held by the lang struct
// `AsyncBlock<F> { body: AsyncBody<F> { f: F }, state: u32 }` (stdlib/lang/future), each await point a
// call `coroutine_suspend(__task_context)` (the HIR's desugaring, rustc's). The
// closure's body function is generated as any closure body, with `self` the
// future (its env is the first field, at offset 0), and then transformed on the
// CFG, after mono and before LLVM, where every type is concrete:
//
//   * a new entry block loads the state and switches: 0 to the body's start,
//     3 + k to the block after the k-th await point, anything else traps
//     (resumed after completion);
//   * each await point becomes `state = 3 + k; return` (the result is a value
//     only in state 1) and the rest of its block the resume block;
//   * each return stores state 1;
//   * every alloca of the body moves into the frame, and every SSA value whose
//     definition no longer dominates a use (it is live across an await point)
//     is stored to a frame slot after its definition and loaded before the use.
//
// The frame is an identified LLVM struct the future's type carries after its
// declared fields; its body is set here, so the future's size is known when its
// body has been generated — on demand, when a layout question first needs it
// (coro_ensure_). It is the layout D2 asks for: one struct, allocated by nobody,
// its size known before optimisation. All locals are in it (no overlap between
// states yet, as rustc has).

#include "mlir_gen_impl.hpp"

#include <mlir/IR/Dominance.h>

#include <functional>
#include <map>

namespace logos::compiler {

namespace {
constexpr const char* kSuspendMarker = "__logos_coro_suspend";
constexpr int32_t kStateUnresumed = 0, kStateReturned = 1, kStateFirstSuspend = 3;
}

TypeRef MLIRGenImpl::coro_closure_of_(TypeRef t) {
    if (!t || (t.kind() != LogosType::Kind::Struct)) return {};
    if (!type_is_lang_item_exact(t, "async_block")) return {};
    auto ta = t.type_args();
    if (ta.empty() || !ta[0] || ta[0].kind() != LogosType::Kind::Closure) return {};
    return ta[0];
}

TypeRef MLIRGenImpl::coro_closure_of_def_(lir_view::StructView sd) {
    const std::string_view id = lang_item_identity("async_block");
    if (id.empty()) return {};
    const auto sep = id.rfind("::");
    if (sep == std::string_view::npos || id.substr(0, sep) != sd.pkg()) return {};
    const std::string_view base = id.substr(sep + 2), nm = sd.name();
    if (!nm.starts_with(base) || (nm.size() > base.size() && std::isalnum((unsigned char)nm[base.size()])))
        return {};
    // `{ body: AsyncBody<F>, state: u32 }`, AsyncBody<F> = `{ f: F }`: F at offset 0.
    auto fs = sd.fields();
    if (fs.size() != 2) return {};
    TypeRef b = fs[0].type(pool_impl());
    if (!b || b.kind() != LogosType::Kind::Struct || b.type_args().empty()) return {};
    TypeRef f = b.type_args()[0];
    return f && f.kind() == LogosType::Kind::Closure ? f : TypeRef{};
}

bool MLIRGenImpl::coro_body_(lir_view::FunctionView cfn) {
    TypeRef p;
    size_t n = 0;
    for (auto prm : cfn.params()) {
        if (prm.is_env()) continue;
        if (n++) return false;
        p = prm.type(pool_impl());
    }
    return n == 1 && type_is_lang_item_exact(p, "ResumeTy");
}

mlir::LLVM::LLVMStructType MLIRGenImpl::coro_frame_type_(TypeRef closure_t) {
    return mlir::LLVM::LLVMStructType::getIdentified(builder_.getContext(),
                                                     "logos.coro.frame$" + type_symbol_code(closure_t));
}

void MLIRGenImpl::coro_recursion_(TypeRef closure_t) {
    if (coro_recursive_.insert(type_symbol_code(closure_t)).second)
        user_error_(std::format("recursion in an async fn requires boxing: the future of the async body `{}` "
                                "would contain itself (E0733)", type_str(closure_t)));
}

bool MLIRGenImpl::coro_begin_(TypeRef closure_t) {
    if (!coro_active_.insert(type_symbol_code(closure_t)).second) {
        if (coro_size_probe_) { coro_size_deferred_ = true; return false; }
        coro_recursion_(closure_t);
        return false;
    }
    return true;
}

void MLIRGenImpl::coro_end_(TypeRef closure_t) { coro_active_.erase(type_symbol_code(closure_t)); }

bool MLIRGenImpl::coro_ensure_(TypeRef closure_t) {
    auto frame = coro_frame_type_(closure_t);
    if (frame.isInitialized()) return true;
    if (coro_active_.count(type_symbol_code(closure_t))) {
        if (coro_size_probe_) { coro_size_deferred_ = true; return false; }   // size_const: left to LLVM
        coro_recursion_(closure_t);
        return false;
    }
    if (coro_recursive_.count(type_symbol_code(closure_t))) return false;
    // The literal, through its body function (by the env type) and the block
    // they share.
    di_closure_body_of_(closure_t);
    auto it = di_closure_body_.find(type_symbol_code(closure_t));
    if (it == di_closure_body_.end() || !prog_)
        return bug_false("async body `{}` has no body function", type_str(closure_t));
    auto body = it->second.body();
    auto bit = body ? prog_->closure_box_by_body.find(body.addr()) : prog_->closure_box_by_body.end();
    if (bit == prog_->closure_box_by_body.end())
        return bug_false("async body `{}` has no literal", type_str(closure_t));
    {
        // Asked where no function is lowered (a declaration's attributes, a type's
        // registration): the body function goes to the module all the same.
        mlir::OpBuilder::InsertionGuard g(builder_);
        if (!builder_.getBlock()) builder_.setInsertionPointToEnd(coro_mod_.getBody());
        gen_closure(lir_view::EClosureBoxView{bit->second}, closure_t, /*body_only=*/true);
    }
    if (!frame.isInitialized())
        return bug_false("async body `{}`: its frame was not laid out", type_str(closure_t));
    return true;
}

// `coroutine_suspend(cx)`: the await point. The marker call is split by the
// transform; after it the body holds the context the next poll resumed it with,
// which is the resume function's argument.
mlir::Value MLIRGenImpl::gen_coro_suspend_() {
    if (!coro_cx_arg_) return bug_null("`coroutine_suspend` outside an async body");
    auto mod = builder_.getBlock()->getParent()->getParentOfType<mlir::ModuleOp>();
    auto fty = mlir::LLVM::LLVMFunctionType::get(mlir::LLVM::LLVMVoidType::get(builder_.getContext()), {});
    if (!mod.lookupSymbol<mlir::LLVM::LLVMFuncOp>(kSuspendMarker)) {
        mlir::OpBuilder::InsertionGuard g(builder_);
        builder_.setInsertionPointToEnd(mod.getBody());
        builder_.create<mlir::LLVM::LLVMFuncOp>(builder_.getUnknownLoc(), kSuspendMarker, fty);
    }
    builder_.create<mlir::LLVM::CallOp>(loc_, fty, kSuspendMarker, mlir::ValueRange{});
    return spill_to_alloca(coro_cx_arg_);
}

// `coroutine_resume(c, cx)`: the resume function of F, called with the future's
// address as the closure's `self` (the env is the future's first field) and the
// context as its argument, by the signature the body is defined with.
mlir::Value MLIRGenImpl::gen_coro_resume_(const std::vector<lir_view::ExprRef>& args, TypeRef ret) {
    if (args.size() != 2) return bug_null("`coroutine_resume` with {} arguments", args.size());
    TypeRef ct = args[0].type(pool_impl());
    if (ct && (ct.kind() == LogosType::Kind::MutRef || ct.kind() == LogosType::Kind::Ref ||
               ct.kind() == LogosType::Kind::Ptr))
        ct = ct.pointee();
    TypeRef closure_t = coro_closure_of_(ct);
    if (!closure_t) return bug_null("`coroutine_resume` of a `{}`, not an async body's future", type_str(ct));
    if (!coro_ensure_(closure_t)) return nullptr;
    mlir::Value self = gen_expr(args[0]);
    if (!self) return nullptr;
    std::vector<lir_view::ExprRef> rest{args[1]};
    FnSig sig = fn_sig({args[1].type(pool_impl())}, ret, /*leading_ptrs=*/1);
    llvm::SmallVector<mlir::Value> cargs{self};
    if (!lower_call_args(rest, sig, cargs)) return nullptr;
    auto r = call_closure_body_(closure_t, sig, cargs);
    if (r && mlir::isa<mlir::LLVM::LLVMStructType>(r.getType())) return spill_to_alloca(r);
    return r;
}

// `coroutine_drop(c)`: the resume function with a null context; the body leaves
// from its await point dropping what is live (the HIR's cancel path), and its
// result, never a value, is not read.
mlir::Value MLIRGenImpl::gen_coro_drop_(const std::vector<lir_view::ExprRef>& args) {
    if (args.size() != 1) return bug_null("`coroutine_drop` with {} arguments", args.size());
    TypeRef ct = args[0].type(pool_impl());
    if (ct && (ct.kind() == LogosType::Kind::MutRef || ct.kind() == LogosType::Kind::Ref ||
               ct.kind() == LogosType::Kind::Ptr))
        ct = ct.pointee();
    TypeRef closure_t = coro_closure_of_(ct);
    if (!closure_t) return bug_null("`coroutine_drop` of a `{}`, not an async body's future", type_str(ct));
    if (!coro_ensure_(closure_t)) return nullptr;
    auto it = di_closure_body_.find(type_symbol_code(closure_t));
    if (it == di_closure_body_.end()) return bug_null("async body `{}` has no body function", type_str(closure_t));
    TypeRef resume_t;
    for (auto p : it->second.params())
        if (!p.is_env()) resume_t = p.type(pool_impl());
    FnSig sig = fn_sig({resume_t}, it->second.ret_type(pool_impl()), /*leading_ptrs=*/1);
    mlir::Value self = gen_expr(args[0]);
    if (!self) return nullptr;
    llvm::SmallVector<mlir::Value> cargs{self};
    if (!sig.arg_of_param.empty() && sig.arg_of_param[0] >= 0) {
        mlir::Type at = sig.args[unsigned(sig.arg_of_param[0])];
        if (mlir::isa<mlir::LLVM::LLVMPointerType>(at)) {
            // The context by reference: a slot holding a null `cx`.
            auto slot = create_entry_alloca(ptr_type());
            builder_.create<mlir::LLVM::StoreOp>(loc_, builder_.create<mlir::LLVM::ZeroOp>(loc_, ptr_type()), slot);
            cargs.push_back(slot);
        } else {
            cargs.push_back(builder_.create<mlir::LLVM::ZeroOp>(loc_, at));
        }
    }
    call_closure_body_(closure_t, sig, cargs);
    return nullptr;
}

bool MLIRGenImpl::coro_transform_(mlir::LLVM::LLVMFuncOp fn, TypeRef closure_t,
                                  mlir::LLVM::LLVMStructType env_ty) {
    namespace L = mlir::LLVM;
    auto* ctx = builder_.getContext();
    mlir::OpBuilder b(ctx);
    const auto loc = fn.getLoc();
    auto i32 = b.getI32Type();
    auto ptr = L::LLVMPointerType::get(ctx);
    auto frame_ty = coro_frame_type_(closure_t);
    if (frame_ty.isInitialized()) return bug_false("async body `{}` transformed twice", type_str(closure_t));
    // Its future would contain itself (E0733, reported): no layout, no transform.
    if (coro_recursive_.count(type_symbol_code(closure_t))) {
        (void)frame_ty.setBody({}, false);
        return false;
    }
    mlir::Region& region = fn.getBody();
    if (region.empty()) return bug_false("async body `{}` has no body", type_str(closure_t));
    mlir::Block* old_entry = &region.front();

    std::vector<L::CallOp> suspends;
    std::vector<L::ReturnOp> rets;
    std::vector<L::AllocaOp> allocas;
    fn.walk([&](mlir::Operation* op) {
        if (auto c = mlir::dyn_cast<L::CallOp>(op)) {
            if (auto callee = c.getCallee(); callee && *callee == kSuspendMarker) suspends.push_back(c);
        } else if (auto r = mlir::dyn_cast<L::ReturnOp>(op)) rets.push_back(r);
        else if (auto a = mlir::dyn_cast<L::AllocaOp>(op)) allocas.push_back(a);
    });

    // R6b: a slot that holds a future of an async body (a recursive call's on its way into a box, or
    // any other) stays on the stack if it is not live across an await point: in the frame it could
    // make the frame contain itself, directly or through another body's frame (mutual recursion
    // boxed on one side), whichever body is laid out first. Live means: from the await point a use
    // of the slot is reachable before a store of a whole new value into it (a loop's next pass
    // stores its temporary afresh). What refers into the slot is seen by its drop, a use after the
    // await point, for a future has drop glue; a future held through `#[no_auto_drop]`
    // (`ManuallyDrop`) has none, so such a wrapper does not make a slot eligible. A slot in the
    // frame whose type holds the body's own frame, through the frames laid out so far, means the
    // future does contain itself (E0733).
    std::vector<L::AllocaOp> stack_allocas;
    {
        const llvm::StringRef frame_pfx = "logos.coro.frame$";
        std::function<bool(mlir::Type, bool, llvm::SmallPtrSetImpl<mlir::Type>&)> holds =
            [&](mlir::Type t, bool own, llvm::SmallPtrSetImpl<mlir::Type>& seen) -> bool {
            if (auto st = mlir::dyn_cast<L::LLVMStructType>(t)) {
                if (st == frame_ty) return true;
                if (st.isIdentified()) {
                    if (!own && st.getName().starts_with(frame_pfx)) return true;
                    if (!st.isInitialized() || !seen.insert(t).second) return false;
                    if (!own) {
                        auto it = all_struct_defs_.find(st.getName().str());
                        if (it != all_struct_defs_.end() && it->second.no_auto_drop()) return false;
                    }
                }
                for (auto e : st.getBody())
                    if (holds(e, own, seen)) return true;
                return false;
            }
            if (auto at = mlir::dyn_cast<L::LLVMArrayType>(t)) return holds(at.getElementType(), own, seen);
            return false;
        };
        std::vector<L::AllocaOp> kept;
        for (auto a : allocas) {
            llvm::SmallPtrSet<mlir::Type, 8> seen;
            const bool eligible = !suspends.empty() && holds(a.getElemType(), /*own=*/false, seen);
            bool across = true;
            if (eligible) {
                // Its uses, through the addresses computed from it; a whole store into it is a kill.
                mlir::Value slot = a.getResult();
                llvm::SmallPtrSet<mlir::Operation*, 16> uses, kills;
                std::vector<mlir::Value> work{slot};
                while (!work.empty()) {
                    mlir::Value v = work.back();
                    work.pop_back();
                    for (auto* u : v.getUsers()) {
                        if (auto g = mlir::dyn_cast<L::GEPOp>(u); g && g.getBase() == v) { work.push_back(g.getResult()); continue; }
                        auto* top = region.findAncestorOpInRegion(*u);
                        if (!top) continue;
                        if (v == slot) {
                            if (auto st = mlir::dyn_cast<L::StoreOp>(u); st && st.getAddr() == slot &&
                                                                          st.getValue().getType() == a.getElemType()) {
                                kills.insert(top); continue;
                            }
                            if (auto mc = mlir::dyn_cast<L::MemcpyOp>(u); mc && mc.getDst() == slot && mc.getSrc() != slot) {
                                kills.insert(top); continue;
                            }
                        }
                        uses.insert(top);
                    }
                }
                // The first event (use or kill) of each block, and after a point in it.
                auto first_event = [&](mlir::Block* blk, mlir::Block::iterator from) -> int {
                    for (auto it = from; it != blk->end(); ++it) {
                        if (uses.contains(&*it)) return 1;
                        if (kills.contains(&*it)) return 2;
                    }
                    return 0;
                };
                std::unordered_map<mlir::Block*, int> first;
                for (auto& blk : region) first[&blk] = first_event(&blk, blk.begin());
                std::unordered_map<mlir::Block*, bool> live_in;
                for (auto& blk : region) live_in[&blk] = first[&blk] == 1;
                auto live_out = [&](mlir::Block* blk) {
                    for (auto* sx : blk->getSuccessors())
                        if (live_in[sx]) return true;
                    return false;
                };
                for (bool changed = true; changed;) {
                    changed = false;
                    for (auto& blk : region)
                        if (!live_in[&blk] && first[&blk] == 0 && live_out(&blk)) { live_in[&blk] = true; changed = true; }
                }
                across = false;
                for (auto m : suspends) {
                    mlir::Block* bm = m->getBlock();
                    const int ev = first_event(bm, std::next(mlir::Block::iterator(m.getOperation())));
                    if (ev == 1 || (ev == 0 && live_out(bm))) { across = true; break; }
                }
            }
            if (!across) { stack_allocas.push_back(a); continue; }
            llvm::SmallPtrSet<mlir::Type, 8> seen_own;
            if (holds(a.getElemType(), /*own=*/true, seen_own)) {
                coro_recursion_(closure_t);
                (void)frame_ty.setBody({}, false);
                return false;
            }
            kept.push_back(a);
        }
        allocas = std::move(kept);
    }

    // The state word follows the env (the future is `{ env, u32, frame }`). Addressed through the
    // type, not a byte offset: the env may hold the future of a body whose frame is not laid out
    // yet (an inner block capturing its enclosing recursive body's future), sized only by LLVM.
    auto head_ty = L::LLVMStructType::getLiteral(b.getContext(), {env_ty, i32});

    // A new entry block takes the function's arguments.
    auto* entry = new mlir::Block();
    region.getBlocks().push_front(entry);
    for (auto a : old_entry->getArguments()) entry->addArgument(a.getType(), a.getLoc());
    for (unsigned i = 0; i < old_entry->getNumArguments(); ++i)
        old_entry->getArgument(i).replaceAllUsesWith(entry->getArgument(i));
    old_entry->eraseArguments(0, old_entry->getNumArguments());
    mlir::Value self = entry->getArgument(0);
    b.setInsertionPointToStart(entry);
    // The stack slots open the new entry, which every resume passes through.
    for (auto a : stack_allocas) {
        mlir::Operation* n = a.getArraySize().getDefiningOp();
        if (!n || !n->hasTrait<mlir::OpTrait::ConstantLike>())
            return bug_false("async body `{}`: an alloca of no constant count", type_str(closure_t));
        mlir::Operation* nc = b.clone(*n);
        a->moveAfter(nc);
        a.getArraySizeMutable().assign(nc->getResult(0));
        b.setInsertionPointAfter(a);
    }
    mlir::Value state_p = b.create<L::GEPOp>(loc, ptr, head_ty, self,
                                             llvm::ArrayRef<L::GEPArg>{int32_t(0), int32_t(1)});
    auto store_state = [&](int32_t st) {
        auto c = b.create<L::ConstantOp>(loc, i32, b.getI32IntegerAttr(st));
        b.create<L::StoreOp>(loc, c, state_p);
    };

    // Each return completes the body.
    for (auto r : rets) {
        b.setInsertionPoint(r);
        store_state(kStateReturned);
    }

    // Each await point: suspend with its state; the rest of its block resumes.
    mlir::Type ret_ty = fn.getFunctionType().getReturnType();
    const bool void_ret = mlir::isa<L::LLVMVoidType>(ret_ty);
    std::vector<mlir::Block*> resumes;
    for (size_t k = 0; k < suspends.size(); ++k) {
        auto m = suspends[k];
        mlir::Block* blk = m->getBlock();
        mlir::Block* resume = blk->splitBlock(m->getNextNode());
        b.setInsertionPoint(m);
        store_state(kStateFirstSuspend + int32_t(k));
        if (void_ret) b.create<L::ReturnOp>(loc, mlir::ValueRange{});
        else b.create<L::ReturnOp>(loc, mlir::ValueRange{b.create<L::ZeroOp>(loc, ret_ty).getResult()});
        m.erase();
        resumes.push_back(resume);
    }

    // The dispatch on entry; any other state traps (resumed after completion).
    auto* bad = new mlir::Block();
    region.push_back(bad);
    b.setInsertionPointToStart(bad);
    b.create<L::Trap>(loc);
    b.create<L::UnreachableOp>(loc);
    b.setInsertionPointToEnd(entry);
    mlir::Value st = b.create<L::LoadOp>(loc, i32, state_p);
    llvm::SmallVector<int32_t> case_vals{kStateUnresumed};
    llvm::SmallVector<mlir::Block*> case_dests{old_entry};
    for (size_t k = 0; k < resumes.size(); ++k) {
        case_vals.push_back(kStateFirstSuspend + int32_t(k));
        case_dests.push_back(resumes[k]);
    }
    llvm::SmallVector<mlir::ValueRange> case_ops(case_vals.size(), mlir::ValueRange{});
    b.create<L::SwitchOp>(loc, st, bad, mlir::ValueRange{}, case_vals, case_dests, case_ops);

    if (suspends.empty()) {
        // Nothing lives across an await point: the locals stay on the stack.
        if (mlir::failed(frame_ty.setBody({}, false)))
            return bug_false("async body `{}`: frame body", type_str(closure_t));
        return true;
    }

    // The frame's slots: every alloca, then every value live across an await point.
    std::vector<mlir::Type> fields;
    std::vector<std::pair<L::AllocaOp, unsigned>> alloca_slot;
    for (auto a : allocas) {
        mlir::Type et = a.getElemType();
        int64_t n = -1;
        mlir::Attribute cv;
        if (auto* d = a.getArraySize().getDefiningOp(); d && d->hasTrait<mlir::OpTrait::ConstantLike>()) {
            llvm::SmallVector<mlir::OpFoldResult> folded;
            if (mlir::succeeded(d->fold({}, folded)) && folded.size() == 1)
                cv = mlir::dyn_cast_if_present<mlir::Attribute>(folded[0]);
        }
        if (auto ia = mlir::dyn_cast_or_null<mlir::IntegerAttr>(cv)) n = ia.getInt();
        if (n < 1) return bug_false("async body `{}`: an alloca of no constant count", type_str(closure_t));
        if (n != 1) et = L::LLVMArrayType::get(et, uint64_t(n));
        alloca_slot.emplace_back(a, unsigned(fields.size()));
        fields.push_back(et);
    }
    // Allocas leave the body before dominance is asked: their addresses become
    // frame slot addresses computed on entry.
    std::unordered_set<mlir::Operation*> alloca_ops;
    for (auto a : allocas) alloca_ops.insert(a.getOperation());

    mlir::DominanceInfo dom(fn);
    // A constant, or an address computed from the arguments alone (a capture's
    // field of `self`), is computed again where it is used instead of saved.
    auto rematerializable = [&](mlir::Operation* op) {
        if (!op || op->getNumRegions() != 0 || op->getNumResults() != 1) return false;
        if (op->hasTrait<mlir::OpTrait::ConstantLike>() || mlir::isa<L::AddressOfOp, L::ZeroOp, L::UndefOp,
                                                                     L::PoisonOp>(op))
            return op->getNumOperands() == 0;
        if (!mlir::isa<L::GEPOp>(op)) return false;
        for (auto o : op->getOperands()) {
            auto ba = mlir::dyn_cast<mlir::BlockArgument>(o);
            if (!ba || ba.getOwner() != entry) return false;
        }
        return true;
    };
    struct Spill { mlir::Value v; std::vector<mlir::OpOperand*> uses; unsigned slot = 0; };
    std::vector<Spill> spills;
    std::vector<std::pair<mlir::Operation*, mlir::OpOperand*>> remat;
    auto visit_value = [&](mlir::Value v) {
        Spill s{v, {}};
        for (auto& use : v.getUses()) {
            mlir::Operation* user = use.getOwner();
            if (dom.dominates(v, user)) continue;
            s.uses.push_back(&use);
        }
        if (s.uses.empty()) return;
        if (auto* d = v.getDefiningOp(); d && rematerializable(d)) {
            for (auto* u : s.uses) remat.emplace_back(d, u);
            return;
        }
        spills.push_back(std::move(s));
    };
    for (auto& blk : region) {
        if (&blk == entry) continue;
        for (auto a : blk.getArguments()) visit_value(a);
        for (auto& op : blk) {
            if (alloca_ops.count(&op)) continue;
            for (auto r : op.getResults()) visit_value(r);
        }
    }
    for (auto& s : spills) {
        s.slot = unsigned(fields.size());
        fields.push_back(s.v.getType());
    }
    if (mlir::failed(frame_ty.setBody(fields, false)))
        return bug_false("async body `{}`: frame body", type_str(closure_t));

    // The slot addresses, on entry (before the dispatch): they dominate the body.
    b.setInsertionPoint(entry->getTerminator());
    auto coro_ty = L::LLVMStructType::getLiteral(ctx, {env_ty, i32, frame_ty});
    mlir::Value frame_p = b.create<L::GEPOp>(loc, ptr, coro_ty, self, llvm::ArrayRef<L::GEPArg>{0, 2});
    std::vector<mlir::Value> slot_addr(fields.size());
    for (size_t i = 0; i < fields.size(); ++i)
        slot_addr[i] = b.create<L::GEPOp>(loc, ptr, frame_ty, frame_p,
                                          llvm::ArrayRef<L::GEPArg>{0, int32_t(i)});
    for (auto& [a, slot] : alloca_slot) {
        a.getResult().replaceAllUsesWith(slot_addr[slot]);
        a.erase();
    }
    for (auto& [d, use] : remat) {
        b.setInsertionPoint(use->getOwner());
        use->set(b.clone(*d)->getResult(mlir::cast<mlir::OpResult>(use->get()).getResultNumber()));
    }
    for (auto& s : spills) {
        if (auto* d = s.v.getDefiningOp()) b.setInsertionPointAfter(d);
        else b.setInsertionPointToStart(mlir::cast<mlir::BlockArgument>(s.v).getOwner());
        b.create<L::StoreOp>(loc, s.v, slot_addr[s.slot]);
        for (auto* u : s.uses) {
            b.setInsertionPoint(u->getOwner());
            u->set(b.create<L::LoadOp>(loc, s.v.getType(), slot_addr[s.slot]));
        }
    }
    return true;
}

} // namespace logos::compiler
