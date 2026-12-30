#pragma once
#include "lang/mir.hpp"
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/CallPromotionUtils.h>
#include <map>
#include <unordered_map>
#include <vector>

namespace lang::detail {
// A call site pays for exactly one target. Follow callable values through
// SSA joins, widening and parameters whose callers are all direct. An
// unknown producer poisons the entire set, including across loop backedges.
using FiniteCalls=std::unordered_map<const Instruction*,std::vector<const Function*>>;
inline FiniteCalls finite_calls(const auto& code) {
    using Key=std::pair<std::string_view,uint64_t>;
    constexpr uint64_t result=UINT64_MAX; // outside the Reg domain
    struct Flow {
        std::vector<Key> users;
        std::vector<Key> factory_results;
        std::map<std::string_view,const Function*> targets;
        bool unknown{};
    };
    std::map<Key,Flow> flow;
    std::vector<std::pair<Key,const Function*>> work;
    std::vector<std::pair<Key,const Instruction*>> indirect;
    FiniteCalls calls;
    auto external=[&](const Function& fn) {
        for (const auto& p:fn.parameters) if (p.type.is_callable())
            work.emplace_back(Key{fn.name,p.id},nullptr);
    };
    external(*code.discovered.front());
    for (auto* f:code.discovered) {
        const auto& reached=code.blocks.at(f->name);
        for (std::size_t i=0;i<f->blocks.size();++i) if (reached[i]) {
            const auto& block=f->blocks[i];
            for (const auto& inst:block.instructions) {
                for (const auto& task:inst.task_callees) external(*code.definitions.at(task));
                if (inst.op==Op::Call) {
                    const auto* target=code.definitions.at(inst.callee);
                    calls[&inst].push_back(target);
                    for (std::size_t j=0;j<target->parameters.size();++j) {
                        const auto& p=target->parameters[j];
                        if (p.type.is_callable())
                            flow[{f->name,inst.operands.at(j)}].users.emplace_back(target->name,p.id);
                    }
                } else if (inst.op==Op::CallIndirect) {
                    indirect.emplace_back(Key{f->name,inst.operands.front()},&inst);
                }
                if (!inst.result.type.is_callable()) continue;
                Key dest{f->name,inst.result.id};
                if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
                    const auto* target=code.definitions.at(inst.callee);
                    external(*target);
                    work.emplace_back(dest,target);
                } else if (inst.op==Op::FunctionWiden)
                    flow[{f->name,inst.operands.front()}].users.push_back(dest);
                else if (inst.op==Op::Call)
                    flow[{inst.callee,result}].users.push_back(dest);
                else if (inst.op==Op::CallIndirect)
                    flow[{f->name,inst.operands.front()}].factory_results.push_back(dest);
                else work.emplace_back(dest,nullptr);
            }
            // Only successful MIR returns carry a callable. Runtime errors
            // bypass the continuation, including its indirect call.
            if (f->result.is_callable() && block.exit.kind==ExitKind::Return)
                flow[{f->name,*block.exit.value}].users.emplace_back(f->name,result);
            for (const auto& edge:block.exit.edges) {
                const auto& params=f->blocks[edge.target].parameters;
                for (std::size_t j=0;j<params.size();++j) if (params[j].type.is_callable())
                    flow[{f->name,edge.arguments.at(j)}].users.emplace_back(f->name,params[j].id);
            }
        }
    }
    while (!work.empty()) {
        auto [key,target]=work.back();
        work.pop_back();
        auto& node=flow[key];
        if (node.unknown) continue;
        if (!target) node.unknown=true;
        else if (!node.targets.emplace(target->name,target).second) continue;
        for (auto user:node.users) work.emplace_back(user,target);
        // An indirect factory gains a return edge as each target becomes
        // known. Replay earlier facts as well as subscribing to future ones.
        for (auto dest:node.factory_results) {
            if (!target) {
                work.emplace_back(dest,nullptr);
                continue;
            }
            auto& returns=flow[{target->name,result}];
            returns.users.push_back(dest);
            if (returns.unknown) work.emplace_back(dest,nullptr);
            else for (auto [name,fn]:returns.targets) work.emplace_back(dest,fn);
        }
    }
    for (auto [key,site]:indirect) {
        const auto& node=flow[key];
        if (!node.unknown)
            for (auto [name,target]:node.targets) calls[site].push_back(target);
    }
    return calls;
}

// Promote only a fully verified set. The last target is exhaustive.
// Cloning just the call keeps guards, error sites and return handling shared.
inline void promote_finite_call(llvm::CallInst& site,const std::vector<const Function*>& targets,
                                const std::unordered_map<std::string,llvm::Function*>& functions) {
    if (targets.empty() || !site.isIndirectCall() || site.isMustTailCall()) return;
    for (auto* target:targets) {
        auto* fn=functions.at(target->name);
        if (!fn->hasLocalLinkage() || fn->isDeclaration() ||
            fn->getFunctionType()!=site.getFunctionType() ||
            fn->getCallingConv()!=site.getCallingConv() || !llvm::isLegalToPromote(site,fn))
            return;
    }
    for (size_t i=0;i+1<targets.size();++i)
        llvm::promoteCallWithIfThenElse(site,functions.at(targets[i]->name));
    llvm::promoteCall(site,functions.at(targets.back()->name));
}
} // namespace lang::detail
