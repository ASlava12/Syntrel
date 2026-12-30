#include "callback_effects.hpp"
#include "lang/mir.hpp"
#include "symbol_display.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace lang {
namespace {
constexpr std::array<std::pair<std::string_view,EffectMask>,4> vocabulary{{
    {"identity",effect_identity},{"mutate",effect_mutate},{"io",effect_io},{"suspend",effect_suspend}
}};
std::string effect_name(EffectMask bit) {
    for (auto [name,value]:vocabulary) if (bit==value) return std::string(name);
    return "<invalid effect>";
}
std::size_t slot(EffectMask bit) {
    return bit==effect_identity?0:bit==effect_mutate?1:bit==effect_io?2:3;
}
EffectMask first_effect(EffectMask mask) {
    for (auto [name,bit]:vocabulary) if (mask&bit) return bit;
    return 0;
}
EffectMask intrinsic_effects(Op op) {
    if (op==Op::TaskGroup) return effect_suspend;
    if (op==Op::ReadGroup) return effect_io|effect_suspend;
    if (op==Op::SharedCreate) return effect_identity;
    if (atomic_arity(op) || is_virt_io(op) || op==Op::Tcp || op==Op::TcpClient ||
        is_console_write(op) || is_stream(op) || is_file_read(op) || is_file_write(op) ||
        op==Op::Child || op==Op::ProcessCapture || op==Op::ProcessPipeline) return effect_io;
    return 0;
}
// Trace SSA values backwards from actual invocations only. The session
// uses these edges for lower bounds; cold inference also uses them to
// propagate permissions before rebuilding provisional callable types.
class InvokedReferences {
    struct Sources {
        std::unordered_map<Reg,const Instruction*> producers;
        std::unordered_map<Reg,std::vector<Reg>> incoming;
        std::unordered_map<Reg,std::size_t> parameters;
        std::vector<Reg> returns;
        std::vector<const Instruction*> invocations;
        std::vector<std::size_t> selectors;

        // A callback that takes other callbacks can choose which one to
        // invoke, just as a factory can choose which one to return.
        static bool selector(const Type& type) {
            if (!type.is_callable())
                return std::any_of(type.elements.begin(),type.elements.end(),selector);
            return std::any_of(type.elements.begin(),type.elements.end(),
                [](const Type& part){return part.contains_callable();});
        }

        bool carries_callback(Reg arg) const {
            return producers.contains(arg) || parameters.contains(arg) || incoming.contains(arg);
        }

        // A forwarding wrapper can return another callback without
        // supplying one of its own. Expand it only from a caller, or a
        // chain of such wrappers would rescan every suffix on cache replay.
        bool has_local_input() const {
            if (producers.empty() || invocations.empty()) return false;
            auto local=[&](Reg value){return producers.contains(value);};
            for (auto inst:invocations)
                if (std::any_of(inst->operands.begin(),inst->operands.end(),local)) return true;
            for (const auto& [reg,args]:incoming)
                if (std::any_of(args.begin(),args.end(),local)) return true;
            return false;
        }

        explicit Sources(const Function& function) {
            for (std::size_t i=0;i<function.parameters.size();++i) {
                if (function.parameters[i].type.contains_callable())
                    parameters.emplace(function.parameters[i].id,i);
                if (selector(function.parameters[i].type)) selectors.push_back(i);
            }
            for (const auto& block:function.blocks) {
                for (const auto& inst:block.instructions) {
                    if (inst.op==Op::CallIndirect || inst.op==Op::Call) invocations.push_back(&inst);
                    if (inst.result.type.contains_callable())
                        producers.emplace(inst.result.id,&inst);
                }
                if (block.exit.kind==ExitKind::Return && block.exit.value)
                    returns.push_back(*block.exit.value);
                for (const auto& edge:block.exit.edges) {
                    const auto& params=function.blocks[edge.target].parameters;
                    for (std::size_t i=0;i<params.size();++i)
                        if (params[i].type.contains_callable())
                            incoming[params[i].id].push_back(edge.arguments.at(i));
                }
            }
            // Definitions need not appear before uses in block order.
            std::erase_if(invocations,[&](const Instruction* inst) {
                return inst->op==Op::Call && std::none_of(inst->operands.begin(),inst->operands.end(),
                    [&](Reg arg){return carries_callback(arg);});
            });
        }
    };
    const Module& module;
    const std::unordered_map<std::string_view,std::size_t>& ids;
    std::unordered_map<std::size_t,Sources> indexed;
    const Sources* sources(std::size_t id) {
        return &indexed.try_emplace(id,module.functions[id]).first->second;
    }
    struct Use {
        Reg reg;
        const Span* site;
        std::size_t path,context;
        const Instruction* direct{};
    };
public:
    InvokedReferences(const Module& m,const std::unordered_map<std::string_view,std::size_t>& names)
        :module(m),ids(names) {}

    static bool starts_trace(const Instruction& inst) {
        return inst.op==Op::CallIndirect || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate ||
               (inst.op==Op::Call && inst.result.type.contains_callable());
    }

    void visit(std::size_t root,auto call,auto tick) {
        const auto* entry_sources=sources(root);
        if (!entry_sources->has_local_input()) return;
        std::vector<Use> work;
        using Origin=std::pair<std::size_t,Reg>;
        using Origins=std::vector<Origin>;
        struct Caller {
            std::size_t context;
            const Instruction* inst;
            const Span* site;
            std::size_t capture_context{};
            const Instruction* closure{};
            Origin argument(std::size_t index) const {
                // Hidden parameters follow visible ones. Captures belong
                // to the construction site, which can be in another function.
                if (closure && index>=closure->result.type.parameter_count())
                    return {capture_context,closure->operands.at(index-closure->result.type.parameter_count())};
                return {context,inst->operands.at(index+(inst->op==Op::CallIndirect?1u:0u))};
            }
        };
        struct Summary {
            const Sources* source;
            const Origins* origins{};
            std::vector<Caller> callers{};
            std::vector<std::pair<std::size_t,std::size_t>> arguments{};
        };
        std::deque<Summary> summaries{{entry_sources}};
        std::map<std::tuple<std::size_t,std::size_t,Origins>,std::size_t> results;
        // An indirect call is a step in the projection stack. Resolve its
        // operand first, then resume at the selected function's returns.
        std::unordered_map<std::size_t,Caller> factories;
        // Intern projection stacks: a table can fan out without copying
        // its field path, and two reads of one register may select
        // different siblings. Zero denotes the empty stack. A terminal
        // without callback arguments can share one path across all reads.
        using Field=std::pair<std::size_t,std::uint32_t>;
        std::map<Field,std::size_t> paths;
        constexpr std::size_t terminal=1;
        std::vector<Field> fields(terminal);
        auto push=[&](std::size_t path,std::uint32_t slot) {
            Field field{path,slot};
            auto [it,inserted]=paths.emplace(field,fields.size()+1);
            if (inserted) fields.push_back(field);
            return it->second;
        };
        // A terminal call requests execution, never the returned value.
        // Inner calls preserve the remaining projection instead.
        auto invoke=[&](std::size_t context,const Instruction& inst,const Span* site,std::size_t path) {
            if (inst.op==Op::Call) {
                // Path zero asks what the callee invokes. Its result may
                // also be traced independently, with a nonempty path.
                work.push_back({inst.result.id,site,0,context,&inst});
                return;
            }
            const auto& source=*summaries[context].source;
            if (!path && std::none_of(inst.operands.begin()+1,inst.operands.end(),[&](Reg arg) {
                return source.carries_callback(arg);
            })) {
                work.push_back({inst.operands.at(0),site,terminal,context});
                return;
            }
            fields.emplace_back(path,0);
            factories.emplace(fields.size(),Caller{context,&inst,site});
            work.push_back({inst.operands.at(0),site,fields.size(),context});
        };
        for (auto inst:summaries.front().source->invocations) invoke(0,*inst,&inst->span,0);
        std::set<std::tuple<std::size_t,Reg,std::size_t>> visited;
        while (!work.empty()) {
            auto [reg,site,path,context,direct]=work.back();
            work.pop_back();
            if (!visited.emplace(context,reg,path).second) continue;
            auto& summary=summaries[context];
            const auto& source=*summary.source;
            auto bind=[&](Caller caller,std::size_t parameter,std::size_t field) {
                if (!tick(caller.inst->span)) return false;
                auto [owner,operand]=caller.argument(parameter);
                work.push_back({operand,caller.site,field,owner});
                return true;
            };
            auto entry=source.producers.find(reg);
            if (!direct && entry==source.producers.end()) {
                if (auto args=source.incoming.find(reg);args!=source.incoming.end()) {
                    for (auto operand:args->second) {
                        if (!tick(*site)) return;
                        work.push_back({operand,site,path,context});
                    }
                } else if (context) {
                    if (auto arg=source.parameters.find(reg);arg!=source.parameters.end()) {
                        summary.arguments.emplace_back(arg->second,path);
                        for (auto caller:summary.callers)
                            if (!bind(caller,arg->second,path)) return;
                    }
                }
                continue;
            }
            const auto& inst=direct?*direct:*entry->second;
            auto follow=[&](Reg operand,std::size_t next) {
                if (!tick(inst.span)) return false;
                work.push_back({operand,site,next,context});
                return true;
            };
            if (inst.op==Op::CallIndirect) {
                if (!tick(inst.span)) return;
                invoke(context,inst,site,path);
            } else if (inst.op==Op::Call || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
                Caller caller{context,&inst,site};
                if (inst.op!=Op::Call) {
                    if (path!=terminal) caller=factories.at(path);
                    path=fields[path-1].first;
                    if (!path) {
                        call(inst.callee,*site);
                        // Terminal calls without callable arguments need
                        // only the normal edge, unless captures are present.
                        if (inst.op==Op::FunctionRef && caller.inst==&inst) continue;
                    }
                    if (inst.op==Op::ClosureCreate) {
                        caller.capture_context=context;
                        caller.closure=&inst;
                    }
                }
                auto id=ids.find(inst.callee);
                if (id==ids.end()) continue;
                auto target=sources(id->second);
                // Share a return summary only for the same selectors. A
                // forwarded selector keeps its original identity across
                // block parameters, branches and recursive calls.
                Origins origins;
                bool repeated=false;
                for (auto parameter:target->selectors) {
                    if (!tick(caller.inst->span)) return;
                    auto [owner,operand]=caller.argument(parameter);
                    const auto& parent=summaries[owner];
                    const auto& inputs=*parent.source;
                    for (auto steps=inputs.incoming.size();steps;--steps) {
                        auto incoming=inputs.incoming.find(operand);
                        if (incoming==inputs.incoming.end() || incoming->second.size()!=1) break;
                        if (!tick(caller.inst->span)) return;
                        operand=incoming->second.front();
                    }
                    auto formal=inputs.parameters.find(operand);
                    if (parent.origins && formal!=inputs.parameters.end()) {
                        auto pos=std::lower_bound(inputs.selectors.begin(),inputs.selectors.end(),formal->second);
                        origins.push_back(parent.origins->at(pos-inputs.selectors.begin()));
                    } else {
                        origins.emplace_back(owner,operand);
                        // Stop a locally rebuilt selector at the repeated
                        // producer. Its declared contract remains in force.
                        if (!owner) continue;
                        auto ancestor=parent.callers.front().context;
                        while (ancestor && summaries[ancestor].source!=parent.source) {
                            if (!tick(caller.inst->span)) return;
                            ancestor=summaries[ancestor].callers.front().context;
                        }
                        if (summaries[ancestor].source==parent.source) {
                            repeated=true;
                            break;
                        }
                    }
                }
                if (repeated) continue;
                auto key=std::make_tuple(id->second,path,std::move(origins));
                auto [it,first]=results.try_emplace(std::move(key),summaries.size());
                const auto next=it->second;
                if (first) {
                    summaries.push_back({target,&std::get<2>(it->first)});
                    if (!path) {
                        for (auto nested:target->invocations) {
                            if (!tick(nested->span)) return;
                            invoke(next,*nested,caller.site,0);
                        }
                    } else for (auto result:target->returns) {
                        if (!tick(caller.inst->span)) return;
                        work.push_back({result,caller.site,path,next});
                    }
                }
                auto& callee=summaries[next];
                callee.callers.push_back(caller);
                for (auto [parameter,field]:callee.arguments)
                    if (!bind(caller,parameter,field)) return;
            } else if (inst.op==Op::FunctionWiden || inst.op==Op::Index || inst.op==Op::ArrayFill) {
                if (!follow(inst.operands.at(0),path)) return;
            } else if ((inst.op==Op::Array || inst.op==Op::List) && !inst.index) {
                // A constant index still calls through the common element
                // contract, which must cover every explicit operand.
                for (auto operand:inst.operands) if (!follow(operand,path)) return;
            } else if (inst.op==Op::Project || inst.op==Op::UnwrapDistinct || inst.op==Op::VariantProject) {
                auto next=push(path,inst.op==Op::UnwrapDistinct?0:inst.index.value());
                if (inst.op==Op::VariantProject) next=push(next,inst.variant.value());
                if (!follow(inst.operands.at(0),next)) return;
            } else if (path) {
                if (inst.op==Op::MakeVariant || inst.op==Op::TryConstruct || inst.op==Op::GetIndex) {
                    // A payload field is meaningful only under its own tag.
                    // get and try_create synthesize Some(value) and Ok(value).
                    auto [payload,tag]=fields[path-1];
                    const auto active=inst.op==Op::MakeVariant?inst.index.value():
                                      inst.op==Op::GetIndex?1u:0u;
                    if (!payload || tag!=active) continue;
                    auto [tail,index]=fields[payload-1];
                    if (inst.op==Op::MakeVariant) {
                        if (!follow(inst.operands.at(index),tail)) return;
                        continue;
                    }
                    if (index!=0) continue;
                    if (inst.op==Op::GetIndex) {
                        if (!follow(inst.operands.at(0),tail)) return;
                        continue;
                    }
                    // The successful value is itself a product or distinct type.
                    if (!tail) continue;
                    path=tail;
                }
                auto [rest,slot]=fields[path-1];
                if (inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::WrapDistinct ||
                    inst.op==Op::TryConstruct) {
                    if (!follow(inst.operands.at(slot),rest)) return;
                } else if (inst.op==Op::ReplaceField) {
                    const bool updated=slot==inst.index.value();
                    if (!follow(inst.operands.at(updated?1:0),updated?rest:path)) return;
                }
            }
        }
    }
};
struct Cause {
    const Span* span;
    std::optional<std::size_t> callee;
    bool advertised{};
    bool indirect{};
};
struct ReverseEdge {std::size_t caller; const Span* span;};
struct Node {
    std::array<std::optional<Cause>,4> causes;
    std::vector<ReverseEdge> callers;
};
}
std::optional<EffectMask> effect_named(std::string_view name) {
    for (auto [label,bit]:vocabulary) if (name==label) return bit;
    return {};
}
std::string effects_str(EffectMask mask) {
    std::string out="[";
    for (auto [name,bit]:vocabulary) if (mask&bit) {
        if (out.size()>1) out+=", ";
        out+=name;
    }
    return out+"]";
}
// Prove the continued presence of ambient bits without trusting any
// cached callable type. Only actual operations seed this worklist.
// Unsupported producers give no evidence and force normal inference
// whenever a cached bit cannot be justified.
std::vector<EffectMask> detail::grounded_effects(const Module& module,std::size_t remaining) {
    const auto& functions=module.functions;
    std::unordered_map<std::string_view,std::size_t> ids;
    for (std::size_t i=0;i<functions.size();++i) ids.emplace(functions[i].name,i);
    InvokedReferences invoked(module,ids);
    std::vector<std::vector<std::size_t>> callers(functions.size());
    std::vector<EffectMask> masks(functions.size());
    std::vector<std::size_t> pending;
    for (std::size_t i=0;i<functions.size();++i) {
        auto call=[&](std::string_view name) {
            if (auto found=ids.find(name);found!=ids.end()) callers[found->second].push_back(i);
        };
        bool trace=false;
        for (const auto& block:functions[i].blocks) for (const auto& inst:block.instructions) {
            masks[i]|=intrinsic_effects(inst.op);
            for (const auto& task:inst.task_callees) call(task);
            if (inst.op==Op::Call) call(inst.callee);
            trace|=InvokedReferences::starts_trace(inst);
        }
        // An incomplete lower bound is safe: the session rechecks any
        // permission without a witness. Never expand paths indefinitely.
        if (remaining && trace) invoked.visit(i,[&](const auto& name,const Span&){call(name);},[&](const Span&) {
            if (!remaining) return false;
            --remaining;
            return true;
        });
        if (masks[i]) pending.push_back(i);
    }
    while (!pending.empty()) {
        auto target=pending.back();
        pending.pop_back();
        for (auto caller:callers[target]) if (masks[target]&~masks[caller]) {
            masks[caller]|=masks[target];
            pending.push_back(caller);
        }
    }
    return masks;
}

// Run after ordinary MIR verification. The graph is re-built for every
// module (including cache hits); cached summaries are never trusted.
// One event per ambient bit per function, one traversal per reverse edge
// per bit: no recursive SCC traversal or rescan to convergence.
void verify_effects(Module& module,std::size_t work_limit) {
    const auto limit=std::min<std::size_t>(work_limit,10000000);
    std::size_t work=0;
    auto tick=[&](const Span& span) {
        if (work==limit) throw Diagnostic("E_LIMIT","effect analysis work budget exhausted",span);
        ++work;
    };
    auto& functions=module.functions;
    std::unordered_map<std::string_view,std::size_t> ids;
    std::vector<Node> nodes;
    nodes.reserve(std::min(limit,functions.size()));
    for (std::size_t i=0;i<functions.size();++i) {
        auto& f=functions[i];
        tick(f.span);
        f.inferred_effects=0;
        ids.emplace(f.name,i);
        nodes.emplace_back();
        if (f.effect_upper && (*f.effect_upper&~effect_all))
            throw Diagnostic("E_MIR","unknown declared effect bit",f.span);
    }
    auto find=[&](std::string_view name,const Span& span) {
        auto it=ids.find(name);
        if (it==ids.end()) throw Diagnostic("E_MIR","effect evidence refers to unknown function '"+std::string(name)+"'",span);
        return it->second;
    };
    std::deque<std::pair<std::size_t,EffectMask>> pending;
    auto add=[&](std::size_t fn,EffectMask bit,Cause cause) {
        auto& mask=functions[fn].inferred_effects;
        if (mask&bit) return;
        mask|=bit;
        nodes[fn].causes[slot(bit)]=std::move(cause);
        if (bit&effect_ambient) pending.emplace_back(fn,bit);
    };
    struct RefCheck {std::size_t target;const Instruction* inst;};
    std::vector<RefCheck> references;
    InvokedReferences invoked(module,ids);
    for (std::size_t i=0;i<functions.size();++i) {
        const auto& f=functions[i];
        std::unordered_map<Reg,EffectMask> callables;
        bool trace=false;
        const bool refining=std::any_of(f.reference_effects.begin(),f.reference_effects.end(),
            [](const auto& ref){return ref.infer_callback;});
        auto register_callable=[&](const Binding& binding) {
            if (binding.type.is_callable()) callables.emplace(binding.id,binding.type.callable_effects);
        };
        for (const auto& p:f.parameters) register_callable(p);
        if (std::any_of(f.inout_parameters.begin(),f.inout_parameters.end(),[](bool p){return p;}))
            add(i,effect_mutate,{&f.span,{},false});
        for (const auto& block:f.blocks) {
            tick(block.exit.span);
            for (const auto& p:block.parameters) register_callable(p);
            for (const auto& inst:block.instructions) {
                tick(inst.span);
                register_callable(inst.result);
                if (auto mask=intrinsic_effects(inst.op))
                    for (auto [name,bit]:vocabulary) if (mask&bit)
                        add(i,bit,{&inst.span,{},false});
                if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) references.push_back({find(inst.callee,inst.span),&inst});
                if (refining) trace|=InvokedReferences::starts_trace(inst);
                if (inst.op==Op::CallIndirect) {
                    // Always enforce the callable contract, including
                    // declared bounds and unresolved producers.
                    auto mask=callables.at(inst.operands[0])&effect_ambient;
                    for (auto [name,bit]:vocabulary) if (mask&bit)
                        add(i,bit,{&inst.span,{},false,true});
                }
                auto depend=[&](const std::string& name) {
                    auto callee=find(name,inst.span);
                    const auto& target=functions[callee];
                    if (target.effect_upper) {
                        for (auto [label,bit]:vocabulary) if (*target.effect_upper&bit&effect_ambient)
                            add(i,bit,{&inst.span,callee,true});
                    } else nodes[callee].callers.push_back({i,&inst.span});
                };
                if (inst.op==Op::Call) depend(inst.callee);
                for (const auto& task:inst.task_callees) {
                    tick(inst.span);
                    depend(task);
                }
            }
        }
        if (refining && trace) invoked.visit(i,[&](const auto& name,const Span& site) {
            auto target=find(name,site);
            if (!functions[target].effect_upper) nodes[target].callers.push_back({i,&site});
        },[&](const Span& site){tick(site);return true;});
    }
    while (!pending.empty()) {
        auto [callee,bit]=pending.front();pending.pop_front();
        for (const auto& edge:nodes[callee].callers) {
            tick(*edge.span);
            add(edge.caller,bit,{edge.span,callee,false});
        }
    }
    // Collect every missing ambient permission in one pass. Explicit
    // callable contracts never participate in refinement.
    std::optional<detail::RefineCallbacks> retry;
    for (const auto& fn:functions) for (const auto& ref:fn.reference_effects) {
        if (!ref.infer_callback) continue;
        tick(ref.span);
        const auto mask=functions[find(ref.function,ref.span)].published_effects()&effect_ambient;
        if (mask&~ref.upper) {
            if (!retry) retry.emplace(ref.span,limit);
            retry->bounds[ref.function]|=mask;
        }
    }
    if (retry) {
        retry->work=work;
        throw std::move(*retry);
    }
    auto witness=[&](std::size_t fn,EffectMask bit,bool advertised=false) {
        std::vector<RelatedSpan> related;
        // The predecessor was recorded only on the first discovery. In
        // recursive graphs this forms a finite chain to an allocation or
        // a published upper bound. Bound diagnostic size independently.
        for (unsigned n=0;n<16;++n) {
            const auto& f=functions[fn];
            if (advertised && f.effect_upper && (*f.effect_upper&bit)) {
                related.push_back({"published upper bound of '"+f.name+"' allows "+effect_name(bit),
                    f.effect_span.file.empty()?f.span:f.effect_span});
                break;
            }
            const auto& cause=nodes[fn].causes[slot(bit)];
            if (!cause) break;
            if (!cause->callee) {
                related.push_back({cause->indirect?"indirect call contract allows "+effect_name(bit):
                    bit==effect_mutate?"caller-visible inout permission declared here":bit==effect_io?"I/O performed here":bit==effect_suspend?"task group waits here":"fresh identity created here",*cause->span});
                break;
            }
            const auto& name=functions[*cause->callee].name;
            related.push_back({name.starts_with("<lambda:")?"lambda called here":
                "call to '"+display_symbol(name)+"'",*cause->span});
            fn=*cause->callee;advertised=cause->advertised;
        }
        return related;
    };
    for (std::size_t i=0;i<functions.size();++i) {
        const auto& f=functions[i];
        if (f.effect_upper) {
            auto excess=static_cast<EffectMask>(f.inferred_effects&~*f.effect_upper);
            if (auto bit=first_effect(excess)) {
                auto subject="function '"+f.name+"' declares effects "+effects_str(*f.effect_upper);
                constexpr std::string_view prefix="<constant ";
                if (f.name.starts_with(prefix) && f.name.ends_with('>'))
                    subject="constant '"+display_symbol(f.name.substr(prefix.size(),f.name.size()-prefix.size()-1))+
                        "' requires a pure expression";
                else if (f.name.starts_with("<default:"))
                    subject="default for field '"+f.name.substr(9,f.name.find('>')-9)+"' requires effects []";
                throw Diagnostic("E_EFFECT",subject+" but may have effect '"+effect_name(bit)+"'",
                    f.effect_span.file.empty()?f.span:f.effect_span,witness(i,bit));
            }
        }
        for (const auto& call:f.contract_effect_calls) {
            tick(call.span);
            auto callee=find(call.function,call.span);
            auto bit=first_effect(functions[callee].published_effects()&effect_ambient);
            if (bit) throw Diagnostic("E_EFFECT","requires/ensures cannot call '"+call.function+
                "' with effect '"+effect_name(bit)+"'",call.span,witness(callee,bit,true));
        }
    }
    auto check_reference=[&](std::size_t target,EffectMask bound,const Span& span) {
        tick(span);
        if (bound&~effect_all) throw Diagnostic("E_MIR","unknown callable reference effect bit",span);
        const auto& f=functions[target];
        if (auto bit=first_effect(f.published_effects()&~bound))
            throw Diagnostic("E_EFFECT","function '"+f.name+"' cannot form a callable with effects "+effects_str(bound)+
                ": may have '"+effect_name(bit)+"'",span,witness(target,bit,true));
    };
    for (const auto& reference:references)
        check_reference(reference.target,reference.inst->result.type.callable_effects,reference.inst->span);
    for (const auto& function:functions) for (const auto& reference:function.reference_effects)
        check_reference(find(reference.function,reference.span),reference.upper,reference.span);
    for (const auto& requirement:module.effect_requirements) {
        tick(requirement.span);
        if (requirement.upper&~effect_all) throw Diagnostic("E_MIR","unknown interface effect bound bit",requirement.span);
        auto callee=find(requirement.function,requirement.span);
        const auto& f=functions[callee];
        auto bit=first_effect(f.published_effects()&~requirement.upper);
        if (bit) throw Diagnostic("E_EFFECT","method '"+requirement.function+"' does not satisfy interface effect bound "+
            effects_str(requirement.upper)+": may have '"+effect_name(bit)+"'",requirement.span,witness(callee,bit,true));
    }
}
} // namespace lang
