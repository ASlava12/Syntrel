#pragma once
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/CallPromotionUtils.h>
#include <unordered_set>
#include <vector>

namespace lang::detail {
// Before optimization a Syntrel callable is {code, site, environment}.
// Follow only field zero, including through joins and arguments of local
// functions whose entire caller set is visible. Any other producer keeps
// the original indirect call and runtime guard.
inline std::vector<llvm::Function*> finite_targets(llvm::CallInst& call) {
    std::vector<llvm::Value*> work{call.getCalledOperand()};
    std::unordered_set<llvm::Value*> seen;
    std::vector<llvm::Function*> targets;
    while (!work.empty()) {
        auto* value=work.back();
        work.pop_back();
        if (!seen.insert(value).second) continue;
        if (auto* fn=llvm::dyn_cast<llvm::Function>(value)) {
            if (!fn->hasLocalLinkage() || fn->isDeclaration() ||
                fn->getFunctionType()!=call.getFunctionType() ||
                fn->getCallingConv()!=call.getCallingConv() || !llvm::isLegalToPromote(call,fn))
                return {};
            targets.push_back(fn);
        } else if (auto* phi=llvm::dyn_cast<llvm::PHINode>(value)) {
            for (auto& incoming:phi->incoming_values()) work.push_back(incoming.get());
        } else if (auto* select=llvm::dyn_cast<llvm::SelectInst>(value)) {
            work.push_back(select->getFalseValue());
            work.push_back(select->getTrueValue());
        } else if (auto* extract=llvm::dyn_cast<llvm::ExtractValueInst>(value)) {
            if (extract->getNumIndices()!=1 || extract->getIndices()[0]!=0 ||
                !extract->getType()->isPointerTy()) return {};
            work.push_back(extract->getAggregateOperand());
        } else if (auto* insert=llvm::dyn_cast<llvm::InsertValueInst>(value)) {
            if (insert->getNumIndices()!=1) return {};
            work.push_back(insert->getIndices()[0]==0?insert->getInsertedValueOperand():
                                                      insert->getAggregateOperand());
        } else if (auto* constant=llvm::dyn_cast<llvm::ConstantStruct>(value)) {
            if (!constant->getNumOperands()) return {};
            work.push_back(constant->getOperand(0));
        } else if (auto* arg=llvm::dyn_cast<llvm::Argument>(value)) {
            auto* parent=arg->getParent();
            if (!parent->hasLocalLinkage() || parent->use_empty()) return {};
            for (auto& use:parent->uses()) {
                auto* caller=llvm::dyn_cast<llvm::CallInst>(use.getUser());
                if (!caller || !caller->isCallee(&use) || caller->getCalledFunction()!=parent)
                    return {};
                work.push_back(caller->getArgOperand(arg->getArgNo()));
            }
        } else return {};
    }
    return targets;
}

inline void promote_finite_calls(llvm::Module& module) {
    std::vector<llvm::CallInst*> sites;
    for (auto& fn:module) for (auto& block:fn) for (auto& inst:block)
        if (auto* call=llvm::dyn_cast<llvm::CallInst>(&inst))
            if (call->isIndirectCall() && !call->isInlineAsm() && !call->isMustTailCall())
                sites.push_back(call);
    for (auto* site:sites) {
        auto targets=finite_targets(*site);
        if (targets.empty()) continue;
        // The last target is exhaustive. Clone just the call, leaving
        // budget checks, error-site provenance and return handling shared.
        for (size_t i=0;i+1<targets.size();++i)
            llvm::promoteCallWithIfThenElse(*site,targets[i]);
        llvm::promoteCall(*site,targets.back());
    }
}
} // namespace lang::detail
