#include "method_hints.hpp"
#include "lang/frontend.hpp"
#include "standard_sources.hpp"
#include <algorithm>

namespace lang::hir {
namespace {
struct Candidate {
    std::string module,name;
    struct Argument { std::string name; TypeKind kind; };
    std::vector<Argument> parameters;
    bool iterable{};
};

// Inspect only embedded declarations, lazily on the error path. Do not
// import a module, evaluate arguments or change the project's dependencies.
std::vector<Candidate> candidates(bool lists) {
    std::vector<Candidate> result;
    for (std::string module:{"std.text","std.bytes","std.numbers","std.list","std.result"}) {
        if (lists!=(module=="std.list" || module=="std.result")) continue;
        auto unit=frontend::parse_source_unit(standard_source(module),"<"+module+">");
        for (const auto& f:unit.program.functions) {
            if (!unit.exported.contains(f.name) || f.parameters.empty()) continue;
            const auto& first=f.parameters.front().type;
            // An Iterable parameter accepts both lists and arrays. Keep
            // list-only suggestions out of diagnostics for arrays.
            bool iterable=false;
            if (lists && first.kind==TypeKind::Named)
                for (const auto& param:f.generic_parameters)
                    if (param.name==first.nominal && param.constraints.size()==1 &&
                        param.constraints.front().name=="Iterable") iterable=true;
            if (!(lists?(first.is_list() || iterable):first.is_blob())) continue;
            Candidate candidate{module,f.name,{},iterable};
            for (const auto& p:f.parameters) candidate.parameters.push_back({p.name,p.type.kind});
            result.push_back(std::move(candidate));
        }
    }
    return result;
}

const std::vector<Candidate>& catalog(bool lists) {
    if (lists) {
        static const auto list_functions=candidates(true);
        return list_functions;
    }
    static const auto text_functions=candidates(false);
    return text_functions;
}

std::string spelling(std::string_view name) {
    std::string result;
    for (char c:name) if (c!='_') result+=c>='A' && c<='Z'?char(c-'A'+'a'):c;
    return result;
}

std::string argument(const Expr& call,std::size_t index,const std::string& fallback) {
    const auto& expr=call.args[index];
    if (expr.kind==ExprKind::Name) return expr.name;
    if (expr.kind==ExprKind::Field && expr.args.size()==1 && expr.args.front().kind==ExprKind::Name &&
        expr.specialization.empty() && expr.owner_specialization.empty())
        return expr.args.front().name+"."+expr.name;
    // A folded constant receiver shares the call span. Do not print its value.
    if (expr.span!=call.span && expr.literal) {
        const auto& value=*expr.literal;
        if ((value.type.is_blob() && value.data.size()<=48) ||
            (value.type.is_big_integer() && value.bits.getBitWidth()<=128) || value.type==Type::boolean())
            return value.str();
    }
    return fallback;
}
}

std::string payload_hint(const Type& receiver,std::string_view member) {
    if (member!="value" && member!="unwrap" && member!="error") return {};
    if (receiver.is_sum() && receiver.nominal=="Option" && member!="error")
        return ". Handle Some and None with match or use .value_or(default_value) or .value_or_else(() => default_value)";
    if (receiver.is_result()) {
        if (member=="error") return ". Handle Ok and Err with match or use .err() to keep only the error as an Option";
        return ". Handle Ok and Err with match or use .ok() to keep only the success as an Option";
    }
    return {};
}

std::string method_hint(const Type& receiver,const Expr& call,const SourceNamespaces* namespaces,
                        const std::function<bool(const std::string&)>& occupied) {
    if ((!call.labels.empty() && call.labels.size()!=call.args.size()) ||
        !call.specialization.empty() || !call.owner_specialization.empty() || call.args.empty() ||
        std::any_of(call.args.begin(),call.args.end(),[](const Expr& e){return e.argument_mode!=ParameterMode::Value;}))
        return {};
    if (call.args.size()==1) {
        auto hint=payload_hint(receiver,call.name);
        if (!hint.empty()) return hint;
    }
    if (((receiver.is_sum() && receiver.nominal=="Option") || receiver.is_result()) &&
        call.args.size()==2 && call.labels.empty() && call.name=="unwrap_or")
        return ". Use "+argument(call,0,"item")+".value_or("+argument(call,1,"default_value")+
               ") for an already evaluated fallback";
    if (!receiver.is_blob() && !receiver.is_collection()) return {};
    const auto key=spelling(call.name);
    const Candidate* match=nullptr;
    for (const auto& f:catalog(receiver.is_collection())) {
        if (receiver.is_blob() && f.parameters.front().kind!=receiver.kind) continue;
        if (receiver.is_array() && !f.iterable) continue;
        if (f.module=="std.result" && !receiver.elements.front().is_result()) continue;
        if (f.parameters.size()!=call.args.size() || spelling(f.name)!=key) continue;
        if (f.name==call.name) { match=&f;break; }
        if (match) return {};
        match=&f;
    }
    if (!match) return {};
    const auto& f=*match;
    std::string args="(";
    for (std::size_t i=0;i<call.args.size();++i) {
        if (i) args+=", ";
        if (!call.labels.empty() && !call.labels[i].empty() && call.labels[i]!=f.parameters[i].name) return {};
        const auto& expr=call.args[i];
        if (i && expr.literal && f.parameters[i].kind!=TypeKind::Named && expr.literal->type.kind!=f.parameters[i].kind) return {};
        args+=argument(call,i,f.parameters[i].name);
    }
    args+=")";
    if (receiver.is_text() && binary_blob_method(f.name) && call.labels.empty())
        return ". Use "+argument(call,0,f.parameters[0].name)+"."+f.name+
               "("+argument(call,1,f.parameters[1].name)+")";
    const auto* scope=namespaces?namespaces->file(call.span.file):nullptr;
    if (scope) {
        const auto target=module_identity(f.module,f.name);
        // lookup also checks which imports were visible to a retained REPL cell.
        for (const auto& [alias,id]:scope->direct)
            if (id==target && !occupied(alias) && namespaces->lookup(alias,call.span)==target)
                return ". Use "+alias+args;
        for (const auto& [alias,module]:scope->qualifiers) {
            if (module!=f.module || occupied(alias)) continue;
            auto path=alias+"."+f.name;
            if (namespaces->lookup(path,call.span)==target) return ". Use "+path+args;
        }
    }
    const auto module=f.module.substr(4);
    auto alias=module;
    auto taken=[&](const std::string& name) {
        return occupied(name) || (scope && (scope->direct.contains(name) || scope->qualifiers.contains(name)));
    };
    if (taken(alias)) {
        alias="std_"+module;
        if (taken(alias)) return ". See "+f.module+"."+f.name+args;
    }
    return ". Add 'from std import "+module+(alias==module?"":" as "+alias)+"' and use "+alias+"."+f.name+args;
}
} // namespace lang::hir
