#pragma once
#include "array_bounds.hpp"
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/CallPromotionUtils.h>
#include <map>
#include <unordered_map>
#include <vector>

namespace lang::detail {
using CallbackArrays=std::unordered_map<const Function*,std::unordered_map<Reg,const Type*>>;
using IndexInputs=std::unordered_map<const Function*,IndexDomains>;

// Solve numeric arguments before resolving any callback. Only direct
// callers can narrow an input. An entry, task, or address-taken function
// can also receive arbitrary arguments, including through a closure.
inline IndexInputs callback_index_inputs(const auto& code,const CallbackArrays& tables) {
    if (tables.empty()) return {};
    struct Call { const Function* target; const Instruction* site; };
    struct State {
        std::vector<const Function*> callers;
        std::vector<Call> calls;
        bool external{},needed{},queued{};
        unsigned visits{};
    };
    std::unordered_map<const Function*,State> states;
    for (std::size_t i=0;i<code.discovered.size();++i) {
        auto* f=code.discovered[i];
        auto& state=states[f];
        if (code.parents[i]==SIZE_MAX) state.external=true;
        const auto& reached=code.blocks.at(f->name);
        for (std::size_t b=0;b<f->blocks.size();++b) if (reached[b])
            for (const auto& inst:f->blocks[b].instructions) {
                for (const auto& task:inst.task_callees) states[code.definitions.at(task)].external=true;
                if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate)
                    states[code.definitions.at(inst.callee)].external=true;
                if (inst.op!=Op::Call) continue;
                auto* target=code.definitions.at(inst.callee);
                state.calls.push_back({target,&inst});
                states[target].callers.push_back(f);
            }
    }
    // Restrict the extra MIR passes to ancestors of a callback table.
    std::vector<const Function*> ancestors;
    for (auto* f:code.discovered) if (tables.contains(f)) ancestors.push_back(f);
    std::deque<const Function*> pending;
    while (!ancestors.empty()) {
        auto* f=ancestors.back();
        ancestors.pop_back();
        auto& state=states.at(f);
        if (state.needed) continue;
        state.needed=true;
        if (state.external || std::none_of(f->parameters.begin(),f->parameters.end(),
                [](const Binding& p){return array_bounds::u64(p.type);})) {
            state.external=true;
            state.queued=true;
            pending.push_back(f);
        } else ancestors.insert(ancestors.end(),state.callers.begin(),state.callers.end());
    }
    IndexInputs inputs;
    while (!pending.empty()) {
        auto* f=pending.front();
        pending.pop_front();
        auto& state=states.at(f);
        state.queued=false;
        // A recursive call can grow an interval indefinitely. After
        // widening, propagate unrestricted parameters one last time.
        if (++state.visits==8) {
            state.external=true;
            inputs.erase(f);
        }
        IndexDomains values;
        bool analyzed=false;
        for (const auto& [target,site]:state.calls) {
            auto& next=states.at(target);
            if (!next.needed || next.external) continue;
            if (!analyzed) {
                proven_array_indices(*f,nullptr,&values,state.external?nullptr:&inputs.at(f));
                analyzed=true;
            }
            auto& args=inputs[target];
            bool changed=false;
            for (std::size_t j=0;j<target->parameters.size();++j) {
                const auto& p=target->parameters[j];
                if (!array_bounds::u64(p.type)) continue;
                auto source=values.find(site->operands.at(j));
                const auto d=source==values.end()?IndexDomain{}:source->second;
                auto [it,first]=args.emplace(p.id,d);
                const auto joined=it->second.join(d);
                if (first || joined!=it->second) changed=true;
                it->second=joined;
            }
            if (changed && !next.queued) {
                next.queued=true;
                pending.push_back(target);
            }
        }
    }
    return inputs;
}

// A call site pays for exactly one target. Follow callable values through
// SSA joins, widening and parameters whose callers are all direct. An
// unknown producer poisons the entire set, including across loop backedges.
using FiniteCalls=std::unordered_map<const Instruction*,std::vector<const Function*>>;
inline FiniteCalls finite_calls(const auto& code) {
    using Path=std::vector<std::size_t>;
    struct Key {
        std::string_view name;
        uint64_t reg;
        Path path{};
        auto operator<=>(const Key&) const = default;
    };
    // A bounded partition independent of the access site keeps paths
    // consistent across calls. Only innermost arrays expand, so nested
    // dimensions never multiply. The final bucket includes the tail.
    auto buckets=[](const Type& array)->std::size_t {
        auto nested=[](auto& self,const Type& t)->bool {
            if (t.is_array()) return true;
            if (t.is_product() || t.is_sum())
                for (const auto& child:t.elements) if (self(self,child)) return true;
            return false;
        };
        if (!array.extent) return 0;
        if (nested(nested,array.elements.front())) return 1;
        return std::min<std::size_t>(array.extent,32);
    };
    // Sum elements are payload tuples. The tag precedes the field index
    // even when different variants share the same physical storage.
    // Stop at a callable, before its signature.
    auto fields=[&](const Type& type,auto visit) {
        Path path;
        auto walk=[&](auto& self,const Type& t)->void {
            if (t.is_callable()) visit(path);
            else if (t.is_array() && t.elements.front().contains_callable()) {
                const auto count=buckets(t);
                for (std::size_t i=0;i<count;++i) {
                    path.push_back(i);
                    self(self,t.elements.front());
                    path.pop_back();
                }
            } else if (t.is_product() || t.is_sum()) {
                for (std::size_t i=0;i<t.elements.size();++i) {
                    path.push_back(i);
                    self(self,t.elements[i]);
                    path.pop_back();
                }
            }
        };
        walk(walk,type);
    };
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
        for (const auto& p:fn.parameters) fields(p.type,[&](const Path& path) {
            work.emplace_back(Key{fn.name,p.id,path},nullptr);
        });
    };
    CallbackArrays tables;
    for (std::size_t i=0;i<code.discovered.size();++i) {
        auto* f=code.discovered[i];
        if (code.parents[i]==SIZE_MAX) external(*f);
        auto remember=[&](const Binding& p) {
            if (p.type.is_array() && p.type.contains_callable()) tables[f].emplace(p.id,&p.type);
        };
        for (const auto& p:f->parameters) remember(p);
        for (const auto& b:f->blocks) {
            for (const auto& p:b.parameters) remember(p);
            for (const auto& inst:b.instructions) remember(inst.result);
        }
    }
    const auto inputs=callback_index_inputs(code,tables);
    for (auto* f:code.discovered) {
        const auto& reached=code.blocks.at(f->name);
        IndexDomains indices;
        const auto arrays=tables.find(f);
        if (arrays!=tables.end())
            proven_array_indices(*f,nullptr,&indices,inputs.contains(f)?&inputs.at(f):nullptr);
        auto index_of=[&](const Instruction& inst) {
            auto it=indices.find(inst.operands[1]);
            return it==indices.end()?IndexDomain{}:it->second;
        };
        for (std::size_t i=0;i<f->blocks.size();++i) if (reached[i]) {
            const auto& block=f->blocks[i];
            for (const auto& inst:block.instructions) {
                for (const auto& task:inst.task_callees) external(*code.definitions.at(task));
                if (inst.op==Op::Call) {
                    const auto* target=code.definitions.at(inst.callee);
                    calls[&inst].push_back(target);
                    for (std::size_t j=0;j<target->parameters.size();++j) {
                        const auto& p=target->parameters[j];
                        fields(p.type,[&](const Path& path) {
                            flow[{f->name,inst.operands.at(j),path}].users.push_back({target->name,p.id,path});
                        });
                    }
                } else if (inst.op==Op::CallIndirect) {
                    indirect.emplace_back(Key{f->name,inst.operands.front()},&inst);
                }
                if (inst.op==Op::MakeVariant) {
                    // Only the active payload supplies values. An absent
                    // variant (e.g. None) is not an unknown producer.
                    const auto tag=*inst.index;
                    fields(inst.result.type.elements.at(tag),[&](const Path& path) {
                        auto arg=inst.operands.at(path.front());
                        Key dest{f->name,inst.result.id,{tag}};
                        dest.path.insert(dest.path.end(),path.begin(),path.end());
                        flow[{f->name,arg,Path(path.begin()+1,path.end())}].users.push_back(dest);
                    });
                    continue;
                }
                fields(inst.result.type,[&](const Path& path) {
                    Key dest{f->name,inst.result.id,path};
                    if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
                        const auto* target=code.definitions.at(inst.callee);
                        external(*target);
                        work.emplace_back(dest,target);
                    } else if (inst.op==Op::FunctionWiden)
                        flow[{f->name,inst.operands.front()}].users.push_back(dest);
                    else if (inst.op==Op::Call)
                        flow[{inst.callee,result,path}].users.push_back(dest);
                    else if (inst.op==Op::CallIndirect)
                        flow[{f->name,inst.operands.front()}].factory_results.push_back(dest);
                    else if (inst.op==Op::ArrayFill) {
                        flow[{f->name,inst.operands[0],Path(path.begin()+1,path.end())}].users.push_back(dest);
                    } else if (inst.op==Op::ReplaceIndex && inst.result.type.is_array()) {
                        const auto& array=inst.result.type;
                        const auto index=index_of(inst);
                        const auto count=buckets(array);
                        const auto slot=path.front();
                        const bool grouped=slot==count-1 && count<array.extent;
                        const bool matches=index.includes(slot,grouped);
                        // Kill the previous value only for a definite write
                        // to a bucket representing exactly one element.
                        if (!index.exact() || !matches || grouped)
                            flow[{f->name,inst.operands[0],path}].users.push_back(dest);
                        if (matches)
                            flow[{f->name,inst.operands[2],Path(path.begin()+1,path.end())}].users.push_back(dest);
                    } else if ((inst.op==Op::Index || inst.op==Op::GetIndex) &&
                               arrays!=tables.end() && arrays->second.contains(inst.operands[0])) {
                        const auto& array=*arrays->second.at(inst.operands[0]);
                        const auto count=buckets(array);
                        if (!count) return; // trapping access or None
                        // GetIndex wraps the element in Some(value).
                        Path source{0};
                        source.insert(source.end(),path.begin()+(inst.op==Op::GetIndex?2:0),path.end());
                        const auto index=index_of(inst);
                        for (std::size_t slot=0;slot<count;++slot) {
                            if (!index.includes(slot,slot==count-1 && count<array.extent)) continue;
                            source.front()=slot;
                            flow[{f->name,inst.operands[0],source}].users.push_back(dest);
                        }
                    } else if (inst.op==Op::Project || inst.op==Op::VariantProject) {
                        Path source;
                        if (inst.op==Op::VariantProject) source.push_back(*inst.variant);
                        source.push_back(*inst.index);
                        source.insert(source.end(),path.begin(),path.end());
                        flow[{f->name,inst.operands.front(),source}].users.push_back(dest);
                    } else if (inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::ReplaceField) {
                        // Replacement creates a new SSA value. Its siblings
                        // still come from the old value at the same path.
                        if (inst.op==Op::ReplaceField && path.front()!=*inst.index)
                            flow[{f->name,inst.operands.front(),path}].users.push_back(dest);
                        else {
                            auto arg=inst.operands.at(inst.op==Op::ReplaceField?1:path.front());
                            flow[{f->name,arg,Path(path.begin()+1,path.end())}].users.push_back(dest);
                        }
                    } else work.emplace_back(dest,nullptr);
                });
            }
            // Only successful MIR returns carry a callable. Runtime errors
            // bypass the continuation, including its indirect call.
            if (block.exit.kind==ExitKind::Return)
                fields(f->result,[&](const Path& path) {
                    flow[{f->name,*block.exit.value,path}].users.push_back({f->name,result,path});
                });
            for (const auto& edge:block.exit.edges) {
                const auto& params=f->blocks[edge.target].parameters;
                for (std::size_t j=0;j<params.size();++j)
                    fields(params[j].type,[&](const Path& path) {
                        flow[{f->name,edge.arguments.at(j),path}].users.push_back({f->name,params[j].id,path});
                    });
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
            auto& returns=flow[{target->name,result,dest.path}];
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
