#pragma once
#include "array_bounds.hpp"
#include <llvm/IR/Instructions.h>
#include <llvm/Transforms/Utils/CallPromotionUtils.h>
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <vector>

namespace lang::detail {
using FiniteCalls=std::unordered_map<const Instruction*,std::vector<const Function*>>;
using CallbackArrays=std::unordered_map<const Function*,std::unordered_map<Reg,const Type*>>;
using ExternalCalls=std::unordered_set<const Function*>;
using CallbackIndices=std::unordered_map<const Function*,IndexDomains>;

// Every published fact must already be safe: an unvisited caller or
// callee contributes the entire domain, never an empty set. This lets
// both arguments and results propagate around cycles without assuming
// that the first path into a function is its only input.
inline CallbackIndices callback_indices(const auto& code,const CallbackArrays& tables,
                                        const FiniteCalls& known,const ExternalCalls& external) {
    if (tables.empty()) return {};
    struct Call { const Function* fn; const Instruction* site; };
    struct State {
        std::vector<Call> callers,calls;
        IndexDomains values;
        IndexDomain result;
        bool external{},needed{},queued{};
        unsigned visits{};
        IndexDomain get(Reg id) const {
            auto it=values.find(id);
            return it==values.end()?IndexDomain{}:it->second;
        }
    };
    using array_bounds::u64;
    std::unordered_map<const Function*,State> states;
    for (auto* f:code.discovered) {
        auto& state=states[f];
        if (external.contains(f) || std::none_of(f->parameters.begin(),f->parameters.end(),
                [](const Binding& p){return u64(p.type);})) state.external=true;
        const auto& reached=code.blocks.at(f->name);
        for (std::size_t b=0;b<f->blocks.size();++b) if (reached[b])
            for (const auto& inst:f->blocks[b].instructions) {
                auto link=[&](const Function* target) {
                    state.calls.push_back({target,&inst});
                    states[target].callers.push_back({f,&inst});
                };
                if (inst.op==Op::Call) link(code.definitions.at(inst.callee));
                else if (inst.op==Op::CallIndirect) {
                    if (auto it=known.find(&inst);it!=known.end())
                        for (auto* target:it->second) link(target);
                }
            }
    }
    // Follow arguments upstream and known UInt64 returns downstream.
    std::vector<const Function*> dependencies;
    for (auto* f:code.discovered) if (tables.contains(f)) dependencies.push_back(f);
    while (!dependencies.empty()) {
        auto* f=dependencies.back();
        dependencies.pop_back();
        auto& state=states.at(f);
        if (state.needed) continue;
        state.needed=true;
        if (!state.external)
            for (auto caller:state.callers) dependencies.push_back(caller.fn);
        for (auto callee:state.calls)
            if (u64(callee.fn->result)) dependencies.push_back(callee.fn);
    }
    std::deque<const Function*> pending;
    auto schedule=[&](const Function* f) {
        auto& state=states.at(f);
        // Keep the last conservative result on long dependency cycles.
        if (state.needed && !state.queued && state.visits<8) {
            state.queued=true;
            pending.push_back(f);
        }
    };
    for (auto* f:code.discovered) schedule(f);
    while (!pending.empty()) {
        auto* f=pending.front();
        pending.pop_front();
        auto& state=states.at(f);
        state.queued=false;
        ++state.visits;
        IndexDomains inputs;
        if (!state.external) for (auto [caller,site]:state.callers) {
            const auto& source=states.at(caller);
            // Indirect calls start with the callable. Hidden captures
            // are supplied by its environment, never by these operands.
            const auto offset=call_argument_offset(site->op);
            for (std::size_t j=0;j<f->visible_parameter_count();++j) {
                const auto& p=f->parameters[j];
                if (!u64(p.type)) continue;
                const auto d=source.get(site->operands.at(j+offset));
                auto [it,first]=inputs.emplace(p.id,d);
                if (!first) it->second=it->second.join(d);
            }
        }
        for (auto [target,site]:state.calls) {
            if (!u64(target->result)) continue;
            const auto& d=states.at(target).result;
            auto [it,first]=inputs.emplace(site->result.id,d);
            if (!first) it->second=it->second.join(d);
        }

        IndexDomains previous;
        previous.swap(state.values);
        proven_array_indices(*f,nullptr,&state.values,&inputs);
        for (auto [target,site]:state.calls) {
            if (states.at(target).external) continue;
            for (auto r:site->operands) {
                auto it=previous.find(r);
                const auto old=it==previous.end()?IndexDomain{}:it->second;
                if (old!=state.get(r)) { schedule(target);break; }
            }
        }
        if (!u64(f->result)) continue;
        std::optional<IndexDomain> result;
        const auto& reached=code.blocks.at(f->name);
        for (std::size_t i=0;i<f->blocks.size();++i) {
            const auto& exit=f->blocks[i].exit;
            if (!reached[i] || exit.kind!=ExitKind::Return) continue;
            const auto d=state.get(*exit.value);
            result=result?result->join(d):d;
        }
        if (result && *result!=state.result) {
            state.result=*result;
            for (auto caller:state.callers) schedule(caller.fn);
        }
    }
    CallbackIndices indices;
    for (const auto& [f,_]:tables) indices.emplace(f,std::move(states.at(f).values));
    return indices;
}

// A call site pays for exactly one target. Follow callable values through
// SSA joins, widening and parameters with complete caller sets. An
// unknown producer poisons the entire set, including across loop backedges.
inline FiniteCalls resolve_calls(const auto& code,const CallbackArrays& tables,
                                 const CallbackIndices& indices,const FiniteCalls& known,
                                 const ExternalCalls& open) {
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
            if (t.is_product() || t.is_sum() || t.is_distinct())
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
            } else if (t.is_product() || t.is_sum() || t.is_distinct()) {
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
    // Even an unknown caller cannot replace an immutable closure
    // environment. Only its explicit arguments have unknown origins.
    for (auto* fn:open)
        for (std::size_t j=0;j<fn->visible_parameter_count();++j) {
            const auto& p=fn->parameters[j];
            fields(p.type,[&](const Path& path) {
                work.emplace_back(Key{fn->name,p.id,path},nullptr);
            });
        }
    for (auto* f:code.discovered) {
        const auto& reached=code.blocks.at(f->name);
        const auto arrays=tables.find(f);
        auto index_of=[&](const Instruction& inst) {
            const auto& values=indices.at(f);
            auto it=values.find(inst.operands[1]);
            return it==values.end()?IndexDomain{}:it->second;
        };
        for (std::size_t i=0;i<f->blocks.size();++i) if (reached[i]) {
            const auto& block=f->blocks[i];
            for (const auto& inst:block.instructions) {
                auto pass=[&](const Function& target,std::size_t first,std::size_t count) {
                    for (std::size_t j=0;j<count;++j) {
                        const auto& p=target.parameters[first+j];
                        fields(p.type,[&](const Path& path) {
                            auto arg=inst.operands.at(j+call_argument_offset(inst.op));
                            flow[{f->name,arg,path}].users.push_back({target.name,p.id,path});
                        });
                    }
                };
                if (inst.op==Op::Call) {
                    const auto* target=code.definitions.at(inst.callee);
                    calls[&inst].push_back(target);
                    pass(*target,0,target->visible_parameter_count());
                } else if (inst.op==Op::CallIndirect) {
                    indirect.emplace_back(Key{f->name,inst.operands.front()},&inst);
                    if (auto it=known.find(&inst);it!=known.end())
                        for (auto* target:it->second) pass(*target,0,target->visible_parameter_count());
                } else if (inst.op==Op::ClosureCreate) {
                    // Trailing captures come from construction, not invocation.
                    const auto& target=*code.definitions.at(inst.callee);
                    pass(target,target.visible_parameter_count(),target.capture_count);
                }
                if (inst.op==Op::TryConstruct) {
                    // Only Ok carries the constructed struct or distinct
                    // value. Its payload starts at [Ok, value].
                    const auto& value=inst.result.type.type_arguments.front();
                    fields(value,[&](const Path& path) {
                        auto arg=inst.operands.at(path.front());
                        Key dest{f->name,inst.result.id,{0,0}};
                        dest.path.insert(dest.path.end(),path.begin(),path.end());
                        flow[{f->name,arg,Path(path.begin()+1,path.end())}].users.push_back(dest);
                    });
                    continue;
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
                        work.emplace_back(dest,target);
                    } else if (inst.op==Op::FunctionWiden)
                        flow[{f->name,inst.operands.front()}].users.push_back(dest);
                    else if (inst.op==Op::Call)
                        flow[{inst.callee,result,path}].users.push_back(dest);
                    else if (inst.op==Op::CallIndirect)
                        flow[{f->name,inst.operands.front()}].factory_results.push_back(dest);
                    else if (inst.op==Op::Array && !inst.index) {
                        // Each explicit operand supplies one element. The last
                        // bucket also covers the tail (all rows for nested
                        // arrays). Packed runs have no 1:1 operand mapping.
                        const auto slot=path.front();
                        const auto end=slot+1==buckets(inst.result.type)?inst.operands.size():slot+1;
                        const Path element(path.begin()+1,path.end());
                        for (auto i=slot;i<end;++i)
                            flow[{f->name,inst.operands[i],element}].users.push_back(dest);
                    } else if (inst.op==Op::ArrayFill) {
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
                    } else if (inst.op==Op::Project || inst.op==Op::VariantProject || inst.op==Op::UnwrapDistinct) {
                        Path source;
                        if (inst.op==Op::VariantProject) source.push_back(*inst.variant);
                        source.push_back(inst.op==Op::UnwrapDistinct?0:*inst.index);
                        source.insert(source.end(),path.begin(),path.end());
                        flow[{f->name,inst.operands.front(),source}].users.push_back(dest);
                    } else if (inst.op==Op::Tuple || inst.op==Op::Product ||
                               inst.op==Op::WrapDistinct || inst.op==Op::ReplaceField) {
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

inline FiniteCalls finite_calls(const auto& code) {
    CallbackArrays tables;
    ExternalCalls roots;
    // Equal signatures have equal parameter and result kinds even after
    // effect widening. Coarser matches can only inhibit an optimization.
    struct Group {
        std::vector<const Function*> targets;
        std::vector<const Instruction*> sites;
    };
    std::map<std::vector<TypeKind>,Group> groups;
    auto group=[&](const Type& callable)->Group& {
        std::vector<TypeKind> kinds;
        for (const auto& t:callable.elements) kinds.push_back(t.kind);
        return groups[kinds];
    };
    for (std::size_t i=0;i<code.discovered.size();++i) {
        auto* f=code.discovered[i];
        if (code.parents[i]==SIZE_MAX) roots.insert(f);
        const auto& reached=code.blocks.at(f->name);
        std::unordered_map<Reg,const Type*> callable;
        auto remember=[&](const Binding& p) {
            if (p.type.is_array() && p.type.contains_callable()) tables[f].emplace(p.id,&p.type);
            if (p.type.is_callable()) callable.emplace(p.id,&p.type);
        };
        for (const auto& p:f->parameters) remember(p);
        for (std::size_t j=0;j<f->blocks.size();++j) if (reached[j]) {
            const auto& b=f->blocks[j];
            for (const auto& p:b.parameters) remember(p);
            for (const auto& inst:b.instructions) {
                remember(inst.result);
                for (const auto& task:inst.task_callees) roots.insert(code.definitions.at(task));
                if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate)
                    group(inst.result.type).targets.push_back(code.definitions.at(inst.callee));
                if (inst.op==Op::CallIndirect)
                    group(*callable.at(inst.operands.front())).sites.push_back(&inst);
            }
        }
    }
    // Start with unrestricted indirect arguments and results. Each round
    // consumes only complete target sets from the preceding round.
    FiniteCalls known;
    for (unsigned round=0;round<8;++round) {
        auto open=roots;
        for (const auto& [_,g]:groups) {
            if (std::any_of(g.sites.begin(),g.sites.end(),[&](const auto* site) {
                    return !known.contains(site) || known.at(site).empty();
                })) open.insert(g.targets.begin(),g.targets.end());
        }
        auto indices=callback_indices(code,tables,known,open);
        auto calls=resolve_calls(code,tables,indices,known,open);
        if (groups.empty() || calls==known) return calls;
        if (round==0 && std::none_of(calls.begin(),calls.end(),[](const auto& entry) {
                const auto* site=entry.first;
                return site->op==Op::CallIndirect;
            })) return calls;
        known=std::move(calls);
    }
    return known;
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
