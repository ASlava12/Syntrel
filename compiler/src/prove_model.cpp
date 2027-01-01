#include "prove_model.hpp"
#include <llvm/ADT/Hashing.h>
#include <llvm/Support/JSON.h>
#include <iostream>
#include <random>
#include <unordered_set>

namespace lang {
namespace {
// The state type is fixed. A hash only selects a bucket. Representation
// equality retains distinct float bit patterns, including signed zero.
struct StateHash {
    std::size_t operator()(const Value& value) const {
        auto key=llvm::hash_combine(value.bits,llvm::StringRef(value.data.bytes()));
        for (const auto& item:value.items()) key=llvm::hash_combine(key,(*this)(item));
        return key;
    }
};
struct Visit {
    const Value* state;
    std::size_t parent,depth,choice;
    std::string action;
};
void trace(const std::vector<Visit>& visits,std::size_t index) {
    std::vector<std::size_t> path;
    for (;index;index=visits[index].parent) path.push_back(index);
    std::cout<<"choices: [";
    for (auto it=path.rbegin();it!=path.rend();++it)
        std::cout<<(it==path.rbegin()?"":", ")<<visits[*it].choice;
    std::cout<<"]\n";
    for (auto it=path.rbegin();it!=path.rend();++it) {
        const auto& step=visits[*it];
        std::string label;
        llvm::raw_string_ostream(label)<<llvm::json::Value(step.action);
        std::cout<<"  "<<step.depth<<". ["<<step.choice<<"] "<<label<<'\n';
    }
}
}
int prove_model(const VerifiedModule& module,const SourceProject& project,std::string_view name,
                const ModelOptions& options,const std::function<void(const Diagnostic&)>& report) {
    const auto& initial=module.function(project.name_for_command(name));
    const auto& check=module.function(project.name_for_command(std::string(name)+"_check"));
    const auto& state=initial.result;
    if (!initial.parameters.empty() || state.contains_callable() || state.contains_shared())
        throw Diagnostic("E_MODEL","expected a parameterless initializer with plain value state",initial.span);
    if ((initial.inferred_effects|check.inferred_effects)&effect_ambient)
        throw Diagnostic("E_MODEL","model requires pure functions without ambient effects",check.span);
    const auto& node=check.result;
    if ((!check.inout_parameters.empty() && check.inout_parameters.front()) ||
        check.parameters.size()!=1 || check.parameters.front().type!=state ||
        node.nominal!="std::verify::Node" || node.type_arguments.size()!=1 || node.type_arguments[0]!=state ||
        node.elements.size()!=2 || node.elements[0]!=Type::boolean() || !node.elements[1].is_list())
        throw Diagnostic("E_MODEL","expected "+std::string(name)+"_check(state: "+state.str()+") -> std.verify.Node["+state.str()+"], got "+node.str(),check.span);

    std::unordered_set<Value,StateHash> seen;
    std::vector<Visit> visits;
    std::minstd_rand random(1);
    const auto limit=options.states.value_or(10000);
    bool depth_cut=false,state_cut=false;
    std::size_t edges=0,current=0;
    auto unknown=[&](std::string reason) {
        std::cout<<"unknown: "<<reason<<" (states: "<<seen.size()<<")\n";
        return 2;
    };
    // Aggregate packed state and trace payload, in addition to the interpreter's
    // per-call limits. A cutoff must never count as a proof.
    std::size_t remaining=64U*1024*1024;
    try {
        auto start=seen.emplace(interpret(module,initial.name)).first;
        auto initial_size=start->resources().wire_bytes;
        if (initial_size>remaining) return unknown("history budget exhausted");
        remaining-=initial_size;
        visits.push_back({&*start,0,0,0,{}});
        // Breadth first. Keys stay at stable addresses across rehashes.
        for (;current<visits.size();++current) {
            const auto depth=visits[current].depth;
            auto result=interpret(module,check.name,{*visits[current].state});
            if (result.elements[0].bits.isZero()) {
                std::cout<<"counterexample (depth: "<<depth<<")\n";
                trace(visits,current);
                return 1;
            }
            const auto steps=result.elements[1].items();
            if (steps.empty() || (options.sample && depth>=*options.sample)) continue;
            const auto first=options.sample?random()%steps.size():0;
            const auto end=options.sample?first+1:steps.size();
            for (auto i=first;i<end;++i) {
                ++edges;
                const auto& next=steps[i].elements[1];
                const auto known=seen.find(next);
                if (!options.sample && known!=seen.end()) continue;
                if (options.depth && depth>=*options.depth) {depth_cut=true;continue;}
                if (known==seen.end() && seen.size()>=limit) {state_cut=true;continue;}
                const auto& action=steps[i].elements[0].data.bytes();
                const auto bytes=known==seen.end()?next.resources().wire_bytes:0;
                if (bytes>remaining || sizeof(Visit)>remaining-bytes || action.size()>remaining-bytes-sizeof(Visit))
                    return unknown("history budget exhausted");
                remaining-=bytes+action.size()+sizeof(Visit);
                const auto item=known==seen.end()?seen.emplace(next).first:known;
                visits.push_back({&*item,current,depth+1,i,action});
            }
        }
    } catch (const Diagnostic& error) {
        if (!visits.empty()) trace(visits,current);
        report(error);
        return unknown(error.code);
    }
    if (state_cut) return unknown("state budget exhausted");
    std::cout<<(options.sample?"sampled":depth_cut?"bounded":"proved in model")
             <<" (states: "<<seen.size()<<", transitions: "<<edges<<", depth: "<<visits.back().depth<<")\n";
    return (options.sample || depth_cut)?2:0;
}
}
