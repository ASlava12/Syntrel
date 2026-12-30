#include "callback_effects.hpp"
#include "lang/mir.hpp"
#include "symbol_display.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <unordered_map>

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
    for (std::size_t i=0;i<functions.size();++i) {
        const auto& f=functions[i];
        std::unordered_map<Reg,EffectMask> callables;
        std::unordered_map<Reg,std::size_t> named;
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
                if (inst.op==Op::TaskGroup) add(i,effect_suspend,{&inst.span,{},false});
                if (inst.op==Op::ReadGroup) {
                    add(i,effect_io,{&inst.span,{},false});
                    add(i,effect_suspend,{&inst.span,{},false});
                }
                if (atomic_arity(inst.op) || is_virt_io(inst.op) || inst.op==Op::Tcp || inst.op==Op::TcpClient || is_console_write(inst.op) || is_stream(inst.op) || is_file_read(inst.op) || is_file_write(inst.op) || inst.op==Op::ProcessCapture || inst.op==Op::ProcessPipeline) add(i,effect_io,{&inst.span,{},false});
                if (inst.op==Op::SharedCreate) add(i,effect_identity,{&inst.span,{},false});
                if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) references.push_back({find(inst.callee,inst.span),&inst});
                // Propagate along directly invoked function references in
                // the same worklist as ordinary calls. Taking a reference
                // alone has no effect. Keep the callable contract as well.
                if (refining && inst.op==Op::FunctionRef)
                    named.emplace(inst.result.id,references.back().target);
                if (inst.op==Op::CallIndirect) {
                    auto known=named.find(inst.operands[0]);
                    if (known!=named.end() && !functions[known->second].effect_upper)
                        nodes[known->second].callers.push_back({i,&inst.span});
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
