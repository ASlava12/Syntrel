#include <llvm/ADT/SmallVector.h>
#include "compiler_stack.hpp"
#include "return_inference.hpp"
#include "public_api.hpp"
#include "inferred_errors.hpp"
#include "iteration_site.hpp"
#include "lang/hir.hpp"
#include "lang/frontend.hpp"
#include "core_iteration.hpp"
#include "access.hpp"
#include "lang/numeric.hpp"
#include <algorithm>
#include <bit>
#include <exception>
#include <functional>
#include <limits>
#include <numeric>
#include <set>
#include <unordered_set>
#include <unordered_map>

namespace lang::hir {
std::string_view core_methods_source() {
    return
#include "core_methods.inc"
    ;
}
const Program& core_methods_program() {
    static const auto program=frontend::parse(core_methods_source(),"<core:methods>");
    return program;
}
std::string module_identity(std::string_view module,std::string_view member) {
    std::string identity;
    for (char c:module) {
        if (c=='.') identity+="::";
        else if (c==':') identity+="%3A";
        else if (c=='%') identity+="%25";
        else identity+=c;
    }
    identity+="::";
    identity+=member;
    return identity;
}
const FileNamespace* SourceNamespaces::file(std::string_view path) const {
    auto found=files.find(path);
    if (found!=files.end()) return &found->second;
    return cell_limits.contains(path)?&interactive:nullptr;
}
std::string SourceNamespaces::lookup(std::string_view name,const Span& at) const {
    const auto* scope=file(at.file);
    if (!scope) return std::string(name);
    auto dot=name.find('.');
    auto first=name.substr(0,dot);
    if (scope==&interactive) {
        auto position=import_positions.find(first);
        if (position==import_positions.end() || position->second>=cell_limits.at(at.file))
            return std::string(name);
    }
    auto rest=dot==name.npos?std::string_view{}:name.substr(dot);
    if (auto local=scope->direct.find(first);local!=scope->direct.end())
        return local->second+std::string(rest);
    auto qualifier=scope->qualifiers.find(first);
    if (qualifier==scope->qualifiers.end()) return std::string(name);
    if (rest.empty()) throw Diagnostic("E_IMPORT","module alias '"+std::string(first)+"' requires a member",at);
    rest.remove_prefix(1);
    auto end=rest.find('.');
    auto member=rest.substr(0,end);
    const auto& exports=modules.at(qualifier->second);
    auto symbol=exports.find(member);
    if (symbol==exports.end())
        throw Diagnostic("E_IMPORT","module '"+qualifier->second+"' has no declaration '"+std::string(member)+"'",at);
    if (!symbol->second.exported)
        throw Diagnostic("E_VISIBILITY","'"+std::string(member)+"' is not public in module '"+qualifier->second+"'",at,
                         {{"declared here",symbol->second.span}});
    return symbol->second.identity+(end==rest.npos?std::string{}:std::string(rest.substr(end)));
}
void check_must_use(const ResolvedFunction&,const Signatures&,bool resource_close);
namespace {
std::string variant_alias(std::string_view module,std::string_view name) {
    return "<variant:"+std::string(module)+":"+std::string(name)+">";
}
[[noreturn]] void fail(std::string code, std::string message, const Span& span,
                       std::vector<RelatedSpan> related = {}) {
    throw Diagnostic(std::move(code), std::move(message), span, std::move(related));
}
[[noreturn]] void duplicate_binding(const std::string& name,const Span& at,const Span& previous) {
    fail("E_NAME","duplicate binding '"+name+"' in the same scope",at,{{"previous binding",previous}});
}
void check_widths(const Type& type,Limits limits,const Span& span) {
    if (type.is_fixed_integer() && type.bits > limits.mir.integer_bits) fail("E_LIMIT", "integer width exceeds implementation budget", span);
    if (type.range && type.elements[0].is_big_integer())
        for (const auto* bound:{&type.range->low,&type.range->high})
            if (*bound && (*bound)->getBitWidth()>limits.mir.bigint_bits)
                fail("E_LIMIT","distinct bound exceeds arbitrary Int bit budget",span);
    for (const auto& atom:type.invariants)
        if (atom.constant && type.elements[atom.left].is_big_integer() && atom.constant->getBitWidth()>limits.mir.bigint_bits)
            fail("E_LIMIT","invariant constant exceeds arbitrary Int bit budget",span);
    for (const auto& e:type.elements) check_widths(e,limits,span);
    for (const auto& e:type.type_arguments) check_widths(e,limits,span);
}
void check_range_types(const Type& type,const Span& span) {
    if (type.kind==TypeKind::Struct && type.nominal=="Range") {
        if (type.type_arguments.size()!=2 ||
            std::any_of(type.type_arguments.begin(),type.type_arguments.end(),[](const Type& t) {
                return !t.is_integer() && t.kind!=TypeKind::GenericParam;
            }))
            fail("E_TYPE","Range requires integer endpoint and stride types",span);
    }
    for (const auto& child:type.elements) check_range_types(child,span);
    for (const auto& arg:type.type_arguments) check_range_types(arg,span);
}
void check_type(const Type& type, Limits limits, const Span& span,bool check_ranges=true) {
    if (!type.well_formed()) fail("E_TYPE", "invalid type or structural type exceeds implementation ceiling", span);
    check_widths(type,limits,span);
    if (check_ranges) check_range_types(type,span);
}
Expr contract_identity(const Expr& source) {
    auto result=source;
    auto strip=[&](auto&& self,Expr& e)->void {
        e.span={};
        e.label_spans.clear();e.lambda_parameter_spans.clear();
        for (auto& step:e.steps) step.span={};
        for (auto& child:e.args) self(self,child);
    };
    strip(strip,result);
    return result;
}
void contract_metadata(const Definition& def,Signature& sig,Limits limits) {
    if (!def.postconditions.empty()) {
        const auto& origin=def.postconditions.front().span;
        for (const auto& p:def.parameters)
            if (p.name=="result") fail("E_NAME","parameter 'result' conflicts with the ensures result binding",p.span,{{"ensures declared here",origin}});
        for (const auto& p:def.generic_parameters)
            if (p.name=="result") fail("E_NAME","generic parameter 'result' conflicts with the ensures result binding",p.span,{{"ensures declared here",origin}});
    }
    std::size_t nodes=0;
    auto validate=[&](auto&& self,const Expr& e,std::size_t nesting,bool result_binding)->void {
        if (nesting>limits.nesting || ++nodes>limits.specialization_nodes)
            fail("E_LIMIT","contract expression budget exceeded",e.span);
        if (e.kind==ExprKind::Propagate) fail("E_CONTRACT","propagation '?' cannot exit a requires/ensures clause",e.span);
        if (!def.contract_domain.empty() && (e.kind==ExprKind::Call || e.kind==ExprKind::Name)) {
            auto root=std::string_view(e.name).substr(0,e.name.find('.'));
            if (!(result_binding && root=="result") &&
                std::none_of(def.parameters.begin(),def.parameters.end(),[&](const auto& p){return p.name==root;}))
                sig.contract_domain=def.contract_domain;
        }
        for (const auto& child:e.args) self(self,child,nesting+1,result_binding);
    };
    for (const auto& clause:def.preconditions) {
        validate(validate,clause.condition,1,false);
        sig.preconditions.push_back(contract_identity(clause.condition));
    }
    for (const auto& clause:def.postconditions) {
        validate(validate,clause.condition,1,true);
        sig.postconditions.push_back(contract_identity(clause.condition));
    }
}
void check_share_parameter(const Parameter& p,const Type& type,bool receiver=false) {
    if (p.mode!=ParameterMode::Share) return;
    if (receiver) fail("E_UNSUPPORTED","share receiver is not implemented; use a separate share parameter",p.span);
    if (!type.is_shared()) fail("E_TYPE","share requires a Shared[T] parameter",p.span);
}
void validate_effect_contract(const Definition& def) {
    if (!def.effect_upper) return;
    const auto& span=def.effect_span.file.empty()?def.span:def.effect_span;
    if (*def.effect_upper&~effect_all) fail("E_EFFECT","unknown effect bit in declaration",span);
    if (!(*def.effect_upper&effect_mutate))
        for (const auto& p:def.parameters) if (p.mode==ParameterMode::Inout)
            fail("E_EFFECT","inout grants caller-visible mutation permission; declared effects must allow mutate",span,
                {{"inout parameter declared here",p.span}});
}
void parameter_modes(Signature& sig,const std::vector<Parameter>& params) {
    if (std::any_of(params.begin(),params.end(),[](const Parameter& p){return p.mode!=ParameterMode::Value;}))
        for (const auto& p:params) sig.modes.push_back(p.mode);
}
Signature signature(const Definition& def, Limits limits) {
    Signature sig{{}, def.result};
    sig.receiver=def.receiver;
    sig.owner_parameters=def.owner_parameters;
    sig.owner_target=def.owner_target;
    parameter_modes(sig,def.parameters);
    sig.effect_upper=def.effect_upper;
    validate_effect_contract(def);
    for (std::size_t i=0;i<def.parameters.size();++i)
        check_share_parameter(def.parameters[i],def.parameters[i].type,def.receiver && i==0);
    contract_metadata(def,sig,limits);
    check_type(def.result, limits, def.span);
    for (const auto& p : def.parameters) {
        check_type(p.type, limits, p.span);
        sig.parameters.push_back(p.type);
        sig.names.push_back(p.name);
    }
    return sig;
}

// Type templates are resolved once into a finite symbolic shape. Instantiation
// substitutes numbered parameters, preserves the nominal argument identity,
// and checks the expanded tree before it reaches MIR. No persistent cache.
constexpr std::size_t maximum_interface_depth=64;
void type_budget(std::size_t depth,std::size_t& nodes,const Span& span) {
    if (depth>Limits{}.nesting && depth>compiler_stack::type_capacity())
        fail("E_LIMIT","insufficient stack for expanded type operations",span);
    ++nodes;
}
void check_substitution_size(std::size_t nodes,const Span& span) {
    if (nodes>Limits{}.specialization_nodes)
        fail("E_LIMIT","generic substitution exceeds specialization work budget",span);
}
void measure_type(const Type& type,std::size_t depth,std::size_t& nodes,const Span& span) {
    struct Visit {const Type* type;std::size_t depth;};
    llvm::SmallVector<Visit,16> pending{{&type,depth}};
    while (!pending.empty()) {
        auto [current,level]=pending.pop_back_val();
        type_budget(level,nodes,span);
        nodes+=current->invariants.size();
        for (const auto& child:current->elements) pending.push_back({&child,level+1});
        for (const auto& arg:current->type_arguments) pending.push_back({&arg,level+1});
    }
}
// Only arguments owned by the current application may be transferred.
// Count all uses, including phantom nominal arguments, before moving any.
struct LocalArguments {
    std::vector<Type>& values;
    llvm::SmallVector<std::size_t,4> remaining;
    explicit LocalArguments(std::vector<Type>& args):values(args),remaining(args.size(),0) {}
    Type take(std::size_t index) {
        if (--remaining[index]==0) return std::move(values[index]);
        return values[index];
    }
};
void measure_substitution(const Type& pattern,const std::vector<Type>& arguments,std::size_t depth,
                          std::size_t& nodes,const Span& span,LocalArguments* local=nullptr) {
    struct Visit {const Type* type;std::size_t depth;};
    llvm::SmallVector<Visit,16> pending{{&pattern,depth}};
    while (!pending.empty()) {
        auto [current,level]=pending.pop_back_val();
        if (current->kind==TypeKind::GenericParam) {
            auto index=current->bits;
            if (index>=arguments.size()) fail("E_HIR","unbound generic type parameter",span);
            if (local) ++local->remaining[index];
            measure_type(arguments[index],level,nodes,span);
            check_substitution_size(nodes,span);
            continue;
        }
        type_budget(level,nodes,span);
        nodes+=current->invariants.size();
        for (auto it=current->type_arguments.rbegin();it!=current->type_arguments.rend();++it)
            pending.push_back({&*it,level+1});
        for (auto it=current->elements.rbegin();it!=current->elements.rend();++it)
            pending.push_back({&*it,level+1});
    }
}
Type substitute(const Type& pattern,const std::vector<Type>& arguments,std::size_t depth,std::size_t& nodes,const Span& span,
                LocalArguments* measured=nullptr) {
    struct Visit {const Type* source;Type* target;std::size_t depth;};
    Type result;
    llvm::SmallVector<Visit,16> pending{{&pattern,&result,depth}};
    while (!pending.empty()) {
        auto [source,target,level]=pending.pop_back_val();
        if (source->kind==TypeKind::GenericParam) {
            const auto index=source->bits;
            if (index>=arguments.size()) fail("E_HIR","unbound generic type parameter",span);
            if (measured) *target=measured->take(index);
            else {
                measure_type(arguments[index],level,nodes,span);
                check_substitution_size(nodes,span);
                *target=arguments[index];
            }
            continue; // never substitute again inside a replacement
        }
        if (!measured) {
            type_budget(level,nodes,span);
            nodes+=source->invariants.size();
        }
        const auto& t=*source;
        *target=Type{t.kind,t.bits,t.overflow,{},t.fields,t.nominal,t.mutable_fields,t.variant_fields,{},t.range,t.invariants,t.extent,t.callable_modes,t.callable_effects};
        // Size each vector once so all pending destination pointers stay valid.
        auto schedule=[&](const std::vector<Type>& from,std::vector<Type>& to) {
            to.resize(from.size());
            for (auto i=from.size();i>0;--i) pending.push_back({&from[i-1],&to[i-1],level+1});
        };
        schedule(t.type_arguments,target->type_arguments);
        schedule(t.elements,target->elements);
    }
    return result;
}
Type instantiate(const Type& pattern,const std::vector<Type>& arguments,Limits limits,const Span& span) {
    if (arguments.size()!=pattern.type_arguments.size())
        fail("E_TYPE","type "+pattern.nominal+" expects "+std::to_string(pattern.type_arguments.size())+" generic arguments",span);
    std::size_t nodes=0;
    auto concrete=substitute(pattern,arguments,1,nodes,span);
    check_type(concrete,limits,span);
    return concrete;
}
bool symbolic(const Type& type) {
    if (type.kind==TypeKind::GenericParam) return true;
    for (const auto& child:type.elements) if (symbolic(child)) return true;
    for (const auto& arg:type.type_arguments) if (symbolic(arg)) return true;
    return false;
}
Type concrete_type(const Type& pattern,const std::vector<Type>& arguments,Limits limits,const Span& span,bool representative=false) {
    std::size_t nodes=0;
    auto result=substitute(pattern,arguments,1,nodes,span);
    check_type(result,limits,span,!representative);
    if (representative) check_range_types(pattern,span);
    return result;
}
Type interface_type(const InterfaceRef& ref) { return Type::named(ref.name,ref.arguments); }
Type instantiate_interface(const Type& ref,const std::vector<Type>& arguments,Limits limits,const Span& span) {
    if (ref.kind!=TypeKind::Named) fail("E_HIR","invalid interface reference",span);
    std::vector<Type> resolved;
    for (const auto& arg:ref.type_arguments) resolved.push_back(concrete_type(arg,arguments,limits,span));
    return Type::named(ref.nominal,std::move(resolved));
}
Signature substitute_contract(const Signature& schema,const std::vector<Type>& arguments,const Span& span) {
    auto result=schema;
    auto replace=[&](const Type& t){std::size_t nodes=0;return substitute(t,arguments,1,nodes,span);};
    result.result=replace(schema.result);
    for (std::size_t i=0;i<schema.parameters.size();++i) result.parameters[i]=replace(schema.parameters[i]);
    auto expression=[&](auto&& self,Expr& e)->void {
        if (e.target) e.target=replace(*e.target);
        for (auto& arg:e.specialization) arg=replace(arg);
        for (auto& arg:e.owner_specialization) arg=replace(arg);
        for (auto& child:e.args) self(self,child);
    };
    for (auto& clause:result.preconditions) expression(expression,clause);
    for (auto& clause:result.postconditions) expression(expression,clause);
    return result;
}
Signature template_signature(const Definition& def,Limits limits) {
    if (def.generic_parameters.empty()) return signature(def,limits);
    Signature sig;
    if (def.span.file=="<std.result>" && def.name=="std::result::run" &&
        def.parameters.size()==1 && def.parameters[0].type.is_callable() &&
        !def.parameters[0].type.parameter_count() && def.parameters[0].type.callable_result()==def.result &&
        !def.effect_upper && def.preconditions.empty() && def.postconditions.empty() &&
        def.body.size()==1 && def.body[0].kind==StmtKind::Return && def.body[0].expressions.size()==1) {
        const auto& call=def.body[0].expressions.front();
        sig.immediate_callback=call.kind==ExprKind::Call && call.name==def.parameters[0].name && call.args.empty();
    }
    sig.receiver=def.receiver;
    sig.owner_parameters=def.owner_parameters;
    sig.owner_target=def.owner_target;
    parameter_modes(sig,def.parameters);
    sig.effect_upper=def.effect_upper;
    validate_effect_contract(def);
    for (std::size_t i=0;i<def.parameters.size();++i)
        check_share_parameter(def.parameters[i],def.parameters[i].type,def.receiver && i==0);
    contract_metadata(def,sig,limits);
    std::map<std::string,Span> seen;
    for (const auto& p:def.generic_parameters) {
        auto [at,inserted]=seen.emplace(p.name,p.span);
        if (p.name.empty() || p.name=="_") fail("E_NAME","invalid generic parameter name",p.span);
        if (!inserted) fail("E_NAME","duplicate generic parameter '"+p.name+"'",p.span,{{"previous parameter",at->second}});
        sig.type_parameters.push_back(p.name);
        std::vector<Type> constraints;
        std::map<std::string,Span> seen_constraints;
        for (const auto& constraint:p.constraints) {
            auto ref=interface_type(constraint);
            auto [prior,added]=seen_constraints.emplace(ref.str(),constraint.span);
            if (!added) fail("E_INTERFACE","duplicate interface constraint '"+ref.display()+"'",constraint.span,{{"first constraint",prior->second}});
            constraints.push_back(std::move(ref));
        }
        sig.constraints.push_back(std::move(constraints));
    }
    if (sig.type_parameters.size()>UINT32_MAX) fail("E_LIMIT","too many generic parameters",def.span);
    std::vector<Type> placeholders(sig.type_parameters.size(),Type::unit());
    // Reader has a closed set of payloads. Validate unused templates with
    // a legal representative, without constraining actual call inference.
    for (const auto& p:def.parameters) {
        if (!p.type.is_reader() || p.type.type_arguments.size()!=1) continue;
        const auto& item=p.type.type_arguments.front();
        if (item.kind==TypeKind::GenericParam && item.bits<placeholders.size())
            placeholders[item.bits]=Type::text();
    }
    const auto& payload=def.result.is_reader_wrapper()?def.result.type_arguments[0]:def.result;
    if (payload.is_reader() && payload.type_arguments.front().kind==TypeKind::GenericParam)
        placeholders.at(payload.type_arguments.front().bits)=Type::text();
    (void)concrete_type(def.result,placeholders,limits,def.span,true);
    sig.result=def.result;
    for (const auto& p:def.parameters) {
        auto [at,inserted]=seen.emplace(p.name,p.span);
        if (p.name.empty() || p.name=="_") fail("E_NAME","parameter requires a name",p.span);
        if (!inserted) fail("E_NAME","parameter name '"+p.name+"' duplicates an ordinary or generic parameter",p.span,{{"previous parameter",at->second}});
        (void)concrete_type(p.type,placeholders,limits,p.span,true);
        sig.parameters.push_back(p.type);
        sig.names.push_back(p.name);
    }
    return sig;
}
std::string specialization_name(const std::string& name,const std::vector<Type>& arguments,const Span& span) {
    std::string result=name+"::[";
    for (std::size_t i=0;i<arguments.size();++i) {
        if (i) result+=", ";
        result+=arguments[i].str();
        if (result.size()>65536) fail("E_LIMIT","generic function specialization name exceeds implementation budget",span);
    }
    return result+"]";
}
bool infer_type(const Type& pattern,const Type& actual,std::vector<std::optional<Type>>& inferred) {
    if (pattern.kind==TypeKind::GenericParam) {
        if (pattern.bits>=inferred.size()) return false;
        auto& slot=inferred[pattern.bits];
        if (slot) return *slot==actual;
        slot=actual; return true;
    }
    if (pattern.kind!=actual.kind || pattern.bits!=actual.bits || pattern.extent!=actual.extent || pattern.overflow!=actual.overflow ||
        pattern.fields!=actual.fields || pattern.nominal!=actual.nominal || pattern.mutable_fields!=actual.mutable_fields ||
        pattern.variant_fields!=actual.variant_fields || pattern.range!=actual.range || pattern.invariants!=actual.invariants || pattern.elements.size()!=actual.elements.size() ||
        pattern.type_arguments.size()!=actual.type_arguments.size() || pattern.callable_modes!=actual.callable_modes || pattern.callable_effects!=actual.callable_effects) return false;
    for (std::size_t i=0;i<pattern.elements.size();++i)
        if (!infer_type(pattern.elements[i],actual.elements[i],inferred)) return false;
    for (std::size_t i=0;i<pattern.type_arguments.size();++i)
        if (!infer_type(pattern.type_arguments[i],actual.type_arguments[i],inferred)) return false;
    return true;
}

std::string member_key(const Type& target,const std::string& member) { return "<method:"+target.str()+"."+member+">"; }
std::string associated_key(const Type& target,const std::string& member) { return target.str()+"."+member; }
std::string conformance_key(const Type& target,const std::string& interface) { return "<implements:"+target.str()+":"+interface+">"; }
std::string interface_key(const std::string& interface) { return "<interface:"+interface+">"; }
std::string contract_key(const std::string& interface,const std::string& member) { return "<contract:"+interface+"."+member+">"; }

std::string family_method_key(const Type& target,const std::string& member) {
    return "<method-family:"+target.nominal+"."+member+">";
}
bool nominal_family(const Type& t) { return t.kind==TypeKind::Struct || t.is_sum() || t.is_distinct(); }
// Conservative overlap test. Repeated variables can make an apparent
// overlap impossible, but never permit two potentially competing methods.
bool may_overlap(const Type& a,const Type& b) {
    if (a.kind==TypeKind::GenericParam || b.kind==TypeKind::GenericParam) return true;
    if (a.kind!=b.kind || a.bits!=b.bits || a.extent!=b.extent || a.overflow!=b.overflow || a.nominal!=b.nominal ||
        a.fields!=b.fields || a.mutable_fields!=b.mutable_fields || a.variant_fields!=b.variant_fields || a.range!=b.range || a.invariants!=b.invariants ||
        a.elements.size()!=b.elements.size() || a.type_arguments.size()!=b.type_arguments.size() || a.callable_modes!=b.callable_modes || a.callable_effects!=b.callable_effects) return false;
    for (std::size_t i=0;i<a.type_arguments.size();++i)
        if (!may_overlap(a.type_arguments[i],b.type_arguments[i])) return false;
    // The physical shape of a nominal type is determined by its arguments.
    if (!nominal_family(a))
        for (std::size_t i=0;i<a.elements.size();++i)
            if (!may_overlap(a.elements[i],b.elements[i])) return false;
    return true;
}
struct BoundMethod {
    std::string key;
    const Signature* signature{};
    std::vector<Type> owner_arguments;
};
template<class Consult>
std::optional<BoundMethod> find_method(const Signatures& signatures,const Type& target,const std::string& member,
                                       const Span& span,Consult consult,bool receiver=true,
                                       std::size_t* work=nullptr,std::size_t limit=200000) {
    auto key=receiver?member_key(target,member):associated_key(target,member);
    auto found=signatures.find(key);
    if (found!=signatures.end() && !found->second.constructor && found->second.receiver==receiver &&
        !found->second.owner_parameters)
        return BoundMethod{std::move(key),&found->second,{}};
    Signature missing;
    missing.missing=true;
    consult(key,found==signatures.end()?missing:found->second);
    if (!nominal_family(target)) return {};
    auto family=family_method_key(target,member);
    auto registry=signatures.find(family);
    if (registry==signatures.end()) {consult(family,missing);return {};}
    consult(family,registry->second);
    std::optional<BoundMethod> result;
    std::size_t target_nodes=0;
    if (work) measure_type(target,1,target_nodes,span);
    for (const auto& candidate:registry->second.names) {
        const auto& sig=signatures.at(candidate);
        consult(candidate,sig);
        if (!sig.owner_target || !sig.owner_parameters || sig.owner_parameters>sig.type_parameters.size())
            fail("E_HIR","invalid generic method registry",span);
        if (work) {
            std::size_t nodes=0; measure_type(*sig.owner_target,1,nodes,span);
            nodes+=target_nodes;
            if (*work>limit || nodes>limit-*work) fail("E_LIMIT","generic method selection budget exceeded",span);
            *work+=nodes;
        }
        if (sig.receiver!=receiver) continue;
        std::vector<std::optional<Type>> inferred(sig.owner_parameters);
        if (!infer_type(*sig.owner_target,target,inferred)) continue;
        std::vector<Type> args;
        for (auto& arg:inferred) {
            if (!arg) fail("E_HIR","generic method owner parameter was not inferred",span);
            args.push_back(std::move(*arg));
        }
        if (result) fail("E_INTERFACE","ambiguous receiver method '"+member+"' for "+target.display(),span);
        result=BoundMethod{candidate,&sig,std::move(args)};
    }
    return result;
}
Signature owner_contract(const BoundMethod& method,const Span& span) {
    auto result=substitute_contract(*method.signature,method.owner_arguments,span);
    result.owner_parameters=0;
    result.owner_target.reset();
    result.type_parameters.clear();
    result.constraints.clear();
    return result;
}
// This logical specialization type never crosses the MIR boundary.
bool numbered_input(const Type& t) {return t.is_distinct() && t.nominal=="$NumberedInput";}
bool scoped_input(const Type& t) {return t.is_reader() || numbered_input(t);}
bool contains_input_loan(const Type& t) {
    return scoped_input(t) || std::any_of(t.elements.begin(),t.elements.end(),contains_input_loan) ||
        std::any_of(t.type_arguments.begin(),t.type_arguments.end(),contains_input_loan);
}
Type scoped_next_type(const Type& reader) {
    if (numbered_input(reader))
        return Type::option(Type::tuple({Type::natural(64),reader.type_arguments.at(1)}));
    return Type::option(Type::result(reader.type_arguments.at(0),Type::file_error()));
}
bool builtin_iterable(const Type& type) {
    return type.is_blob() || type.is_collection() ||
        (type.kind==TypeKind::Struct && (type.nominal=="Enumerated" || type.nominal=="Range" ||
            type.nominal=="SequenceCursor" || type.nominal=="NumberedCursor"));
}
// Compute the return type of the intrinsic iter() without creating a call
// or executing a user iterator. Consult dependencies for incremental reuse.
template<class Consult>
Type builtin_cursor_type(const Signatures& signatures,const Type& type,Limits limits,const Span& at,
                         std::size_t& work,Consult consult) {
    auto cursor_type=[&](const std::string& name,const Type& source,const Type& item) {
        auto key="<type:"+name+">";
        auto schema=signatures.find(key);
        if (schema==signatures.end()) fail("E_HIR","missing core cursor type",at);
        consult(key,schema->second);
        return instantiate(schema->second.result,{source,item},limits,at);
    };
    auto method_result=[&](const Type& owner,const std::string& method)->std::optional<Type> {
        auto bound=find_method(signatures,owner,method,at,consult,true,&work,limits.interface_checks);
        if (!bound) return {};
        consult(bound->key,*bound->signature);
        if (bound->signature->type_parameters.size()!=bound->owner_arguments.size() ||
            bound->signature->parameters.size()!=1 || bound->signature->mode(0)!=ParameterMode::Value)
            fail("E_INTERFACE","iterator method requires a single value receiver",at);
        return concrete_type(bound->signature->result,bound->owner_arguments,limits,at);
    };
    auto base=&type;
    std::size_t levels=0;
    while (base->kind==TypeKind::Struct && base->nominal=="Enumerated") {
        base=&base->elements.at(0);
        ++levels;
    }
    Type cursor,item;
    if (base->is_blob() || base->is_collection()) {
        item=base->sequence_element();
        cursor=cursor_type("SequenceCursor",*base,item);
    } else {
        cursor=method_result(*base,"iter").value_or(*base);
        auto result=method_result(cursor,"next");
        if (!result || !result->is_sum() || result->nominal!="Option" || result->type_arguments.size()!=1)
            fail("E_INTERFACE","enumeration requires Iterator.next returning Option[(Item, Self)]",at);
        const auto& pair=result->type_arguments.front();
        if (!pair.is_tuple() || pair.elements.size()!=2 || pair.elements.back()!=cursor)
            fail("E_INTERFACE","invalid Iterator.next successor type",at);
        item=pair.elements.front();
    }
    for (std::size_t i=0;i<levels;++i) {
        cursor=cursor_type("NumberedCursor",cursor,item);
        if (i+1<levels) item=Type::tuple({Type::natural(64),item});
    }
    return cursor;
}
// Type and ownership contract equality is separate from effect-bound
// subtyping. Absence on a bodyless interface means no constraint; absence
// on a concrete method requires actual inference before proof publication.
bool method_contract_compatible(Signature actual,Signature expected) {
    if (expected.effect_upper && actual.effect_upper && (*actual.effect_upper&~*expected.effect_upper)) return false;
    actual.effect_upper.reset();expected.effect_upper.reset();
    return actual==expected;
}
using EffectProofSink=std::function<void(const BoundMethod&,EffectMask,const Span&)>;
void add_effect_requirement(EffectRequirements& requirements,std::string name,EffectMask upper,const Span& span,const Limits& limits) {
    auto key=std::pair(std::move(name),upper);
    if (requirements.contains(key)) return;
    if (requirements.size()>=std::min<std::size_t>(limits.mir.effect_work,10000000))
        fail("E_LIMIT","effect conformance evidence budget exhausted",span);
    requirements.emplace(std::move(key),span);
}
void record_effect_proof(const BoundMethod& method,EffectMask upper,const Span& span,
                         EffectRequirements& requirements,Specializations& demands,const Limits& limits) {
    auto name=method.key;
    if (!method.owner_arguments.empty()) {
        if (std::any_of(method.owner_arguments.begin(),method.owner_arguments.end(),symbolic))
            fail("E_HIR","effect evidence requires concrete method arguments",span);
        name=specialization_name(method.key,method.owner_arguments,span);
        if (!demands.contains(name) && demands.size()>=limits.specializations)
            fail("E_LIMIT","effect conformance specializations exceed budget",span);
        demands.try_emplace(name,SpecializationRequest{method.key,method.owner_arguments,span});
    }
    add_effect_requirement(requirements,std::move(name),upper,span,limits);
}
// Explicit conformance is verified at declaration time; otherwise infer
// structural conformance from the complete inherited method contract.
// Every fact used by a successful proof is recorded by the caller.
template<class Consult>
void require_conformance(const Signatures& signatures,const Type& target,const Type& interface,
                         Limits limits,const Span& span,std::size_t& work,Consult consult,std::size_t depth=0,
                         const EffectProofSink& effect_proof={}) {
    if (depth>=maximum_interface_depth) fail("E_LIMIT","interface proof depth exceeds implementation budget",span);
    auto charge=[&](std::size_t nodes) {
        if (work>limits.interface_checks || nodes>limits.interface_checks-work)
            fail("E_LIMIT","interface conformance check budget exceeded",span);
        work+=nodes;
    };
    charge(1);
    auto explicit_key=conformance_key(target,interface.str());
    auto explicit_proof=signatures.find(explicit_key);
    if (explicit_proof!=signatures.end() && explicit_proof->second.constructor && explicit_proof->second.result==target) {
        consult(explicit_key,explicit_proof->second);
        return;
    }
    Signature missing;
    missing.missing=true;
    consult(explicit_key,explicit_proof==signatures.end()?missing:explicit_proof->second);
    auto key=interface_key(interface.nominal);
    auto declaration=signatures.find(key);
    if (declaration==signatures.end() || !declaration->second.constructor ||
        declaration->second.type_parameters.size()!=interface.type_arguments.size())
        fail("E_INTERFACE","unknown interface or incorrect type argument count '"+interface.display()+"'",span);
    consult(key,declaration->second);
    for (const auto& method:declaration->second.names) {
        charge(1);
        auto contract=contract_key(interface.nominal,method);
        auto requirement=signatures.find(contract);
        if (requirement==signatures.end() || !requirement->second.constructor)
            fail("E_HIR","missing interface method contract",span);
        consult(contract,requirement->second);
        std::vector<Type> arguments{target};
        arguments.insert(arguments.end(),interface.type_arguments.begin(),interface.type_arguments.end());
        auto expand=[&](const Type& schema) {
            std::size_t nodes=0; measure_substitution(schema,arguments,1,nodes,span); charge(nodes);
            return concrete_type(schema,arguments,limits,span);
        };
        auto expected=requirement->second;
        expected.constructor=false;
        expected.result=expand(expected.result);
        for (auto& p:expected.parameters) p=expand(p);
        auto actual=find_method(signatures,target,method,span,consult,expected.receiver,&work,limits.interface_checks);
        if (!actual && scoped_input(target) && interface.nominal=="Input" && method=="next") {
            if (expected.result!=scoped_next_type(target))
                fail("E_INTERFACE",target.display()+".next() returns "+scoped_next_type(target).display()+", expected "+expected.result.display(),span);
            continue;
        }
        if (!actual && interface.nominal=="Iterable" && method=="iter" && builtin_iterable(target)) {
            auto cursor=builtin_cursor_type(signatures,target,limits,span,work,consult);
            if (expected.result!=cursor)
                fail("E_INTERFACE","iter() returns "+cursor.display()+", expected "+expected.result.display(),span);
            continue;
        }
        if (!actual || actual->signature->type_parameters.size()!=actual->owner_arguments.size() ||
            !method_contract_compatible(owner_contract(*actual,span),expected))
            fail("E_INTERFACE","type "+target.display()+" does not satisfy '"+interface.display()+"': missing or incompatible method '"+method+"'",span);
        consult(actual->key,*actual->signature);
        if (expected.effect_upper && effect_proof) effect_proof(*actual,*expected.effect_upper,span);
        for (std::size_t i=0;i<actual->signature->constraints.size();++i) {
            if (i>=actual->owner_arguments.size()) fail("E_HIR","invalid generic owner constraint",span);
            for (const auto& constraint:actual->signature->constraints[i])
                require_conformance(signatures,actual->owner_arguments[i],
                    instantiate_interface(constraint,actual->owner_arguments,limits,span),limits,span,work,consult,depth+1,effect_proof);
        }
    }
}


// Limit compile-time proofs independently of execution. A bit budget
// bounds growing products but not a huge exponent with base 1.
std::optional<Value> constant_power(Value base,const Value& exponent,unsigned limit,const Span& at) {
    if (!base.type.is_big_integer() || !exponent.type.is_integer() ||
        (exponent.type.is_signed() && exponent.bits.isNegative()) ||
        exponent.bits.getActiveBits()>32) return {};
    auto n=exponent.bits.getZExtValue();
    auto result=Value::big_integer(llvm::APInt(2,1));
    if (!base.bits.isNegative() && base.bits==2) {
        const Value* args[]={&result,&exponent};
        return numeric::evaluate(Op::Shl,base.type,args,at,limit);
    }
    auto multiply=[&](const Value& a,const Value& b) {
        const Value* args[]={&a,&b};
        return numeric::evaluate(Op::Mul,base.type,args,at,limit);
    };
    while (n) {
        if (n&1) result=multiply(result,base);
        n>>=1;
        if (n) base=multiply(base,base);
    }
    return result;
}

template<class Node,class Evaluate>
std::optional<Value> constant_chain(const Node& e,unsigned limit,bool bits,Evaluate evaluate) {
    if (e.steps.empty() || e.steps.size()!=e.args.size()-1) return {};
    auto value=evaluate(e.args.front());
    for (std::size_t i=0;value && i<e.steps.size();++i) {
        const auto& step=e.steps[i];
        Op op;
        switch (step.kind) {
        case ExprKind::Add: op=Op::Add;break;
        case ExprKind::Sub: op=Op::Sub;break;
        case ExprKind::Mul: op=Op::Mul;break;
        case ExprKind::FloorDiv: op=Op::FloorDiv;break;
        case ExprKind::Mod: op=Op::Mod;break;
        case ExprKind::BitAnd: if (!bits) return {}; op=Op::BitAnd;break;
        case ExprKind::BitOr: if (!bits) return {}; op=Op::BitOr;break;
        case ExprKind::BitXor: if (!bits) return {}; op=Op::BitXor;break;
        case ExprKind::Shl: if (!bits) return {}; op=Op::Shl;break;
        case ExprKind::Shr: if (!bits) return {}; op=Op::Shr;break;
        default: return {};
        }
        auto right=evaluate(e.args[i+1]);
        if (!right) return {};
        const Value* args[]={&*value,&*right};
        value=numeric::evaluate(op,value->type,args,step.span,limit);
    }
    return value;
}
// The first where refinement is an exact mathematical interval over a
// fixed integer representation. Every value boundary can validate it
// without executing arbitrary code or trusting a caller's proof.
std::optional<Value> range_constant(const Expr& e,unsigned limit,std::size_t depth=1) {
    if (depth>256) fail("E_LIMIT","constraint constant expression is too deep",e.span);
    if (e.kind==ExprKind::Chain)
        return constant_chain(e,limit,false,[&](const Expr& child){return range_constant(child,limit,depth+1);});
    if (e.kind==ExprKind::Literal && e.literal && e.literal->type.is_integer()) {
        auto result=numeric::convert_exact(*e.literal,Type::big_integer(),e.span);
        if (result.bits.getBitWidth()>limit) fail("E_LIMIT","constraint constant exceeds arbitrary Int bit budget",e.span);
        return result;
    }
    std::optional<Op> op;
    switch (e.kind) {
    case ExprKind::Power: {
        if (e.args.size()!=2) return {};
        auto base=range_constant(e.args[0],limit,depth+1);
        auto exponent=range_constant(e.args[1],limit,depth+1);
        if (!base || !exponent) return {};
        return constant_power(*base,*exponent,limit,e.span);
    }
    case ExprKind::Pos:
        if (e.args.size()==1) return range_constant(e.args[0],limit,depth+1);
        return {};
    case ExprKind::Neg: op=Op::Neg;break;
    case ExprKind::Add: op=Op::Add;break;
    case ExprKind::Sub: op=Op::Sub;break;
    case ExprKind::Mul: op=Op::Mul;break;
    case ExprKind::FloorDiv: op=Op::FloorDiv;break;
    case ExprKind::Mod: op=Op::Mod;break;
    default:return {};
    }
    if (e.args.size()!=(e.kind==ExprKind::Neg?1u:2u)) return {};
    std::vector<Value> values;
    for (const auto& child:e.args) {
        auto v=range_constant(child,limit,depth+1);
        if (!v) return {};
        values.push_back(std::move(*v));
    }
    std::vector<const Value*> args;
    for (const auto& v:values) args.push_back(&v);
    return numeric::evaluate(*op,Type::big_integer(),args,e.span,limit);
}
bool signed_less(const llvm::APInt& a,const llvm::APInt& b) {
    auto width=std::max(a.getBitWidth(),b.getBitWidth());
    return a.sextOrTrunc(width).slt(b.sextOrTrunc(width));
}
std::optional<IntegerRange> interval(const Type& underlying,const Expr& constraint,Limits limits,const Span& site) {
    if (!underlying.is_integer())
        fail("E_UNSUPPORTED","where interval constraints currently require an integer underlying type",site);
    std::optional<llvm::APInt> low,high;
    if (underlying.is_fixed_integer()) {
        // One extra signed bit for the full unsigned domain.
        auto width=underlying.bits+1;
        low=underlying.is_signed()?llvm::APInt::getSignedMinValue(underlying.bits).sext(width):llvm::APInt(width,0);
        high=underlying.is_signed()?llvm::APInt::getSignedMaxValue(underlying.bits).sext(width):
            llvm::APInt::getAllOnes(underlying.bits).zext(width);
    }
    auto lower=[&](const llvm::APInt& bound){if (!low || signed_less(*low,bound)) low=bound;};
    auto upper=[&](const llvm::APInt& bound){if (!high || signed_less(bound,*high)) high=bound;};
    auto visit=[&](auto&& self,const Expr& expr,std::size_t depth)->void {
        if (depth>limits.nesting) fail("E_LIMIT","constraint nesting budget exceeded",expr.span);
        if (expr.kind==ExprKind::Chain && !expr.steps.empty() && expr.steps.front().kind==ExprKind::And) {
            for (const auto& term:expr.args) self(self,term,depth+1);
            return;
        }
        if (expr.kind==ExprKind::And && expr.args.size()==2) {
            self(self,expr.args[0],depth+1);self(self,expr.args[1],depth+1);return;
        }
        if (expr.kind==ExprKind::Literal && expr.literal && expr.literal->type==Type::boolean()) {
            if (expr.literal->bits.isZero()) fail("E_CONSTRAINT","distinct type constraint has an empty interval",expr.span);
            return;
        }
        auto kind=expr.kind;
        if (expr.args.size()!=2 || (kind!=ExprKind::Less && kind!=ExprKind::LessEqual &&
            kind!=ExprKind::Greater && kind!=ExprKind::GreaterEqual && kind!=ExprKind::Equal))
            fail("E_UNSUPPORTED","where currently supports conjunctions of comparisons of value with integer constants",expr.span);
        auto is_value=[](const Expr& x){return x.kind==ExprKind::Name && x.name=="value" && x.args.empty();};
        bool left=is_value(expr.args[0]),right=is_value(expr.args[1]);
        if (left==right) fail("E_UNSUPPORTED","where comparison must have the contextual value on one side",expr.span);
        if (right) {
            if (kind==ExprKind::Less) kind=ExprKind::Greater;
            else if (kind==ExprKind::LessEqual) kind=ExprKind::GreaterEqual;
            else if (kind==ExprKind::Greater) kind=ExprKind::Less;
            else if (kind==ExprKind::GreaterEqual) kind=ExprKind::LessEqual;
        }
        auto constant=range_constant(expr.args[left?1:0],limits.mir.bigint_bits);
        if (!constant) fail("E_UNSUPPORTED","where bound must be a compile-time integer constant",expr.span);
        auto bound=constant->bits;
        if (kind==ExprKind::Less || kind==ExprKind::Greater) {
            bound=bound.sext(bound.getBitWidth()+1);
            if (kind==ExprKind::Less) --bound; else ++bound;
        }
        if (kind==ExprKind::Less || kind==ExprKind::LessEqual || kind==ExprKind::Equal) upper(bound);
        if (kind==ExprKind::Greater || kind==ExprKind::GreaterEqual || kind==ExprKind::Equal) lower(bound);
        if (high && low && signed_less(*high,*low)) fail("E_CONSTRAINT","distinct type constraint has an empty interval",expr.span);
    };
    visit(visit,constraint,1);
    if (underlying.is_fixed_integer())
        return IntegerRange{low->sextOrTrunc(underlying.bits),high->sextOrTrunc(underlying.bits)};
    if (!low && !high) return {};
    for (auto* bound:{&low,&high}) if (*bound) {
        auto width=(*bound)->getSignificantBits();
        if (width>limits.mir.bigint_bits) fail("E_LIMIT","normalized distinct bound exceeds arbitrary Int bit budget",site);
        **bound=(*bound)->sextOrTrunc(width);
    }
    return IntegerRange{std::move(low),std::move(high)};
}
std::vector<FieldInvariant> field_invariants(const Type& structure,const std::vector<ContractClause>& clauses,Limits limits) {
    std::vector<FieldInvariant> result;
    auto field=[&](const Expr& e)->std::optional<std::uint32_t> {
        if (e.kind!=ExprKind::Name || !e.args.empty()) return {};
        auto found=std::find(structure.fields.begin(),structure.fields.end(),e.name);
        if (found==structure.fields.end()) fail("E_NAME","unknown invariant field '"+e.name+"'",e.span);
        return static_cast<std::uint32_t>(found-structure.fields.begin());
    };
    auto append=[&](FieldInvariant atom,const Span& span) {
        if (result.size()>=UINT32_MAX) fail("E_LIMIT","too many structure invariant atoms",span);
        result.push_back(std::move(atom));
    };
    auto visit=[&](auto&& self,const Expr& e,std::size_t depth)->void {
        if (depth>limits.nesting) fail("E_LIMIT","structure invariant nesting exceeds implementation budget",e.span);
        if (e.kind==ExprKind::Chain && !e.steps.empty() && e.steps.front().kind==ExprKind::And) {
            for (const auto& term:e.args) self(self,term,depth+1);
            return;
        }
        if (e.kind==ExprKind::And && e.args.size()==2) {self(self,e.args[0],depth+1);self(self,e.args[1],depth+1);return;}
        if (e.kind==ExprKind::Literal && e.literal && e.literal->type==Type::boolean()) {
            if (e.literal->bits.isZero()) fail("E_INVARIANT","structure invariant is always false",e.span);
            return;
        }
        // Bare Bool field (or not field) as an equality against a literal.
        if (e.kind==ExprKind::Name || (e.kind==ExprKind::Not && e.args.size()==1 && e.args[0].kind==ExprKind::Name)) {
            bool negated=e.kind==ExprKind::Not;
            auto index=field(negated?e.args[0]:e);
            if (!index || structure.elements[*index]!=Type::boolean())
                fail("E_TYPE","invariant predicate must be Bool",e.span);
            append({*index,{},llvm::APInt(1,!negated),Relation::Equal},e.span);return;
        }
        std::optional<Relation> relation;
        switch (e.kind) {
        case ExprKind::Equal: relation=Relation::Equal;break;
        case ExprKind::NotEqual: relation=Relation::NotEqual;break;
        case ExprKind::Less: relation=Relation::Less;break;
        case ExprKind::LessEqual: relation=Relation::LessEqual;break;
        case ExprKind::Greater: relation=Relation::Greater;break;
        case ExprKind::GreaterEqual: relation=Relation::GreaterEqual;break;
        default:break;
        }
        if (!relation || e.args.size()!=2)
            fail("E_UNSUPPORTED","invariants currently support conjunctions of integer or Bool field relations",e.span);
        const auto a=field(e.args[0]),b=field(e.args[1]);
        if (!a && !b) fail("E_UNSUPPORTED","invariant relation must mention a field",e.span);
        if (!a) {
            switch (*relation) {
            case Relation::Less: *relation=Relation::Greater;break;
            case Relation::LessEqual: *relation=Relation::GreaterEqual;break;
            case Relation::Greater: *relation=Relation::Less;break;
            case Relation::GreaterEqual: *relation=Relation::LessEqual;break;
            default:break;
            }
        }
        const auto left=a?*a:*b;
        const auto& type=structure.elements[left];
        if (!type.is_integer() && type!=Type::boolean())
            fail("E_UNSUPPORTED","invariant relation currently requires an integer or Bool field",e.span);
        if (type==Type::boolean() && *relation!=Relation::Equal && *relation!=Relation::NotEqual)
            fail("E_TYPE","Bool fields support only equality relations",e.span);
        if (a && b) {
            if (structure.elements[*b]!=type) fail("E_TYPE","invariant fields must have the same type",e.span);
            append({left,*b,{},*relation},e.span);return;
        }
        const auto& rhs=e.args[a?1:0];
        if (type==Type::boolean()) {
            if (rhs.kind!=ExprKind::Literal || !rhs.literal || rhs.literal->type!=type)
                fail("E_TYPE","Bool invariant relation requires a Bool constant",rhs.span);
            append({left,{},rhs.literal->bits,*relation},e.span);return;
        }
        auto constant=range_constant(rhs,limits.mir.bigint_bits);
        if (!constant) fail("E_UNSUPPORTED","invariant constant must be a compile-time integer",rhs.span);
        if (type.is_big_integer()) {
            append({left,{},constant->bits,*relation},e.span);return;
        }
        if (!numeric::representable(*constant,type)) {
            // Compare in the mathematical integer domain rather than
            // truncating an out-of-range constant.
            auto width=type.bits+1;
            auto low=type.is_signed()?llvm::APInt::getSignedMinValue(type.bits).sext(width):llvm::APInt(width,0);
            bool below=signed_less(constant->bits,low);
            bool always=*relation==Relation::NotEqual ||
                (below && (*relation==Relation::Greater || *relation==Relation::GreaterEqual)) ||
                (!below && (*relation==Relation::Less || *relation==Relation::LessEqual));
            if (!always) fail("E_INVARIANT","structure invariant is impossible for field type "+type.display(),e.span);
            return;
        }
        append({left,{},numeric::convert_exact(*constant,type,rhs.span).bits,*relation},e.span);
    };
    for (const auto& clause:clauses) visit(visit,clause.condition,1);
    return result;
}
// Source identifiers cannot spell this key. Each initializer is a function
// in the declaration's lexical scope, including the owner's type parameters.
std::string initializer_key(const std::string& owner,const std::string& field) {
    return "<default:"+owner+"."+field+">";
}

std::string parameter_key(const std::string& owner,std::size_t index) {
    return "<parameter:"+std::to_string(index)+":"+owner+">";
}
std::string module_field_key(const std::string& owner,const std::string& field) {
    return "<module-field:"+owner+"."+field+">";
}

class TypeResolver {
    compiler_stack::Guard stack_;
    // Track explicit source size separately from the copies created by
    // nominal expansion. A wide dependency contributes its source width
    // once, even when a template repeats it exponentially.
    struct Expansion {
        std::size_t nodes{},direct{},dependency{};
        void check(const Span& span) const {
            // Exempt small trees and explicit fields. Apply the work
            // budget only to additional copies made by expansion.
            constexpr std::size_t small_tree=4096, amplification=64;
            const auto source=direct+dependency;
            if (nodes>source && (nodes-source>Limits{}.specialization_nodes ||
                (nodes>small_tree && (nodes-1)/amplification>=source)))
                fail("E_LIMIT","excessive by-value type expansion",span);
        }
    };
    std::map<std::string,std::size_t> source_width_;
    PublicApi* api_;
    Limits limits_;
    const SourceNamespaces* namespaces_;
    std::map<std::string_view,const ModuleSymbol*,std::less<>> symbols_;
    StructureDefinition pipeline_output_{"ProcessPipelineOutput",{
        {"statuses",Type::list(Type::named("ProcessStatus")),false,{"<core>",0,0}},
        {"stdout",Type::bytes(),false,{"<core>",0,0}},
        {"stderr",Type::bytes(),false,{"<core>",0,0}}},{"<core>",0,0}};
    StructureDefinition process_output_{"ProcessOutput",{
        {"status",Type::named("ProcessStatus"),false,{"<core>",0,0}},
        {"stdout",Type::bytes(),false,{"<core>",0,0}},
        {"stderr",Type::bytes(),false,{"<core>",0,0}}},{"<core>",0,0}};
    AliasDefinition exit_status_{"ExitStatus",Type::natural(8),true,{},{"<core>",0,0}};
    std::map<std::string,const StructureDefinition*> declarations_;
    std::map<std::string,const EnumDefinition*> enums_;
    std::map<std::string,const AliasDefinition*> aliases_;
    std::map<std::string,const InterfaceDefinition*> interfaces_;
    struct Contract { Signature signature; Span span; };
    struct InterfaceShape {
        std::map<std::string,Contract> methods;
        std::map<std::string,Type> ancestors;
    };
    std::map<std::string,InterfaceShape> interface_shapes_;
    std::vector<std::string> active_interfaces_;
    std::size_t interface_work_{};
    bool exported(std::string_view identity) const {
        auto found=symbols_.find(identity);
        return found!=symbols_.end() && found->second->exported;
    }
    void exposed_type(const Type& type,const Span& at) const {
        if (auto found=symbols_.find(type.nominal);found!=symbols_.end() && !found->second->exported)
            fail("E_VISIBILITY","public declaration exposes nonpublic type '"+type.nominal+"'",at,
                 {{"nonpublic declaration",found->second->span}});
        for (const auto& child:type.elements) exposed_type(child,at);
        for (const auto& child:type.type_arguments) exposed_type(child,at);
    }
    void exposed_signature(const Definition& def) const {
        exposed_type(def.result,def.span);
        for (const auto& parameter:def.parameters) exposed_type(parameter.type,parameter.span);
        for (const auto& generic:def.generic_parameters)
            for (const auto& constraint:generic.constraints) exposed_type(interface_type(constraint),constraint.span);
    }
    std::size_t interface_nodes_{};
    const Type* self_{};
    std::map<std::string,Type> resolved_;
    using Parameters=std::map<std::string,unsigned>;
    // Visit type declarations in dependency order. A long alias path can
    // denote a single scalar, so only measure the resulting expanded shape.
    void nominal(const std::string& root,const Span& site) {
        if (resolved_.contains(root)) return;
        struct Visit { std::string name; const Span* at; bool finish; };
        std::vector<Visit> pending{{root,&site,false}};
        std::set<std::string> active;
        std::vector<const Type*> todo;
        while (!pending.empty()) {
            auto visit=std::move(pending.back());
            pending.pop_back();
            const auto& name=visit.name;
            if (resolved_.contains(name)) continue;
            const StructureDefinition* decl=nullptr;
            const EnumDefinition* enumeration=nullptr;
            const AliasDefinition* alias=nullptr;
            if (auto i=declarations_.find(name);i!=declarations_.end()) decl=i->second;
            else if (auto i=enums_.find(name);i!=enums_.end()) enumeration=i->second;
            else if (auto i=aliases_.find(name);i!=aliases_.end()) alias=i->second;
            else fail("E_NAME","unknown type '"+name+"'",*visit.at);
            const auto& origin=decl?decl->span:enumeration?enumeration->span:alias->span;
            const auto& generics=decl?decl->generic_parameters:
                enumeration?enumeration->generic_parameters:alias->generic_parameters;
            if (visit.finish) {
                finish_nominal(name,origin,generics,decl,enumeration,alias);
                active.erase(name);
                continue;
            }
            if (!active.insert(name).second)
                fail("E_TYPE","recursive by-value nominal type '"+name+"' has no finite representation",*visit.at,
                     {{"type declared here",origin}});
            pending.push_back({name,visit.at,true});
            std::set<std::string_view> parameters;
            for (const auto& param:generics) parameters.insert(param.name);
            // Push in reverse evaluation order. The field and alias spans
            // belong to the immutable declarations and outlive the worklist.
            auto references=[&](const Type& raw,const Span& at) {
                todo.push_back(&raw);
                while (!todo.empty()) {
                    auto& t=*todo.back();
                    todo.pop_back();
                    if (t.kind==TypeKind::Named) {
                        if (parameters.contains(t.nominal) || t.nominal.empty()) continue;
                        auto identity=namespaces_?namespaces_->lookup(t.nominal,at):t.nominal;
                        if (!resolved_.contains(identity)) pending.push_back({std::move(identity),&at,false});
                    }
                    for (const auto& child:t.elements) todo.push_back(&child);
                    for (const auto& arg:t.type_arguments) todo.push_back(&arg);
                }
            };
            auto fields=[&](const auto& list) {
                for (auto i=list.rbegin();i!=list.rend();++i) references(i->type,i->span);
            };
            if (alias) references(alias->underlying,alias->span);
            else if (decl) fields(decl->fields);
            else for (auto i=enumeration->variants.rbegin();i!=enumeration->variants.rend();++i) fields(i->fields);
        }
    }
    void finish_nominal(const std::string& name,const Span& origin,const std::vector<GenericParameter>& generics,
                        const StructureDefinition* decl,const EnumDefinition* enumeration,const AliasDefinition* alias) {
        Expansion expansion{1,1};
        auto& nodes=expansion.nodes;
        Parameters parameters;
        std::map<std::string,Span> parameter_origins;
        std::vector<Type> arguments;
        for (const auto& param:generics) {
            if (!param.constraints.empty()) fail("E_UNSUPPORTED","constraints on generic data types are not implemented yet",param.span);
            auto [previous,added]=parameter_origins.emplace(param.name,param.span);
            if (param.name.empty() || param.name=="_") fail("E_NAME","invalid generic parameter name",param.span);
            if (!added) fail("E_NAME","duplicate generic parameter '"+param.name+"'",param.span,{{"previous parameter",previous->second}});
            type_budget(2,nodes,param.span);
            auto index=static_cast<unsigned>(arguments.size());
            parameters.emplace(param.name,index); arguments.push_back(Type::generic_parameter(index));
        }
        auto fields_of=[&](const std::vector<FieldDefinition>& source,std::vector<std::string>& fields,
                           std::vector<Type>& types,std::vector<bool>* mut,std::size_t depth) {
            std::map<std::string,Span> seen;
            for (const auto& field:source) {
                if (field.name.empty() || field.name=="_") fail("E_NAME","field requires a name",field.span);
                auto [prev,added]=seen.emplace(field.name,field.span);
                if (!added) fail("E_NAME","duplicate field '"+field.name+"'",field.span,{{"previous field",prev->second}});
                fields.push_back(field.name);
                types.push_back(type(field.type,field.span,depth,expansion,parameters));
                if (mut) mut->push_back(field.mutable_field);
                else if (field.mutable_field) fail("E_HIR","enum payload fields are immutable",field.span);
            }
        };
        Type shape;
        if (alias) {
            const auto& definition=*alias;
            // Only a distinct type introduces its own node in the shape.
            if (!definition.distinct) nodes=0;
            auto base=type(definition.underlying,definition.span,definition.distinct?2:1,expansion,parameters);
            if (definition.distinct) {
                std::optional<IntegerRange> bounds;
                if (definition.constraint) {
                    if (parameters.contains("value"))
                        fail("E_NAME","generic parameter 'value' conflicts with contextual where value",definition.span,
                            {{"where declared here",definition.constraint_span}});
                    if (symbolic(base)) fail("E_UNSUPPORTED","where interval constraints require a concrete integer underlying type",definition.constraint_span);
                    check_type(base,limits_,definition.span);
                    bounds=interval(base,*definition.constraint,limits_,definition.constraint_span);
                }
                shape=Type::distinct(name,std::move(base),std::move(bounds));
            } else {
                if (definition.constraint) fail("E_HIR","transparent alias cannot have a where constraint",definition.constraint_span);
                shape=std::move(base);
            }
        } else if (decl) {
            std::vector<std::string> fields;
            std::vector<Type> types;
            std::vector<bool> mut;
            fields_of(decl->fields,fields,types,&mut,2);
            shape=Type::structure(name,std::move(fields),std::move(types),std::move(mut));
            shape.invariants=field_invariants(shape,decl->invariants,limits_);
        } else {
            std::vector<std::string> variants;
            std::vector<std::vector<std::string>> fields;
            std::vector<std::vector<Type>> payloads;
            std::map<std::string,Span> seen;
            for (const auto& variant:enumeration->variants) {
                if (variant.name.empty() || variant.name=="_") fail("E_NAME","variant requires a name",variant.span);
                auto [prev,added]=seen.emplace(variant.name,variant.span);
                if (!added) fail("E_NAME","duplicate enum variant '"+variant.name+"'",variant.span,{{"previous variant",prev->second}});
                type_budget(2,nodes,variant.span);
                variants.push_back(variant.name); fields.emplace_back(); payloads.emplace_back();
                fields_of(variant.fields,fields.back(),payloads.back(),nullptr,3);
            }
            if (variants.empty()) fail("E_TYPE","enum requires at least one variant",origin);
            shape=Type::sum(name,std::move(variants),std::move(fields),std::move(payloads));
        }
        if (!alias || alias->distinct) shape.type_arguments=std::move(arguments);
        if (exported(name)) exposed_type(shape,origin);
        // Validate even unused templates using a finite representative
        // substitution; actual specializations are individually checked.
        if (generics.empty()) check_type(shape,limits_,origin);
        else (void)concrete_type(shape,std::vector<Type>(generics.size(),Type::unit()),limits_,origin,true);
        source_width_[name]=std::max(expansion.direct,expansion.dependency);
        resolved_.emplace(name,std::move(shape));
    }
    Type type(const Type& raw,const Span& span,std::size_t depth,Expansion& expansion,const Parameters& params) {
        stack_.check();
        ++expansion.direct;
        auto& nodes=expansion.nodes;
        if (raw.kind==TypeKind::Named) {
            if (raw.nominal.empty() || raw.extent || raw.bits || raw.overflow!=OverflowPolicy::Checked || !raw.elements.empty() ||
                !raw.fields.empty() || !raw.mutable_fields.empty() || !raw.variant_fields.empty() || raw.range || !raw.invariants.empty())
                fail("E_HIR","malformed named type reference",span);
            if (self_ && raw.nominal=="Self") {
                if (!raw.type_arguments.empty()) fail("E_TYPE","Self is not a type constructor",span);
                measure_type(*self_,depth,nodes,span);
                return *self_;
            }
            if (auto p=params.find(raw.nominal);p!=params.end()) {
                if (!raw.type_arguments.empty()) fail("E_TYPE","generic parameter '"+raw.nominal+"' is not a type constructor",span);
                type_budget(depth,nodes,span);
                return Type::generic_parameter(p->second);
            }
            std::vector<Type> args;
            args.reserve(raw.type_arguments.size());
            Expansion arguments;
            for (const auto& arg:raw.type_arguments) args.push_back(type(arg,span,depth+1,arguments,params));
            auto identity=namespaces_?namespaces_->lookup(raw.nominal,span):raw.nominal;
            auto found=resolved_.find(identity);
            if (found==resolved_.end()) fail("E_NAME","unknown type '"+identity+"'",span);
            const auto& shape=found->second;
            auto arity=shape.type_arguments.size();
            if (auto alias=aliases_.find(identity);alias!=aliases_.end()) arity=alias->second->generic_parameters.size();
            if (args.size()!=arity)
                fail("E_TYPE","type "+raw.nominal+" expects "+std::to_string(arity)+" generic arguments",span);
            expansion.direct+=arguments.direct;
            expansion.dependency=std::max({expansion.dependency,arguments.dependency,source_width_[identity]});
            if (args.empty()) {
                measure_type(shape,depth,nodes,span);
                expansion.check(span);
                return shape;
            }
            // Transparent aliases such as Identity[T] = T do not create
            // a new node. A single argument was already checked and measured.
            if (shape.kind==TypeKind::GenericParam && shape.bits==0 && args.size()==1) {
                nodes+=arguments.nodes;
                expansion.check(span);
                return std::move(args.front());
            }
            LocalArguments local(args);
            std::size_t measured=0;
            measure_substitution(shape,args,depth,measured,span,&local);
            nodes+=measured;
            expansion.check(span);
            return substitute(shape,args,depth,measured,span,&local);
        }
        type_budget(depth,nodes,span);
        for (std::size_t i=0;i<raw.invariants.size();++i) type_budget(depth,nodes,span);
        Type out{raw.kind,raw.bits,raw.overflow,{},raw.fields,raw.nominal,raw.mutable_fields,raw.variant_fields,{},raw.range,raw.invariants,raw.extent,raw.callable_modes,raw.callable_effects};
        for (const auto& child:raw.elements) out.elements.push_back(type(child,span,depth+1,expansion,params));
        for (const auto& arg:raw.type_arguments) out.type_arguments.push_back(type(arg,span,depth+1,expansion,params));
        return out;
    }
    Type type(const Type& raw,const Span& span,const Parameters& params) {
        Expansion expansion;
        auto result=type(raw,span,1,expansion,params);
        if (params.empty()) check_type(result,limits_,span);
        else (void)concrete_type(result,std::vector<Type>(params.size(),Type::unit()),limits_,span,true);
        return result;
    }
    void expression(Expr& e,std::size_t nesting,const Parameters& params) {
        if (nesting>limits_.nesting) fail("E_LIMIT","HIR nesting budget exceeded",e.span);
        if (e.target) e.target=type(*e.target,e.span,params);
        for (auto& arg:e.specialization) arg=type(arg,e.span,params);
        for (auto& arg:e.owner_specialization) arg=type(arg,e.span,params);
        for (auto& child:e.args) expression(child,nesting+1,params);
    }
    void statement(Stmt& s,std::size_t nesting,const Parameters& params) {
        if (nesting>limits_.nesting) fail("E_LIMIT","HIR nesting budget exceeded",s.span);
        if (s.annotation) s.annotation=type(*s.annotation,s.span,params);
        for (auto& step:s.target_path) if (step.index) expression(*step.index,nesting+1,params);
        for (auto& e:s.expressions) expression(e,nesting+1,params);
        for (auto& child:s.body) statement(child,nesting+1,params);
        for (auto& child:s.alternate) statement(child,nesting+1,params);
        for (auto& arm:s.cases) {
            if (arm.guard) expression(*arm.guard,nesting+1,params);
            for (auto& child:arm.body) statement(child,nesting+1,params);
        }
    }
    void add_enum(const EnumDefinition& decl) {
        if (decl.name.empty() || decl.name=="_") fail("E_NAME","enum requires a name",decl.span);
        if (auto found=declarations_.find(decl.name);found!=declarations_.end())
            fail("E_NAME","duplicate type '"+decl.name+"'",decl.span,{{"previous declaration",found->second->span}});
        if (auto found=aliases_.find(decl.name);found!=aliases_.end())
            fail("E_NAME","duplicate type '"+decl.name+"'",decl.span,{{"previous declaration",found->second->span}});
        auto [prev,added]=enums_.emplace(decl.name,&decl);
        if (!added) fail("E_NAME","duplicate enum '"+decl.name+"'",decl.span,{{"previous declaration",prev->second->span}});
    }
    static std::vector<std::string> names(const std::vector<GenericParameter>& parameters) {
        std::vector<std::string> result;
        for (const auto& p:parameters) result.push_back(p.name);
        return result;
    }
    const InterfaceDefinition& interface_decl(const InterfaceRef& ref) const {
        auto found=interfaces_.find(ref.name);
        if (found==interfaces_.end()) fail("E_INTERFACE","unknown interface '"+ref.name+"'",ref.span);
        return *found->second;
    }
    InterfaceRef normalize_ref(const InterfaceRef& ref,const Parameters& params) {
        InterfaceRef result{namespaces_?namespaces_->lookup(ref.name,ref.span):ref.name,ref.span};
        const auto& declaration=interface_decl(result);
        if (ref.arguments.size()!=declaration.generic_parameters.size())
            fail("E_INTERFACE","interface '"+ref.name+"' expects "+std::to_string(declaration.generic_parameters.size())+" type arguments",ref.span);
        for (const auto& arg:ref.arguments) result.arguments.push_back(type(arg,ref.span,params));
        return result;
    }
    void interface_tick(const Span& span,std::size_t amount=1) {
        if (interface_work_>limits_.interface_checks || amount>limits_.interface_checks-interface_work_)
            fail("E_LIMIT","interface contract expansion exceeds implementation budget",span);
        interface_work_+=amount;
    }
    void interface_charge(const Signature& signature,const Span& span,const std::vector<Type>* arguments=nullptr) {
        auto charge=[&](const Type& type) {
            std::size_t nodes=0;
            if (arguments) measure_substitution(type,*arguments,1,nodes,span);
            else measure_type(type,1,nodes,span);
            if (interface_nodes_>limits_.interface_nodes || nodes>limits_.interface_nodes-interface_nodes_)
                fail("E_LIMIT","interface contract storage/expansion exceeds implementation budget",span);
            interface_nodes_+=nodes;
        };
        charge(signature.result);
        for (const auto& p:signature.parameters) charge(p);
        auto expression=[&](auto&& self,const Expr& e)->void {
            if (interface_nodes_>=limits_.interface_nodes) fail("E_LIMIT","interface contract storage/expansion exceeds implementation budget",span);
            ++interface_nodes_;
            if (e.target) charge(*e.target);
            for (const auto& t:e.specialization) charge(t);
            for (const auto& t:e.owner_specialization) charge(t);
            if (e.literal) charge(e.literal->type);
            for (const auto& child:e.args) self(self,child);
        };
        for (const auto& clause:signature.preconditions) expression(expression,clause);
        for (const auto& clause:signature.postconditions) expression(expression,clause);
    }
    static bool receiver(const Definition& f) {
        for (std::size_t i=0;i<f.parameters.size();++i) if (f.parameters[i].name=="self") {
            if (i!=0) fail("E_INTERFACE","self must be the first parameter of a method",f.parameters[i].span);
            return true;
        }
        return false;
    }
    const InterfaceShape& interface_shape(const InterfaceRef& ref) {
        if (auto found=interface_shapes_.find(ref.name);found!=interface_shapes_.end()) return found->second;
        const auto& decl=interface_decl(ref);
        if (std::find(active_interfaces_.begin(),active_interfaces_.end(),ref.name)!=active_interfaces_.end())
            fail("E_INTERFACE","cyclic interface inheritance involving '"+ref.name+"'",ref.span,{{"interface declared here",decl.span}});
        if (active_interfaces_.size()>=maximum_interface_depth) fail("E_LIMIT","interface inheritance exceeds depth budget",ref.span);
        active_interfaces_.push_back(ref.name);
        if (decl.methods.empty()) fail("E_INTERFACE","interface requires at least one method signature",decl.span);
        InterfaceShape result;
        auto merge=[&](const std::string& name,const Contract& contract) {
            interface_tick(contract.span);
            if (auto old=result.methods.find(name);old!=result.methods.end()) {
                auto first=old->second.signature,second=contract.signature;
                first.effect_upper.reset();second.effect_upper.reset();
                if (first!=second)
                    fail("E_INTERFACE","conflicting inherited contracts for method '"+name+"'",contract.span,{{"other contract",old->second.span}});
                if (contract.signature.effect_upper) {
                    auto& bound=old->second.signature.effect_upper;
                    bound=bound?static_cast<EffectMask>(*bound&*contract.signature.effect_upper):*contract.signature.effect_upper;
                }
            } else {
                interface_charge(contract.signature,contract.span);
                result.methods.emplace(name,contract);
            }
        };
        Parameters params{{"Self",0}};
        std::map<std::string,Span> generic_origins;
        for (const auto& p:decl.generic_parameters) {
            if (p.name=="Self" || p.name.empty() || p.name=="_")
                fail("E_NAME","invalid interface generic parameter '"+p.name+"'",p.span,{{"interface declared here",decl.span}});
            if (!p.constraints.empty()) fail("E_UNSUPPORTED","constraints on interface parameters are not implemented yet",p.span);
            auto [prior,added]=generic_origins.emplace(p.name,p.span);
            if (!added) fail("E_NAME","duplicate interface generic parameter '"+p.name+"'",p.span,{{"first parameter",prior->second}});
            params.emplace(p.name,static_cast<unsigned>(params.size()));
        }
        if (params.size()>UINT32_MAX) fail("E_LIMIT","too many interface generic parameters",decl.span);
        std::map<std::string,Span> parents;
        auto ancestor=[&](Type ref,const Span& span) {
            interface_tick(span);
            auto key=ref.str();
            if (!result.ancestors.contains(key)) {
                // Account type arguments before retaining inherited identities.
                Signature shape{{},ref};
                interface_charge(shape,span);
                result.ancestors.emplace(std::move(key),std::move(ref));
            }
        };
        for (const auto& raw_parent:decl.parents) {
            auto parent=normalize_ref(raw_parent,params);
            auto ref=interface_type(parent);
            if (exported(decl.name)) exposed_type(ref,parent.span);
            auto [old,added]=parents.emplace(ref.str(),parent.span);
            if (!added) fail("E_INTERFACE","duplicate parent interface '"+ref.display()+"'",parent.span,{{"first parent",old->second}});
            const auto& shape=interface_shape(parent);
            std::vector<Type> substitutions{Type::generic_parameter(0)};
            substitutions.insert(substitutions.end(),parent.arguments.begin(),parent.arguments.end());
            ancestor(std::move(ref),parent.span);
            for (const auto& [key,base]:shape.ancestors) {
                (void)key;
                std::size_t nodes=0;
                ancestor(substitute(base,substitutions,1,nodes,parent.span),parent.span);
            }
            for (const auto& [name,contract]:shape.methods) {
                interface_charge(contract.signature,contract.span,&substitutions);
                merge(name,{substitute_contract(contract.signature,substitutions,contract.span),contract.span});
            }
        }
        std::map<std::string,Span> own;
        for (const auto& method:decl.methods) {
            if (method.entry_attribute || method.implicit_script) fail("E_ENTRY","entry cannot decorate an interface method",method.entry_attribute.value_or(method.span));
            if (!method.body.empty() || !method.generic_parameters.empty())
                fail("E_UNSUPPORTED","only non-generic signature-only interface methods are implemented",method.span);
            auto [prior,added]=own.emplace(method.name,method.span);
            if (!added) fail("E_INTERFACE","duplicate interface method '"+method.name+"'",method.span,{{"first method",prior->second}});
            Signature sig;
            sig.receiver=receiver(method);
            parameter_modes(sig,method.parameters);
            sig.effect_upper=method.effect_upper;
            validate_effect_contract(method);
            sig.result=type(method.result,method.span,params);
            std::map<std::string,Span> names;
            for (const auto& p:method.parameters) {
                auto [previous,unique]=names.emplace(p.name,p.span);
                if (p.name.empty() || p.name=="_") fail("E_NAME","method parameter requires a name",p.span);
                if (params.contains(p.name)) fail("E_NAME","method parameter shadows an interface type parameter '"+p.name+"'",p.span);
                if (!unique) fail("E_NAME","duplicate method parameter '"+p.name+"'",p.span,{{"first parameter",previous->second}});
                sig.names.push_back(p.name);
                sig.parameters.push_back(type(p.type,p.span,params));
                check_share_parameter(p,sig.parameters.back(),sig.receiver && sig.parameters.size()==1);
            }
            if (exported(decl.name)) {
                exposed_type(sig.result,method.span);
                for (std::size_t i=0;i<sig.parameters.size();++i) exposed_type(sig.parameters[i],method.parameters[i].span);
            }
            if (sig.receiver && sig.parameters[0]!=Type::generic_parameter(0))
                fail("E_INTERFACE","interface receiver must have type Self",method.parameters[0].span);
            auto contract=method;
            for (auto& clause:contract.preconditions) expression(clause.condition,1,params);
            for (auto& clause:contract.postconditions) expression(clause.condition,1,params);
            if (!contract.postconditions.empty() && params.contains("result"))
                fail("E_NAME","interface parameter 'result' conflicts with the ensures result binding",decl.span,
                     {{"ensures declared here",contract.postconditions.front().span}});
            if (namespaces_) if (auto* scope=namespaces_->file(contract.span.file)) contract.contract_domain=scope->module;
            contract_metadata(contract,sig,limits_);
            merge(method.name,{std::move(sig),method.span});
        }
        active_interfaces_.pop_back();
        return interface_shapes_.emplace(ref.name,std::move(result)).first->second;
    }
    static bool short_result(const Type& result) {
        return result.kind==TypeKind::Named && result.nominal=="Result" && result.type_arguments.size()==1;
    }
    void normalize(Definition& f,std::optional<Type> contract_error=std::nullopt) {
        if (namespaces_) if (auto* scope=namespaces_->file(f.span.file)) f.contract_domain=scope->module;
        Parameters params;
        std::map<std::string,Span> origins;
        if (f.generic_parameters.size()>UINT32_MAX) fail("E_LIMIT","too many generic parameters",f.span);
        for (const auto& generic:f.generic_parameters) {
            if (generic.name.empty() || generic.name=="_") fail("E_NAME","invalid generic parameter name",generic.span);
            if (self_ && generic.name=="Self") fail("E_NAME","generic parameter cannot shadow Self in a method",generic.span);
            auto [prior,added]=origins.emplace(generic.name,generic.span);
            if (!added) fail("E_NAME","duplicate generic parameter '"+generic.name+"'",generic.span,{{"previous parameter",prior->second}});
            params.emplace(generic.name,static_cast<unsigned>(params.size()));
        }
        for (auto& generic:f.generic_parameters)
            for (auto& constraint:generic.constraints) constraint=normalize_ref(constraint,params);
        auto normalize_reader=[&](Type& t,const Span& at) {
            if (t.kind!=TypeKind::Named || t.nominal!="Reader" || params.contains("Reader") ||
                declarations_.contains("Reader") || aliases_.contains("Reader") || enums_.contains("Reader") ||
                (namespaces_ && namespaces_->lookup("Reader",at)!="Reader")) return false;
            if (t.type_arguments.size()!=1) fail("E_TYPE","expected Reader[Text] or Reader[Bytes]",at);
            auto item=type(t.type_arguments[0],at,params);
            if (!item.is_blob() && item.kind!=TypeKind::GenericParam)
                fail("E_TYPE","Reader expects Text, Bytes or a type parameter",at);
            t=Type::reader_of(std::move(item));
            return true;
        };
        auto& result=f.result;
        if (short_result(result)) {
            result.type_arguments.push_back(Type::sum(pending_cause,{"Pending"},{{}},{{}}));
        }
        if (result.kind==TypeKind::Named && !params.contains(result.nominal) &&
            ((result.nominal=="Option" && result.type_arguments.size()==1) ||
             (result.nominal=="Result" && result.type_arguments.size()==2)) &&
            normalize_reader(result.type_arguments[0],f.span)) {
            auto reader=result.type_arguments[0];
            result=result.nominal=="Option"?Type::option(reader):
                Type::result(reader,type(result.type_arguments[1],f.span,params));
        } else if (!normalize_reader(result,f.span)) result=type(result,f.span,params);
        // The interface error is already normalized in the owner's generic
        // parameter space. Do not resolve its names in the method's scope.
        if (contract_error && pending_result(result))
            result=Type::result(result.type_arguments[0],std::move(*contract_error));
        if (pending_result(result) && result.returns_reader())
            fail("E_INFER","reader transfer requires an explicit Result[T, E]",f.span);
        if (result.returns_reader() && f.entry_attribute) fail("E_ACCESS","an entry point cannot transfer a reader",f.span);
        for (auto& p:f.parameters) {
            if (!normalize_reader(p.type,p.span)) p.type=type(p.type,p.span,params);
            else if (p.mode!=ParameterMode::Inout) fail("E_ACCESS","a Reader parameter requires inout",p.span);
        }
        for (auto& [_,value]:f.parameter_defaults) expression(value,1,params);
        for (auto& clause:f.preconditions) expression(clause.condition,1,params);
        for (auto& clause:f.postconditions) expression(clause.condition,1,params);
        for (auto& s:f.body) statement(s,1,params);
    }
    struct Impl { Type target; InterfaceRef interface; Span span; std::vector<GenericParameter> generics{}; };
    using MethodFamilies=std::map<std::string,std::vector<std::string>>;
    void methods(const Program& program,std::vector<Definition>& normalized,std::vector<Impl>& implementations,
                 MethodFamilies& families,std::set<std::string>& exported_inference) {
        struct Member { Type target; Span span; };
        std::map<std::string,std::vector<Member>> members;
        std::map<std::string,Span> impls;
        std::vector<const MethodGroup*> groups;
        for (const auto& group:core_iteration_program().method_groups) groups.push_back(&group);
        for (const auto& group:core_methods_program().method_groups) groups.push_back(&group);
        for (const auto& group:program.method_groups) groups.push_back(&group);
        for (const auto* group_ptr:groups) {
            const auto& group=*group_ptr;
            if (group.methods.empty()) fail("E_INTERFACE","method group requires a method declaration",group.span);
            Parameters parameters;
            for (const auto& p:group.generic_parameters) {
                if (p.name=="Self" || p.name.empty() || p.name=="_")
                    fail("E_NAME","invalid owner generic parameter '"+p.name+"'",p.span,{{"method group declared here",group.span}});
                if (!parameters.emplace(p.name,static_cast<unsigned>(parameters.size())).second)
                    fail("E_NAME","duplicate owner generic parameter '"+p.name+"'",p.span);
            }
            if (parameters.size()>UINT32_MAX) fail("E_LIMIT","too many owner generic parameters",group.span);
            auto target=type(group.target,group.span,parameters);
            if (namespaces_) if (const auto* scope=namespaces_->file(group.span.file)) {
                auto prefix=scope->module.empty()?std::string{}:module_identity(scope->module,"");
                if (!nominal_family(target) || !target.nominal.starts_with(prefix) ||
                    target.nominal.find("::",prefix.size())!=std::string::npos)
                    fail("E_MODULE","method groups in a module must target a nominal type declared in that module",group.span);
            }
            if (!parameters.empty()) {
                if (!nominal_family(target) || target.type_arguments.empty())
                    fail("E_UNSUPPORTED","generic method groups currently require a nominal parameterized owner",group.span);
                std::vector<bool> inferable(parameters.size());
                auto visit=[&](auto&& self,const Type& t)->void {
                    if (t.kind==TypeKind::GenericParam && t.bits<inferable.size()) inferable[t.bits]=true;
                    for (const auto& child:t.type_arguments) self(self,child);
                    if (!nominal_family(t)) for (const auto& child:t.elements) self(self,child);
                };
                for (const auto& arg:target.type_arguments) visit(visit,arg);
                for (std::size_t i=0;i<inferable.size();++i)
                    if (!inferable[i]) fail("E_INFER","owner parameter '"+group.generic_parameters[i].name+"' cannot be inferred from receiver type",group.generic_parameters[i].span);
            }
            self_=&target;
            auto owner_generics=group.generic_parameters;
            for (auto& generic:owner_generics)
                for (auto& constraint:generic.constraints) constraint=normalize_ref(constraint,parameters);
            const InterfaceShape* contract=nullptr;
            std::vector<Type> contract_arguments;
            if (group.interface) {
                auto ref=normalize_ref(*group.interface,parameters);
                contract=&interface_shape(ref);
                contract_arguments.push_back(target);
                contract_arguments.insert(contract_arguments.end(),ref.arguments.begin(),ref.arguments.end());
                auto [prior,added]=impls.emplace(conformance_key(target,interface_type(ref).str()),group.span);
                if (!added) fail("E_INTERFACE","duplicate implementation of '"+interface_type(ref).display()+"' for "+target.display(),group.span,{{"first implementation",prior->second}});
                if (api_ && api_->exports.contains(target.nominal) && exported(ref.name)) {
                    auto& item=api_->items[target.str()+" implements "+interface_type(ref).str()];
                    item.kind="implementation";
                    item.signature.result=interface_type(ref);
                    item.signature.owner_target=target;
                    for (const auto& generic:owner_generics) {
                        auto& constraints=item.signature.constraints.emplace_back();
                        for (const auto& constraint:generic.constraints) constraints.push_back(interface_type(constraint));
                    }
                }
                implementations.push_back({target,std::move(ref),group.span,owner_generics});
            }
            for (auto method:group.methods) {
                if (method.entry_attribute || method.implicit_script) fail("E_ENTRY","entry cannot decorate a method",method.entry_attribute.value_or(method.span));
                const auto name=method.name;
                auto family=nominal_family(target)?family_method_key(target,name):member_key(target,name);
                auto& candidates=members[family];
                for (const auto& prior:candidates) {
                    interface_tick(method.span);
                    if (may_overlap(target,prior.target))
                        fail("E_INTERFACE","overlapping method '"+name+"' for "+target.display(),method.span,{{"competing method",prior.span}});
                }
                interface_charge(Signature{{},target},method.span);
                candidates.push_back({target,method.span});
                if (contract && !contract->methods.contains(name))
                    fail("E_INTERFACE","method '"+name+"' is not in the implemented interface",method.span);
                if (contract) {
                    const auto& required=contract->methods.at(name);
                    if (required.signature.effect_upper) {
                        auto bound=*required.signature.effect_upper;
                        if (method.effect_upper && (*method.effect_upper&~bound))
                            fail("E_INTERFACE","method '"+name+"' declares a broader effect bound than its interface",method.effect_span,
                                {{"required method",required.span}});
                        if (!method.effect_upper) {method.effect_upper=bound;method.effect_span=required.span;}
                    }
                }
                method.receiver=receiver(method);
                if (method.receiver && target.is_fixed_number() && (name=="to_le_bytes" || name=="to_be_bytes"))
                    fail("E_INTERFACE","core numeric byte conversion cannot be overridden",method.span);
                if (method.receiver && target.is_integer() && name=="try_as")
                    fail("E_INTERFACE","integer try_as is a core exact-conversion method and cannot be overridden",method.span);
                if (method.receiver && target.is_blob() &&
                    (name=="byte_length" || name=="join" || name=="get" || name=="try_slice" ||
                     (target.is_text() && (name=="scalar_length" || name=="trim_byte_range" || name=="next_field_byte_range" || name=="encode_utf8" || name=="parse_float")) ||
                     (!target.is_text() && (name=="decode_utf8" || name=="count_byte" || name=="find" || name=="find_any" || name=="skip_any" || name=="to_array" || name=="read_le" || name=="read_be" || name=="read_le_at" || name=="read_be_at"))))
                    fail("E_INTERFACE","core Text/Bytes operation cannot be overridden",method.span);
                if (method.receiver && target.is_shared() && name=="get")
                    fail("E_INTERFACE","core Shared.get cannot be overridden",method.span);
                if (method.receiver && target.is_collection() && (name=="get" || name=="length" || name=="try_slice" || (target.is_list() && (name=="append" || name=="to_array")) ||
                    (target.is_array() && target.sequence_element()==Type::natural(8) && name=="to_bytes")))
                    fail("E_INTERFACE","core Array operation cannot be overridden",method.span);
                if (method.receiver && target.is_float() && name=="to_text")
                    fail("E_INTERFACE","core Float.to_text cannot be overridden",method.span);
                if (method.receiver && target.is_char() && (name=="code_point" || name=="to_text"))
                    fail("E_INTERFACE","core Char operation cannot be overridden",method.span);
                if (!method.receiver && (target.kind==TypeKind::Struct || target.is_distinct()) && name=="try_create")
                    fail("E_INTERFACE","try_create is a core nominal constructor and cannot be overridden",method.span);
                method.owner_parameters=group.generic_parameters.size();
                method.generic_parameters.insert(method.generic_parameters.begin(),owner_generics.begin(),owner_generics.end());
                std::optional<Type> contract_error;
                if (contract && short_result(method.result)) {
                    const auto& required=contract->methods.at(name);
                    const auto& schema=required.signature.result;
                    interface_charge(Signature{{},schema},required.span,&contract_arguments);
                    std::size_t nodes=0;
                    auto result=substitute(schema,contract_arguments,1,nodes,required.span);
                    if (!result.is_result())
                        fail("E_INTERFACE","Result[T] requires a Result-returning interface method",method.span,
                            {{"required method",required.span}});
                    contract_error=std::move(result.type_arguments[1]);
                }
                normalize(method,std::move(contract_error));
                if (exported(target.nominal)) exposed_signature(method);
                if (method.receiver && method.parameters[0].type!=target)
                    fail("E_INTERFACE","method receiver must have type "+target.display(),method.parameters[0].span);
                if (!method.receiver && !(nominal_family(target) || target.kind==TypeKind::Bool || target.kind==TypeKind::Unit || target.is_big_integer()))
                    fail("E_UNSUPPORTED","associated functions currently require a named or scalar type",method.span);
                if (!method.receiver && target.is_sum() && std::find(target.fields.begin(),target.fields.end(),name)!=target.fields.end())
                    fail("E_INTERFACE","associated method conflicts with enum variant '"+name+"'",method.span);
                if (name=="close" && target.kind==TypeKind::Struct && declarations_.contains(target.nominal) &&
                    declarations_.at(target.nominal)->resource) {
                    if (!method.receiver || method.parameters.size()!=1 || method.parameters.front().mode!=ParameterMode::Take ||
                        (method.result!=Type::unit() && !(method.result.is_result() && method.result.type_arguments[0]==Type::unit())))
                        fail("E_RESOURCE","resource close requires (take self: Self) -> Unit or Result[Unit, E]",method.span);
                    method.resource_close=true;
                }
                method.name=method.receiver?member_key(target,name):associated_key(target,name);
                if (api_ && api_->exports.contains(target.nominal))
                    api_->items[method.name].kind=method.receiver?"method":"associated function";
                if (pending_result(method.result) && exported(target.nominal)) exported_inference.insert(method.name);
                if (method.owner_parameters) {
                    method.owner_target=target;
                    families[family].push_back(method.name);
                }
                normalized.push_back(std::move(method));
            }
            self_=nullptr;
        }
    }
    void verify_implementations(const std::vector<Impl>& implementations,Signatures& signatures,
                                EffectRequirements& requirements,Specializations& demands,
                                std::map<std::string,std::vector<GenericEffectRequirement>>& generic_requirements) {
        std::size_t proof_work=0;
        auto effect_proof=[&](const BoundMethod& method,EffectMask upper,const Span& span) {
            record_effect_proof(method,upper,span,requirements,demands,limits_);
        };
        for (const auto& impl:implementations) {
            const auto& shape=interface_shapes_.at(impl.interface.name);
            std::vector<Type> substitutions{impl.target};
            substitutions.insert(substitutions.end(),impl.interface.arguments.begin(),impl.interface.arguments.end());
            for (const auto& [name,contract]:shape.methods) {
                interface_tick(impl.span);
                interface_charge(contract.signature,contract.span,&substitutions);
                auto expected=substitute_contract(contract.signature,substitutions,contract.span);
                auto actual=find_method(signatures,impl.target,name,impl.span,[](const auto&,const auto&){},expected.receiver,&proof_work,limits_.interface_checks);
                if (!actual)
                    fail("E_INTERFACE","implementation of '"+interface_type(impl.interface).display()+"' for "+impl.target.display()+" is missing method '"+name+"'",impl.span,{{"required method",contract.span}});
                if (actual->signature->type_parameters.size()!=actual->owner_arguments.size() ||
                    !method_contract_compatible(owner_contract(*actual,contract.span),expected))
                    fail("E_INTERFACE","method '"+name+"' does not match interface '"+interface_type(impl.interface).display()+"' for "+impl.target.display(),impl.span,{{"required method",contract.span}});
                if (expected.effect_upper) {
                    if (impl.generics.empty() || actual->owner_arguments.empty())
                        effect_proof(*actual,*expected.effect_upper,contract.span);
                    else if (!actual->signature->effect_upper) {
                        // An explicit generic impl may select a method from
                        // an independent, broader extend family. Bind the
                        // promise to the matching owner argument pattern;
                        // do not silently enforce it on unrelated instances.
                        auto& rules=generic_requirements[actual->key];
                        interface_tick(contract.span);
                        for (const auto& pattern:actual->owner_arguments) {
                            std::size_t nodes=0;measure_type(pattern,1,nodes,contract.span);
                            interface_tick(contract.span,nodes);
                            if (interface_nodes_>limits_.interface_nodes || nodes>limits_.interface_nodes-interface_nodes_)
                                fail("E_LIMIT","generic effect proof storage exceeds interface budget",contract.span);
                            interface_nodes_+=nodes;
                        }
                        std::vector<std::vector<Type>> constraints(impl.generics.size());
                        for (std::size_t i=0;i<impl.generics.size();++i) for (const auto& bound:impl.generics[i].constraints) {
                            auto ref=interface_type(bound);
                            std::size_t nodes=0;measure_type(ref,1,nodes,contract.span);
                            interface_tick(contract.span,nodes);
                            if (interface_nodes_>limits_.interface_nodes || nodes>limits_.interface_nodes-interface_nodes_)
                                fail("E_LIMIT","generic effect proof storage exceeds interface budget",contract.span);
                            interface_nodes_+=nodes;
                            constraints[i].push_back(std::move(ref));
                        }
                        rules.push_back({actual->owner_arguments,impl.generics.size(),std::move(constraints),*expected.effect_upper,contract.span});
                    }
                }
                // A generic implementation must guarantee all requirements
                // of the selected method family from its own declared bounds.
                for (std::size_t i=0;i<actual->signature->constraints.size();++i) {
                    for (const auto& constraint:actual->signature->constraints[i]) {
                        auto& target=actual->owner_arguments.at(i);
                        if (impl.generics.empty()) {
                            auto required=instantiate_interface(constraint,actual->owner_arguments,limits_,impl.span);
                            require_conformance(signatures,target,required,limits_,impl.span,proof_work,[](const auto&,const auto&){},0,effect_proof);
                        } else {
                            std::size_t nodes=0;
                            auto required=substitute(constraint,actual->owner_arguments,1,nodes,impl.span);
                            if (target.kind!=TypeKind::GenericParam || target.bits>=impl.generics.size())
                                fail("E_UNSUPPORTED","constrained nested owner proof requires symbolic interface solving",impl.span);
                            const auto& bounds=impl.generics[target.bits].constraints;
                            if (std::none_of(bounds.begin(),bounds.end(),[&](const auto& bound){return interface_type(bound)==required;}))
                                fail("E_INTERFACE","generic implementation does not guarantee required constraint '"+required.display()+"'",impl.span);
                        }
                    }
                }
            }
            // Generic impls are validated symbolically here; concrete
            // conformance is derived through the same method-family proof
            // as a structural implementation, including owner constraints.
            if (!impl.generics.empty()) continue;
            Signature marker{{},impl.target,{},true};
            signatures.try_emplace(conformance_key(impl.target,interface_type(impl.interface).str()),marker);
            for (const auto& [key,ancestor]:shape.ancestors) {
                (void)key;
                auto ref=instantiate_interface(ancestor,substitutions,limits_,impl.span);
                signatures.try_emplace(conformance_key(impl.target,ref.str()),marker);
            }
        }
    }
public:
    static const std::vector<EnumDefinition>& builtin_enums() {
        const Span core{"<core>",0,0};
        static const std::vector<EnumDefinition> definitions={
            {"Option",{{"None",{},core},{"Some",{{"value",Type::named("T"),false,core}},core}},core,{{"T",core}}},
            {"Result",{{"Ok",{{"value",Type::named("T"),false,core}},core},{"Err",{{"error",Type::named("E"),false,core}},core}},core,{{"T",core},{"E",core}}},
            {"ConversionError",{{"OutOfRange",{},core},{"ConstraintViolation",{},core}},core,{}},
            {"ConstructionError",{{"ConstraintViolation",{},core},{"InvariantViolation",{},core}},core,{}},
            {"EncodingError",{{"InvalidUtf8",{{"offset",Type::natural(64),false,core}},core}},core,{}},
            {"SequenceError",{{"OutOfBounds",{},core},{"ZeroStep",{},core}},core,{}},
            {"FloatParseError",{{"InvalidSyntax",{},core},{"OutOfRange",{},core},{"TooLong",{},core}},core,{}},
            {"ProcessPipelineError",{{"Unavailable",{},core},{"Empty",{},core},
                {"Stage",{{"index",Type::natural(64),false,core},{"cause",Type::named("ProcessError"),false,core}},core},
                {"Capture",{{"cause",Type::named("ProcessError"),false,core}},core}},core,{}},
            {"ProcessError",{{"Unavailable",{},core},{"InvalidPath",{},core},
                {"InvalidArgument",{{"index",Type::natural(64),false,core}},core},
                {"NotFound",{},core},{"PermissionDenied",{},core},{"ArgumentsTooLarge",{},core},
                {"SpawnFailed",{},core},{"IoFailure",{},core},{"TimedOut",{},core},{"OutputLimit",{},core}},core,{}},
            {"ProcessStatus",{{"Exited",{{"code",Type::natural(8),false,core}},core},
                {"Signaled",{{"signal",Type::natural(32),false,core}},core}},core,{}},
            {"FileError",{{"Unavailable",{},core},{"InvalidPath",{},core},{"NotFound",{},core},{"PermissionDenied",{},core},
                {"NotRegular",{},core},{"TooLarge",{},core},{"InvalidUtf8",{{"offset",Type::natural(64),false,core}},core},
                {"IoFailure",{},core},{"TimedOut",{},core},{"NoSpace",{},core},{"PublishedWithCleanupError",{},core}},core,{}},
            {"ConsoleError",{{"Unavailable",{},core},{"WriteFailed",{{"written",Type::natural(64),false,core}},core}},core,{}}
        };
        return definitions;
    }
    explicit TypeResolver(const Program& program,Limits limits,PublicApi* api=nullptr):api_(api),limits_(limits),namespaces_(program.namespaces.get()) {
        if (namespaces_) for (const auto& [_,members]:namespaces_->modules)
            for (const auto& [name,symbol]:members) symbols_.emplace(symbol.identity,&symbol);
        declarations_.emplace(pipeline_output_.name,&pipeline_output_);
        declarations_.emplace(process_output_.name,&process_output_);
        for (const auto& decl:core_iteration_program().structures) declarations_.emplace(decl.name,&decl);
        for (const auto& decl:program.structures) {
            if (decl.name==exit_status_.name) fail("E_NAME","cannot redeclare core ExitStatus type",decl.span);
            if (decl.name.empty() || decl.name=="_") fail("E_NAME","structure requires a name",decl.span);
            auto [prev,added]=declarations_.emplace(decl.name,&decl);
            if (!added) fail("E_NAME","duplicate structure '"+decl.name+"'",decl.span,{{"previous declaration",prev->second->span}});
        }
        aliases_.emplace(exit_status_.name,&exit_status_);
        for (const auto& decl:program.aliases) {
            if (decl.name.empty() || decl.name=="_" || declarations_.contains(decl.name))
                fail("E_NAME","duplicate or invalid type alias '"+decl.name+"'",decl.span);
            auto [prior,added]=aliases_.emplace(decl.name,&decl);
            if (!added) fail("E_NAME","duplicate type alias '"+decl.name+"'",decl.span,{{"previous declaration",prior->second->span}});
        }
        for (const auto& decl:builtin_enums()) add_enum(decl);
        for (const auto& decl:program.enums) add_enum(decl);
        for (const auto& decl:core_iteration_program().interfaces) {
            if (declarations_.contains(decl.name) || enums_.contains(decl.name) || aliases_.contains(decl.name))
                fail("E_NAME","core interface name conflicts with user type '"+decl.name+"'",decl.span);
            interfaces_.emplace(decl.name,&decl);
        }
        for (const auto& decl:program.interfaces) {
            if (decl.name.empty() || decl.name=="_" || declarations_.contains(decl.name) || enums_.contains(decl.name) || aliases_.contains(decl.name))
                fail("E_NAME","interface name conflicts with a type '"+decl.name+"'",decl.span);
            auto [old,added]=interfaces_.emplace(decl.name,&decl);
            if (!added) fail("E_NAME","duplicate interface '"+decl.name+"'",decl.span,{{"first declaration",old->second->span}});
        }
    }
    void check_retained(const Parameter& binding,const Type& type) {
        // Inspect type arguments too: an empty container or a phantom type
        // parameter may carry a nominal type with no runtime payload.
        if (nominal_family(type)) {
            auto current=resolved_.find(type.nominal);
            if (current==resolved_.end() || current->second.type_arguments.size()!=type.type_arguments.size() ||
                concrete_type(current->second,type.type_arguments,limits_,binding.span)!=type)
                fail("E_REPL_RELOAD","incompatible type '"+type.nominal+"' in retained binding '"+binding.name+
                     "'; restore its definition or use :reset",binding.span);
        }
        for (const auto& child:type.elements) check_retained(binding,child);
        for (const auto& arg:type.type_arguments) check_retained(binding,arg);
    }
    void capture_api(const Program& program,const PreparedProgram& ready) const {
        auto& api=*api_;
        for (const auto& f:program.functions)
            if (api.exports.contains(f.name)) api.items[f.name].kind="function";
        for (auto& [key,item]:api.items)
            if (item.kind!="implementation") item.signature=ready.signatures.at(key);
        auto nominal_item=[&](const auto& declaration,std::string kind)->PublicApi::Item& {
            auto& item=api.items[declaration.name];
            item.kind=std::move(kind);
            item.signature.result=resolved_.at(declaration.name);
            item.signature.type_parameters=names(declaration.generic_parameters);
            return item;
        };
        for (const auto& decl:program.structures) if (api.exports.contains(decl.name)) {
            auto& item=nominal_item(decl,"struct");
            if (decl.noncopyable) item.attributes.push_back("noncopyable");
            if (decl.resource) item.attributes.push_back("resource");
            if (decl.serialize) item.attributes.push_back("serialize");
            if (decl.deserialize) item.attributes.push_back("deserialize");
            for (const auto& field:decl.fields) {
                if (field.module_only) item.attributes.push_back("private "+field.name);
                if (decl.serialize || decl.deserialize) item.attributes.push_back("wire "+field.wire_name.value_or(field.name));
                if (field.initializer) item.defaults.emplace(field.name,contract_identity(*field.initializer));
            }
        }
        for (const auto& decl:program.enums)
            if (api.exports.contains(decl.name)) nominal_item(decl,"enum");
        for (const auto& decl:program.aliases)
            if (api.exports.contains(decl.name)) nominal_item(decl,decl.distinct?"distinct":"alias");
        for (const auto& decl:program.interfaces) if (api.exports.contains(decl.name)) {
            auto& item=api.items[decl.name];
            item.kind="interface";
            item.signature.type_parameters=names(decl.generic_parameters);
            const auto& shape=interface_shapes_.at(decl.name);
            item.parents=shape.ancestors;
            for (const auto& [name,contract]:shape.methods)
                api.items[decl.name+"."+name]={"requirement",contract.signature};
        }
    }
    template<class Fields>
    Definition make_default(std::string key,const Fields& fields,std::size_t i,const Expr& expr,
                            const std::vector<GenericParameter>& generics,const std::string& kind,
                            const std::map<std::string_view,std::size_t>& indices) {
        Definition init{std::move(key),{},fields[i].type,
            {{StmtKind::Return,{},{},{expr},{},{},expr.span}},fields[i].span,generics};
        // Reserve all names but borrow only earlier values actually referenced.
        std::set<std::size_t> inputs;
        std::vector<std::string_view> shadowed;
        auto scan=[&](auto&& self,const Expr& e,std::size_t depth)->void {
            if (depth>limits_.nesting) fail("E_LIMIT","default expression nesting budget exceeded",e.span);
            if (e.kind==ExprKind::Propagate && kind=="parameter")
                fail("E_CONTRACT","a parameter default cannot propagate an error with '?'",e.span);
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Call) {
                auto root=std::string_view(e.name).substr(0,e.name.find('.'));
                auto found=indices.find(root);
                if (found!=indices.end() && std::find(shadowed.begin(),shadowed.end(),root)==shadowed.end()) {
                    if (found->second>=i)
                        fail("E_NAME","default for '"+fields[i].name+"' cannot read "+kind+" '"+std::string(root)+"' before initialization",
                             e.span,{{kind+" declared here",fields[found->second].span}});
                    inputs.insert(found->second);
                }
            }
            auto saved=shadowed.size();
            if (e.kind==ExprKind::Lambda)
                for (const auto& name:e.lambda_parameters) shadowed.push_back(name);
            for (const auto& child:e.args) self(self,child,depth+1);
            shadowed.resize(saved);
        };
        scan(scan,expr,1);
        for (auto index:inputs) {
            const auto& prior=fields[index];
            init.parameters.push_back({prior.name,prior.type,prior.span,ParameterMode::Borrow});
        }
        init.effect_upper=0;
        init.effect_span=expr.span;
        return init;
    }
    void parameter_initializers(std::vector<Definition>& functions) {
        std::vector<Definition> helpers;
        for (auto& f:functions) {
            if (f.parameter_defaults.empty()) continue;
            if (f.entry_attribute) fail("E_ENTRY","entry parameters cannot have defaults",*f.entry_attribute);
            std::map<std::string_view,std::size_t> indices;
            for (std::size_t i=0;i<f.parameters.size();++i) indices.emplace(f.parameters[i].name,i);
            std::size_t next=f.parameters.size()-f.parameter_defaults.size();
            for (const auto& [i,expr]:f.parameter_defaults) {
                if (i>=f.parameters.size() || i!=next++) fail("E_ARGUMENT","defaults must be trailing parameters",f.span);
                const auto& param=f.parameters[i];
                if ((i==0 && f.receiver) || param.mode==ParameterMode::Inout)
                    fail("E_ARGUMENT","a receiver or inout parameter cannot have a default",param.span);
                if (param.name=="_") fail("E_ARGUMENT","a default requires a named parameter",param.span);
                if (api_ && (api_->exports.contains(f.name) || api_->items.contains(f.name)))
                    api_->items[f.name].defaults.emplace(param.name,contract_identity(expr));
                helpers.push_back(make_default(parameter_key(f.name,i),f.parameters,i,expr,f.generic_parameters,"parameter",indices));
            }
            f.parameter_defaults.clear();
        }
        functions.insert(functions.end(),std::make_move_iterator(helpers.begin()),std::make_move_iterator(helpers.end()));
    }
    PreparedProgram run(const Program& program,std::span<const Parameter> retained={}) {
        for (const auto& [name,decl]:declarations_) nominal(name,decl->span);
        for (const auto& [name,decl]:enums_) nominal(name,decl->span);
        for (const auto& [name,decl]:aliases_) nominal(name,decl->span);
        for (const auto& binding:retained) check_retained(binding,binding.type);
        PreparedProgram out;
        out.namespaces=program.namespaces;
        for (const auto& [name,decl]:interfaces_) (void)interface_shape({name,decl->span});
        auto normalized=program.functions;
        for (const auto& decl:program.structures) {
            std::map<std::string_view,std::size_t> indices;
            for (std::size_t i=0;i<decl.fields.size();++i) indices.emplace(decl.fields[i].name,i);
            for (std::size_t i=0;i<decl.fields.size();++i) {
                const auto& field=decl.fields[i];
                if (!field.initializer) continue;
                normalized.push_back(make_default(initializer_key(decl.name,field.name),decl.fields,i,
                                                  *field.initializer,decl.generic_parameters,"field",indices));
            }
        }
        if (!program.script_span && !program.script_body.empty())
            fail("E_HIR","script body requires a source span",program.script_body.front().span);
        if (program.script_span) {
            Definition script{std::string(implicit_script_name),{},Type::unit(),program.script_body,*program.script_span};
            script.implicit_script=true;
            normalized.push_back(std::move(script));
        }
        normalized.insert(normalized.end(),core_iteration_program().functions.begin(),core_iteration_program().functions.end());
        for (auto& f:normalized) {
            normalize(f);
            if (exported(f.name) && pending_result(f.result)) out.exported_inference.insert(f.name);
            if (exported(f.name)) exposed_signature(f);
        }
        std::vector<Impl> implementations;
        MethodFamilies families;
        methods(program,normalized,implementations,families,out.exported_inference);
        parameter_initializers(normalized);
        out.signatures=collect_signatures(normalized,limits_);
        for (auto& [key,members]:families) {
            std::sort(members.begin(),members.end());
            out.signatures.emplace(key,Signature{{},Type::unit(),std::move(members),true});
        }
        for (const auto& [name,shape]:interface_shapes_) {
            Signature declaration{{},Type::unit(),{},true};
            declaration.type_parameters=names(interfaces_.at(name)->generic_parameters);
            for (const auto& [member,contract]:shape.methods) {
                declaration.names.push_back(member);
                interface_charge(contract.signature,contract.span);
                auto metadata=contract.signature;
                metadata.constructor=true; // contract metadata is not callable
                out.signatures.emplace(contract_key(name,member),std::move(metadata));
            }
            out.signatures.emplace(interface_key(name),std::move(declaration));
        }
        Specializations effect_demands;
        verify_implementations(implementations,out.signatures,out.effect_requirements,effect_demands,out.generic_effect_requirements);
        for (auto& f:normalized) {
            if (f.generic_parameters.empty()) out.functions.push_back(std::move(f));
            else { auto name=f.name; out.templates.emplace(std::move(name),std::move(f)); }
        }
        // Retain a single owner schema for checked construction. Do not
        // eagerly expand Result[Owner, ConstructionError] for unused types.
        auto constructors=[&](const auto& decl,const Type& t,std::vector<std::string> labels) {
            auto owner=decl.name;
            Signature normal{t.elements,t,std::move(labels),true};
            if (!decl.generic_parameters.empty()) {
                owner="<type:"+decl.name+">";
                out.signatures.emplace(owner,Signature{{},t,{},true,{}, {},names(decl.generic_parameters)});
                normal=Signature{{},Type::unit(),{},true,{},owner};
            }
            Signature checked{{},Type::unit(),{},true,{},owner};
            checked.fallible_constructor=true;
            if (!out.signatures.emplace(decl.name+".try_create",std::move(checked)).second)
                fail("E_NAME","try_create conflicts with a declaration",decl.span);
            if (!out.signatures.emplace(decl.name,std::move(normal)).second)
                fail("E_NAME","constructor name conflicts with a function '"+decl.name+"'",decl.span);
        };
        for (const auto& [name,decl]:declarations_) {
            const auto& type=resolved_.at(name);
            constructors(*decl,type,type.fields);
            if (decl->noncopyable || decl->resource) {
                Signature marker;
                marker.constructor=true;
                marker.resource_marker=decl->resource;
                out.signatures.emplace(noncopyable_key(name),std::move(marker));
            }
            for (const auto& field:decl->fields) if (field.module_only) {
                Signature restriction;
                restriction.constructor=true;
                restriction.contract_domain=decl->span.file;
                out.signatures.emplace(module_field_key(name,field.name),std::move(restriction));
            }
            auto register_schema=[&](SerializationSchemas& schemas) {
                auto& schema=schemas[name];
                schema.declaration=decl->span;
                for (const auto& field:decl->fields)
                    schema.fields.push_back({field.wire_name.value_or(field.name),field.span});
            };
            if (decl->deserialize) register_schema(out.deserialized_fields);
            if (decl->serialize) register_schema(out.serialized_fields);
        }
        constructors(exit_status_,resolved_.at(exit_status_.name),{"value"});
        for (const auto& decl:program.aliases) if (decl.distinct)
            constructors(decl,resolved_.at(decl.name),{"value"});
        std::map<std::string,std::optional<Signature>> aliases;
        for (const auto& [name,decl]:enums_) {
            const auto& t=resolved_.at(name);
            auto owner="<enum:"+name+">";
            out.signatures.emplace(owner,Signature{{},t,{},true,{}, {},names(decl->generic_parameters)});
            for (std::uint32_t i=0;i<t.fields.size();++i) {
                Signature signature{{},Type::unit(),{},true,i,owner};
                auto qualified=name+"."+t.fields[i];
                if (!out.signatures.emplace(qualified,signature).second)
                    fail("E_NAME","duplicate constructor '"+qualified+"'",decl->span);
                // Core conversion errors are qualified by default, so
                // common user variants such as OutOfRange stay unambiguous.
                if (name=="ConversionError" || name=="ConstructionError" || name=="EncodingError" || name=="SequenceError" || name=="ConsoleError" || name=="FileError" || name=="ProcessError" || name=="ProcessStatus" || name=="ProcessPipelineError" || name=="FloatParseError") continue;
                const auto* scope=namespaces_?namespaces_->file(decl->span.file):nullptr;
                auto alias=scope && !scope->module.empty()?variant_alias(scope->module,t.fields[i]):t.fields[i];
                auto [entry,added]=aliases.emplace(std::move(alias),signature);
                if (!added) entry->second.reset();
            }
        }
        for (auto& [name,signature]:aliases)
            if (signature && !out.signatures.contains(name)) out.signatures.emplace(name,std::move(*signature));
        out.request(effect_demands,limits_);
        if (api_) capture_api(program,out);
        return out;
    }
};
// Bound the aggregate expanded size of discovered instances.
// Each type is independently bounded by the ordinary finite-shape limit.
class InstanceExpansion {
    const std::vector<Type>& arguments_;
    Limits limits_;
    std::size_t& used_;
    Span request_;
    void charge(std::size_t nodes) {
        if (used_>limits_.specialization_nodes || nodes>limits_.specialization_nodes-used_)
            fail("E_LIMIT","generic function specialization expansion exceeds implementation budget",request_);
        used_+=nodes;
    }
    void measure(const Type& t,const Span& span) {
        std::size_t nodes=0;
        measure_substitution(t,arguments_,1,nodes,span);
        charge(nodes);
    }
    void measure_value(const Value& v,const Span& span) {
        charge(1); measure(v.type,span);
        // Account large literal storage duplicated by specializations as
        // well as nodes; 64-byte units bound the total payload.
        if (v.type.is_heap_slots()) {auto r=v.resources();for(auto bytes:{r.list,r.bigint,r.blob}) charge(bytes/64+(bytes%64!=0));}
        if (v.type.is_blob()) charge(v.data.size()/64+(v.data.size()%64!=0));
        for (const auto& child:v.elements) measure_value(child,span);
    }
    void measure(const Expr& e) {
        charge(1);charge(e.lambda_parameters.size());
        if (e.target) measure(*e.target,e.span);
        if (e.literal) measure_value(*e.literal,e.span);
        for (const auto& arg:e.specialization) measure(arg,e.span);
        for (const auto& arg:e.owner_specialization) measure(arg,e.span);
        for (const auto& child:e.args) measure(child);
    }
    void measure(const BindingPattern& p) {
        charge(1);
        for (const auto& child:p.elements) measure(child);
    }
    void measure(const MatchPattern& p) {
        charge(1);
        if (p.literal) measure_value(*p.literal,p.span);
        for (const auto& child:p.children) measure(child);
    }
    void measure(const Stmt& s) {
        charge(1);
        if (s.annotation) measure(*s.annotation,s.span);
        if (s.pattern) measure(*s.pattern);
        for (const auto& step:s.target_path) {charge(1);if (step.index) measure(*step.index);}
        for (const auto& e:s.expressions) measure(e);
        for (const auto& child:s.body) measure(child);
        for (const auto& child:s.alternate) measure(child);
        for (const auto& arm:s.cases) {
            charge(1); measure(arm.pattern);
            if (arm.guard) measure(*arm.guard);
            for (const auto& child:arm.body) measure(child);
        }
    }
    void type(Type& t,const Span& span,bool allow_input=false) {
        t=concrete_type(t,arguments_,limits_,span);
        if (contains_input_loan(t) && !(allow_input && scoped_input(t)))
            fail("E_ACCESS","a scoped input can only specialize a direct inout parameter",span,
                 {{"specialization requested here",request_}});
    }
    void expression(Expr& e) {
        if (e.target) type(*e.target,e.span);
        // Explicit forwarding of S to another Input-constrained function
        // is checked against that callee's parameter modes during resolution.
        for (auto& arg:e.specialization)
            type(arg,e.span,e.kind==ExprKind::Call || e.kind==ExprKind::MemberCall);
        for (auto& arg:e.owner_specialization) type(arg,e.span);
        for (auto& child:e.args) expression(child);
    }
    void statement(Stmt& s) {
        if (s.annotation) type(*s.annotation,s.span);
        for (auto& step:s.target_path) if (step.index) expression(*step.index);
        for (auto& e:s.expressions) expression(e);
        for (auto& child:s.body) statement(child);
        for (auto& child:s.alternate) statement(child);
        for (auto& arm:s.cases) {
            if (arm.guard) expression(*arm.guard);
            for (auto& child:arm.body) statement(child);
        }
    }
public:
    InstanceExpansion(const std::vector<Type>& arguments,Limits limits,std::size_t& used,const Span& request)
        :arguments_(arguments),limits_(limits),used_(used),request_(request) {}
    Definition expand(const Definition& source,const std::string& name) {
        // Preflight the complete expanded tree before duplicating the source,
        // including phantom arguments retained only for nominal identity.
        charge(1);
        for (const auto& arg:arguments_) { std::size_t nodes=0; measure_type(arg,1,nodes,request_); charge(nodes); }
        measure(source.result,source.span);
        if (source.owner_target) measure(*source.owner_target,source.span);
        for (const auto& p:source.generic_parameters)
            for (const auto& constraint:p.constraints)
                for (const auto& arg:constraint.arguments) measure(arg,constraint.span);
        for (const auto& p:source.parameters) { charge(1); measure(p.type,p.span); }
        for (const auto& clause:source.preconditions) { charge(1); measure(clause.condition); }
        for (const auto& clause:source.postconditions) { charge(1); measure(clause.condition); }
        for (const auto& s:source.body) measure(s);
        auto result=source;
        result.name=name;
        result.generic_parameters.clear();
        result.owner_parameters=0;
        result.owner_target.reset();
        if (source.result.is_reader_wrapper()) {
            result.result=concrete_type(source.result,arguments_,limits_,result.span);
            if (result.result.is_result() && contains_input_loan(result.result.type_arguments[1]))
                fail("E_ACCESS","a reader cannot be returned as an error",result.span);
        } else type(result.result,result.span,source.result.is_reader());
        for (auto& p:result.parameters) type(p.type,p.span,p.mode==ParameterMode::Inout);
        // Preserve original parameter positions for named calls. Extra inout
        // places are appended in declaration order, never in evaluation order.
        const auto count=result.parameters.size();
        for (std::size_t i=0;i<count;++i) {
            auto& param=result.parameters[i];
            if (!numbered_input(param.type)) continue;
            const auto site=param.span;
            auto logical=std::move(param.type);
            param.type=Type::natural(64);
            const auto suffix=std::to_string(i)+">";
            const auto source=result.parameters.size();
            result.parameters.push_back({"<source "+suffix,logical.type_arguments.at(0),site,ParameterMode::Inout});
            result.parameters.push_back({"<step "+suffix,Type::natural(64),site,ParameterMode::Inout});
            result.numbered_parameters.emplace(i,std::pair{source,std::move(logical)});
        }
        for (auto& clause:result.preconditions) expression(clause.condition);
        for (auto& clause:result.postconditions) expression(clause.condition);
        for (auto& s:result.body) statement(s);
        return result;
    }
};

void expect(Type actual, Type wanted, const Span& span) {
    if (actual != wanted) fail("E_TYPE", "expected " + wanted.display() + ", found " + actual.display(), span);
}
void check_literal(const Value& value, Limits limits, const Span& span) {
    check_type(value.type, limits, span);
    if (value.type.contains_shared() || value.type.contains_callable()) fail("E_TYPE","identity or callable cannot be a literal",span);
    if (!value.well_formed())
        fail("E_TYPE", "literal bit pattern does not match " + value.type.display(), span);
    auto r=value.resources();
    if (r.max_list>limits.mir.list_elements) fail("E_LIMIT","List literal exceeds element budget",span);
    if (r.max_blob>limits.mir.blob_bytes)
        fail("E_LIMIT","Text/Bytes literal exceeds byte budget",span);
    if (r.max_bits>limits.mir.bigint_bits)
        fail("E_LIMIT","arbitrary Int literal exceeds bit budget",span);

}

std::optional<Value> constant_index(const Expression& e,unsigned limit) {
    if (e.kind==ExprKind::Literal) return e.literal;
    if (!e.type.is_integer()) return {};
    if (e.kind==ExprKind::Chain)
        return constant_chain(e,limit,true,[&](const Expression& child){return constant_index(child,limit);});
    std::optional<Op> op;
    switch (e.kind) {
    case ExprKind::Power: {
        if (e.args.size()!=2) return {};
        auto base=constant_index(e.args[0],limit);
        auto exponent=constant_index(e.args[1],limit);
        if (!base || !exponent) return {};
        return constant_power(*base,*exponent,limit,e.span);
    }
    case ExprKind::Add: op=Op::Add; break;
    case ExprKind::Sub: op=Op::Sub; break;
    case ExprKind::Mul: op=Op::Mul; break;
    case ExprKind::FloorDiv: op=Op::FloorDiv; break;
    case ExprKind::Mod: op=Op::Mod; break;
    case ExprKind::Neg: op=Op::Neg; break;
    case ExprKind::BitNot: op=Op::BitNot; break;
    case ExprKind::BitAnd: op=Op::BitAnd; break;
    case ExprKind::BitOr: op=Op::BitOr; break;
    case ExprKind::BitXor: op=Op::BitXor; break;
    case ExprKind::Shl: op=Op::Shl; break;
    case ExprKind::Shr: op=Op::Shr; break;
    case ExprKind::Cast: op=Op::ConvertExact; break;
    case ExprKind::Pos: return constant_index(e.args[0],limit);
    default: return {};
    }
    std::vector<Value> values;
    for (const auto& arg:e.args) {
        auto value=constant_index(arg,limit);
        if (!value) return {};
        values.push_back(std::move(*value));
    }
    std::vector<const Value*> args;
    for (const auto& v:values) args.push_back(&v);
    return numeric::evaluate(*op,e.type,args,e.span,limit);
}

// Bounded pattern-matrix usefulness. Null pattern pointers denote wildcard
// columns created during specialization. Only unguarded rows contribute to
// coverage; finite sum/product/Bool/Unit constructors are explored by shape.
using PatternRow=std::vector<const TypedPattern*>;
using PatternMatrix=std::vector<PatternRow>;
using PatternTypes=std::vector<const Type*>;
class Coverage {
    std::size_t budget_{200000};
    std::size_t depth_{};
    Span span_;
    void tick() { if (!budget_--) fail("E_LIMIT","pattern coverage analysis budget exhausted",span_); }
    static bool any(const TypedPattern* p) {
        return !p || p->kind==PatternKind::Wildcard || p->kind==PatternKind::Capture;
    }
    void expand(PatternMatrix& out,PatternRow row) {
        tick();
        if (!row.empty() && row[0] && row[0]->kind==PatternKind::Alternative) {
            auto* alt=row[0];
            for (const auto& child:alt->children) { row[0]=&child; expand(out,row); }
        } else out.push_back(std::move(row));
    }
    struct Head {
        enum Kind { Product, Variant, Literal, Default } kind;
        std::uint32_t tag{};
        const Value* literal{};
        const std::vector<Type>* fields{};
    };
    std::optional<PatternRow> specialize(const PatternRow& row,const Head& head) {
        tick();
        auto* p=row[0];
        const auto n=head.fields?head.fields->size():0;
        PatternRow result(n,nullptr);
        if (!any(p)) {
            // Runtime value tests do not statically cover any particular
            // constructor; they can never establish exhaustiveness.
            if (p->kind==PatternKind::Value || head.kind==Head::Default) return {};
            if (head.kind==Head::Literal) {
                if (p->kind!=PatternKind::Literal || *p->literal!=*head.literal) return {};
            } else {
                if (head.kind==Head::Variant) {
                    if (p->kind!=PatternKind::Constructor || p->variant!=head.tag) return {};
                } else if (p->kind!=PatternKind::Product) return {};
                for (std::size_t i=0;i<p->children.size();++i) result[p->indices[i]]=&p->children[i];
            }
        }
        result.insert(result.end(),row.begin()+1,row.end());
        return result;
    }
    bool head_useful(const PatternMatrix& matrix,const PatternRow& candidate,const PatternTypes& types,const Head& head) {
        auto selected=specialize(candidate,head);
        if (!selected) return false;
        PatternMatrix specialized;
        for (const auto& row:matrix) if (auto r=specialize(row,head)) specialized.push_back(std::move(*r));
        PatternTypes columns;
        if (head.fields) for (const auto& field:*head.fields) columns.push_back(&field);
        columns.insert(columns.end(),types.begin()+1,types.end());
        return useful(specialized,*selected,columns);
    }
    bool sequence_useful(const PatternMatrix& matrix,const PatternRow& candidate,const PatternTypes& types) {
        // Once the widest prefix and suffix no longer overlap, all greater
        // lengths have the same constraints, except for exact-length rows.
        std::size_t prefix=0,suffix=0,after_exact=0;
        auto inspect=[&](const TypedPattern* p) {
            if (!p || p->kind!=PatternKind::Sequence) return;
            if (p->gap) {
                prefix=std::max(prefix,*p->gap);
                suffix=std::max(suffix,p->children.size()-*p->gap);
            } else after_exact=std::max(after_exact,p->children.size()+1);
        };
        inspect(candidate.front());
        for (const auto& row:matrix) inspect(row.front());
        const auto& type=*types.front();
        auto first=std::size_t{0},last=std::max(prefix+suffix,after_exact);
        if (type.is_array()) first=last=type.extent;
        else if (!any(candidate.front())) {
            first=candidate.front()->children.size();
            if (!candidate.front()->gap) last=first;
        }
        for (auto n=first;n<=last;++n) {
            // Compress the uninspected middle, including for large Arrays.
            auto width=std::min(n,std::max(prefix+suffix,after_exact));
            auto project=[&](const PatternRow& row)->std::optional<PatternRow> {
                tick();
                const auto* p=row.front();
                if (!any(p) && (p->kind!=PatternKind::Sequence ||
                    (p->gap?n<p->children.size():n!=p->children.size()))) return {};
                if (width>budget_) fail("E_LIMIT","sequence coverage budget exhausted",span_);
                budget_-=width;
                PatternRow result(width,nullptr);
                if (!any(p)) for (std::size_t i=0;i<p->children.size();++i) {
                    auto index=p->gap && i>=*p->gap?width-(p->children.size()-i):i;
                    result[index]=&p->children[i];
                }
                result.insert(result.end(),row.begin()+1,row.end());
                return result;
            };
            auto selected=project(candidate);
            if (!selected) continue;
            PatternMatrix rows;
            for (const auto& row:matrix) if (auto match=project(row)) rows.push_back(std::move(*match));
            PatternTypes columns(width,&type.elements.front());
            columns.insert(columns.end(),types.begin()+1,types.end());
            if (useful(rows,*selected,columns)) return true;
        }
        return false;
    }
public:
    explicit Coverage(Span span):span_(std::move(span)) {}
    bool subject_useful(const PatternMatrix& rows,const TypedPattern* pattern,const Type& type,
                        const ViewBounds* view) {
        if (!view || !type.is_array()) return useful(rows,{pattern},{&type});
        auto logical=type;
        for (auto extent:view->extents) {
            logical.extent=extent;
            if (useful(rows,{pattern},{&logical})) return true;
        }
        return false;
    }
    bool useful(const PatternMatrix& source,const PatternRow& candidate,const PatternTypes& types) {
        tick();
        struct Guard { std::size_t& depth; ~Guard(){--depth;} } guard{depth_};
        if (++depth_>1024) fail("E_LIMIT","pattern coverage column depth exceeded",span_);
        if (source.empty()) return true;
        if (candidate.empty()) return false;
        for (const auto& row:source) if (std::all_of(row.begin(),row.end(),any)) return false;
        PatternMatrix matrix;
        for (const auto& row:source) expand(matrix,row);
        auto* p=candidate[0];
        if (p && p->kind==PatternKind::Value) {
            auto possible=candidate; possible[0]=nullptr;
            return useful(matrix,possible,types);
        }
        if (p && p->kind==PatternKind::Alternative) {
            auto row=candidate;
            for (const auto& child:p->children) { row[0]=&child; if (useful(matrix,row,types)) return true; }
            return false;
        }
        const auto& type=*types[0];
        if (type.is_collection()) return sequence_useful(matrix,candidate,types);
        if (!any(p)) {
            if (p->kind==PatternKind::Literal) return head_useful(matrix,candidate,types,{Head::Literal,0,&*p->literal});
            if (p->kind==PatternKind::Constructor) return head_useful(matrix,candidate,types,
                {Head::Variant,*p->variant,nullptr,&type.elements[*p->variant].elements});
            return head_useful(matrix,candidate,types,{Head::Product,0,nullptr,&type.elements});
        }
        if (type.is_sum()) {
            for (std::uint32_t i=0;i<type.elements.size();++i)
                if (head_useful(matrix,candidate,types,{Head::Variant,i,nullptr,&type.elements[i].elements})) return true;
            return false;
        }
        if (type.is_product()) return head_useful(matrix,candidate,types,{Head::Product,0,nullptr,&type.elements});
        if (type==Type::unit()) { auto v=Value::unit(); return head_useful(matrix,candidate,types,{Head::Literal,0,&v}); }
        if (type==Type::boolean()) {
            auto no=Value::boolean(false),yes=Value::boolean(true);
            return head_useful(matrix,candidate,types,{Head::Literal,0,&no}) ||
                   head_useful(matrix,candidate,types,{Head::Literal,0,&yes});
        }
        // Integer domains: wildcard rows cover the unseen values. If all
        // finite bit patterns have been explicitly mentioned, check those
        // heads instead (no large-domain enumeration).
        if (!head_useful(matrix,candidate,types,{Head::Default})) return false;
        if (!type.is_fixed_integer() || type.bits>=63) return true;
        std::map<std::string,const Value*> literals;
        for (const auto& row:matrix) if (!any(row[0]) && row[0]->kind==PatternKind::Literal)
            literals.emplace(row[0]->literal->str(),&*row[0]->literal);
        if (literals.size()<(std::uint64_t(1)<<type.bits)) return true;
        for (auto [name,literal]:literals) { (void)name; if (head_useful(matrix,candidate,types,{Head::Literal,0,literal})) return true; }
        return false;
    }
};

class Resolver {
    compiler_stack::Guard stack_;
    Limits limits_;
    const Signatures& signatures_;
    const SourceNamespaces* namespaces_;
    ResolvedFunction output_;
    Signatures& dependencies_;
    NameLookups& name_lookups_;
    std::unordered_map<std::string, std::vector<LocalId>> bindings_;
    // Named reads use a stable token, even when a nested reader survives
    // the cleanup of its enclosing scope.
    struct ReaderBinding { ExprKind kind; bool owned; };
    std::map<LocalId,ReaderBinding> readers_;
    struct Numbering { LocalId source,step; Type logical; };
    std::map<LocalId,Numbering> numbering_;
    std::map<LocalId,Span> numbered_sources_;
    void check_source_available(LocalId id,const Span& at) const {
        if (auto it=numbered_sources_.find(id);it!=numbered_sources_.end())
            fail("E_ACCESS","source is exclusively borrowed by enumerate until the end of this block",at,
                 {{"borrow begins here",it->second}});
    }
    std::optional<LocalId> reader_id(const Expr& e) const {
        if (e.kind!=ExprKind::Name || !bindings_.contains(e.name)) return {};
        auto id=bindings_.at(e.name).back();
        if (!readers_.contains(id)) return {};
        check_source_available(id,e.span);
        if (e.argument_mode!=ParameterMode::Value || !e.args.empty() || !e.specialization.empty())
            fail("E_ACCESS","a scoped reader cannot be transferred",e.span);
        return id;
    }
    static Type stream_item(ExprKind kind) {
        return Type::result(binary_chunks(kind)?Type::bytes():Type::text(),Type::file_error());
    }
    std::vector<std::vector<LocalId>> scopes_{1};
    std::size_t loop_depth_{};
    std::size_t defer_depth_{};
    // Failed inference probes still observe inputs that may change the next
    // resolution. Roll back their products, including specialization requests.
    std::vector<std::string> speculative_specializations_;
    std::size_t speculative_{};
    std::size_t inference_work_{};
    std::size_t requested_nodes_{};
    std::size_t conformance_work_{};
    class Attempt {
        Resolver& owner_;
        std::size_t start_,locals_,references_,nested_,nested_count_;
        bool done_{};
    public:
        explicit Attempt(Resolver& owner):owner_(owner),start_(owner.speculative_specializations_.size()),locals_(owner.output_.locals.size()),
            references_(owner.output_.reference_effects.size()),nested_(owner.output_.nested.size()),
            nested_count_(owner.output_.nested_count) { ++owner_.speculative_; }
        Attempt(const Attempt&)=delete;
        void commit() {
            done_=true;
            if (!--owner_.speculative_) owner_.speculative_specializations_.clear();
        }
        ~Attempt() {
            if (done_) return;
            auto& requests=owner_.speculative_specializations_;
            for (auto i=requests.size();i>start_;--i) owner_.output_.specializations.erase(requests[i-1]);
            requests.resize(start_);
            owner_.output_.locals.erase(owner_.output_.locals.begin()+locals_,owner_.output_.locals.end());
            owner_.output_.reference_effects.resize(references_);
            owner_.output_.nested.resize(nested_);owner_.output_.nested_count=nested_count_;
            --owner_.speculative_;
        }
    };
public:
    Resolver(const Definition& def,const Signatures& signatures,Limits limits,const SourceNamespaces* namespaces=nullptr,
             Resolver* parent=nullptr)
        : limits_(limits), signatures_(signatures),namespaces_(namespaces),
          output_{def.name, signature(def, limits), {}, {}, {}, def.span},
          dependencies_(parent?parent->dependencies_:output_.dependencies),
          name_lookups_(parent?parent->name_lookups_:output_.name_lookups) {
        output_.effect_span=def.effect_span;
        output_.entry_attribute=def.entry_attribute;
        output_.implicit_script=def.implicit_script;
        output_.imported_entry=def.imported_entry;
        if (def.cell_mutability) output_.cell_output.emplace();
        for (std::size_t i=0;i<def.parameters.size();++i) {
            const auto& p=def.parameters[i];
            auto id=bind(p.name,p.type,def.cell_mutability?def.cell_mutability->at(i):p.mode==ParameterMode::Inout,p.span);
            if (p.type.is_reader()) {
                if (p.mode!=ParameterMode::Inout) fail("E_ACCESS","a Reader parameter requires inout",p.span);
                readers_.emplace(id,ReaderBinding{!p.type.type_arguments[0].is_text()?ExprKind::FilesChunks:ExprKind::FilesTextChunks,false});
            }
        }
        for (const auto& [index,binding]:def.numbered_parameters) {
            auto source=static_cast<LocalId>(binding.first);
            numbering_.emplace(index,Numbering{source,source+1,binding.second});
            numbered_sources_.emplace(source,def.parameters[index].span);
        }
    }

    ResolvedFunction run(const Definition& def) {
        auto resolve_clauses=[&](const std::vector<ContractClause>& clauses,std::vector<ResolvedContract>& out) {
            auto boolean=Type::boolean();
            for (const auto& clause:clauses) {
                auto condition=expr(clause.condition,1,&boolean);
                expect(condition.type,boolean,clause.condition.span);
                out.push_back({std::move(condition),clause.span});
            }
        };
        resolve_clauses(def.preconditions,output_.preconditions);
        auto postconditions=[&] {
            if (def.postconditions.empty()) return;
            scopes_.emplace_back();
            output_.contract_result=bind("result",output_.signature.result,false,def.postconditions.front().span);
            resolve_clauses(def.postconditions,output_.postconditions);
            pop_scope();
        };
        // A delayed ensures clause sees the original parameter environment
        // and the concrete Result type, never bindings created by the body.
        std::optional<decltype(bindings_)> parameters;
        if (pending_result(def.result) && !def.postconditions.empty()) parameters=bindings_;
        else postconditions();
        auto [body, falls] = sequence(def.body, 1);
        if (falls && output_.signature.result != Type::unit()) {
            const auto& result=output_.signature.result;
            auto expected=pending_result(result)?"Result["+result.type_arguments[0].display()+"]":result.display();
            fail("E_RETURN","not all normal paths return "+expected,def.span);
        }
        if (output_.cell_output) {
            auto& cell=*output_.cell_output;
            if (!body.empty() && body.back().kind==StmtKind::Evaluate) {
                cell.display=std::move(body.back().expressions.front());
                body.pop_back();
            }
            cell.bindings=std::move(scopes_.front());
            std::vector<Type> fields{cell.display?cell.display->type:Type::unit()};
            for (auto id:cell.bindings) {
                const auto& local=output_.locals[id];
                if (local.type.contains_result())
                    fail("E_REPL_STATE","cannot retain a Result-bearing binding across cells; handle the Result in a nested scope",local.span);
                fields.push_back(local.type);
            }
            output_.signature.result=Type::tuple(std::move(fields));
            check_type(output_.signature.result,limits_,def.span);
        }
        output_.body = std::move(body);
        if (inferred_boundary()) infer_boundary_result();
        if (parameters) {
            bindings_=std::move(*parameters);
            postconditions();
        }
        return std::move(output_);
    }
    enum class LambdaUse { Ordinary, Task, CollectErrors };
    ResolvedFunction inferred_lambda_body(const Expr& body,const Type* hint,LambdaUse use) {
        task_boundary_=use==LambdaUse::Task;
        if (hint && hint->is_result()) callback_result_hint_=hint;
        // A pipeline stage or generic callback can have fully known inputs
        // while its result must still be inferred from its body.
        inferring_lambda_=true;
        auto value=expr(body,1,use==LambdaUse::CollectErrors?hint:nullptr);
        output_.signature.result=value.type;
        output_.body.push_back({StmtKind::Return,{}, {std::move(value)}, {},{},body.span});
        if (inferred_boundary()) infer_boundary_result();
        return std::move(output_);
    }
private:
    const Type* callback_result_hint_{};
    bool task_boundary_{};
    bool inferring_lambda_{};
    const Stmt* local_block_{};
    const Type& return_type() const {return local_block_?*local_block_->annotation:output_.signature.result;}
    RelatedSpan propagation_target() const {
        return {std::string(local_block_?"nearest do block":"enclosing function")+" returns "+return_type().display(),
                local_block_?local_block_->span:output_.span};
    }
    void check_propagation_operand(const Type& operand,const Span& at) const {
        if (operand.is_result()) return;
        auto message="postfix ? requires Result, not "+operand.display();
        std::vector<RelatedSpan> related;
        if (operand.is_sum() && operand.nominal=="Option") {
            if (inferred_boundary() || return_type().is_result()) {
                message+=". Choose an error for None with .ok_or(error)? or .ok_or_else(() => error)?";
                if (!inferred_boundary()) related.push_back(propagation_target());
            } else {
                message+=". Handle Some and None with match or use .value_or_else(() => default_value)";
                if (!inferring_lambda_ || local_block_) related.push_back(propagation_target());
            }
        }
        fail("E_PROPAGATE",std::move(message),at,std::move(related));
    }
    void check_propagation_target(const Span& span) const {
        if (inferred_boundary() || return_type().is_result()) return;
        if (local_block_)
            fail("E_PROPAGATE","postfix ? targets the nearest do block, which returns "+return_type().display()+" instead of Result",span,{propagation_target()});
        if (inferring_lambda_)
            fail("E_INFER","lambda uses local '?'. Provide a result context that establishes its Result error type",span);
        fail("E_PROPAGATE","postfix ? requires an enclosing Result-returning function. Handle Ok and Err with match or return a Result",span,{propagation_target()});
    }
    // One canonical set for script cells, workers and checked joins.
    // The source types remain alive until finish() constructs the result.
    struct ErrorSet {
        std::map<std::pair<bool,std::string>,const Type*> members;
        std::size_t nodes=0;
        void add(const Type& type,const Span& at) {
            if (type.nominal==pending_cause)
                fail("E_INFER","error type is unknown at this propagation",at);
            if (inferred_errors(type)) {
                for (const auto& member:type.type_arguments) add(member,at);
                return;
            }
            auto key=std::make_pair(type!=Type::console_error(),type.str());
            auto [it,added]=members.try_emplace(std::move(key),&type);
            if (added) measure_type(type,1,nodes,at);
            else if (*it->second!=type)
                fail("E_PROPAGATE","different error types share the name "+type.display(),at);
        }
        Type finish() const {
            if (members.size()==1) return *members.begin()->second;
            std::vector<std::string> names;
            std::vector<std::vector<Type>> payloads;
            for (const auto& [key,member]:members) {
                names.push_back(key.second);
                payloads.push_back({*member});
            }
            auto type=Type::sum(inferred_errors_name,std::move(names),
                std::vector<std::vector<std::string>>(members.size(),{"cause"}),std::move(payloads));
            for (const auto& tuple:type.elements) type.type_arguments.push_back(tuple.elements[0]);
            return type;
        }
    };
    // The enum is already specialized, so duplicate payloads must be checked here.
    std::optional<std::uint32_t> collected_error(const Type& actual,const Type& element,const Span& at,bool closing) {
        if (actual==element) return {};
        const auto code=closing?"E_INTERFACE":"E_PROPAGATE";
        const auto& builtin=TypeResolver::builtin_enums();
        std::optional<std::uint32_t> tag;
        if (element.is_sum() && std::none_of(builtin.begin(),builtin.end(),[&](const auto& decl){return decl.name==element.nominal;})) {
            observe_signature("<enum:"+element.nominal+">");
            for (std::uint32_t i=0;i<element.elements.size();++i) {
                const auto& fields=element.elements[i].elements;
                if (fields.size()!=1 || fields.front()!=actual) continue;
                if (tag) {
                    auto message="ambiguous error "+actual.display()+" in "+element.display()+" because both "+
                        element.fields[*tag]+" and "+element.fields[i]+" match. Select a variant explicitly";
                    if (closing) fail(code,std::move(message),at);
                    fail(code,std::move(message),at,{propagation_target()});
                }
                tag=i;
            }
        }
        if (!tag) {
            auto message="cannot propagate error type "+actual.display()+" into "+element.display()+
                ". Expected an exact match or a unique single-field error variant";
            if (closing) fail(code,std::move(message),at);
            fail(code,message+". Convert the error with .map_error(...) before ? or handle it with match",
                 at,{propagation_target()});
        }
        return tag;
    }
    std::optional<std::uint32_t> adapt_error(const Type& actual,const Type& target,const Span& at) {
        if (actual==target) return {};
        const auto& element=target.is_list()?target.elements[0]:target;
        if (inferred_errors(actual)) {
            for (const auto& cause:actual.type_arguments)
                if (cause!=target) collected_error(cause,element,at,false);
            return {};
        }
        return collected_error(actual,element,at,false);
    }
    std::optional<std::uint32_t> propagated_error(const Type& actual,const Span& at) {
        if (inferred_boundary()) return {};
        return adapt_error(actual,return_type().type_arguments[1],at);
    }
    bool inferred_boundary() const {
        return !local_block_ && (pending_result(output_.signature.result) || task_boundary_ || callback_result_hint_ || output_.implicit_script || output_.cell_output.has_value());
    }
    void expect_return(const Type& value,const Type& target,const Span& at) {
        if (!pending_result(target)) return expect(value,target,at);
        if (!value.is_result()) fail("E_TYPE","expected Result["+target.type_arguments[0].display()+
            "], found "+value.display()+"; return Ok(value), Err(cause) or another Result",at);
        expect(value.type_arguments[0],target.type_arguments[0],at);
    }
    void infer_boundary_result() {
        // Observe only the successfully resolved tree, never speculative
        // inference attempts or the independent lifted lambda bodies.
        ErrorSet errors;
        Span origin;
        std::vector<Expression*> uses,returns;
        std::vector<Type*> matches;
        const bool named=pending_result(output_.signature.result);
        auto returned=[&](Expression& value) {
            if (!pending_result(value.type)) errors.add(value.type.type_arguments.at(1),value.span);
            else if (value.kind!=ExprKind::VariantConstruct || value.index!=0)
                fail("E_INFER","cannot infer this return expression; specify Result[T, E]",value.span);
            returns.push_back(&value);
        };
        auto expression=[&](auto&& self,Expression& e)->void {
            for (auto& arg:e.args) self(self,arg);
            if (e.kind!=ExprKind::Propagate) return;
            const auto& candidate=e.args.at(0).type.type_arguments.at(1);
            const auto& result=output_.signature.result;
            if (callback_result_hint_ || (task_boundary_ && result.is_result() && result.type_arguments[1].is_list())) {
                if (!result.is_result()) fail("E_PROPAGATE","lambda must return Result to propagate errors",e.span);
                e.index=adapt_error(candidate,result.type_arguments[1],e.span);
                return;
            }
            if (uses.empty()) origin=e.span;
            errors.add(candidate,e.span);
            uses.push_back(&e);
        };
        auto statements=[&](auto&& self,std::vector<Statement>& body)->void {
            for (auto& stmt:body) {
                if (stmt.kind==StmtKind::LocalBlock) continue;
                if (named && stmt.kind==StmtKind::Return) returned(stmt.expressions.at(0));
                if (named && stmt.match_result && pending_result(*stmt.match_result)) {
                    if (stmt.match_mode!=MatchMode::Return)
                        fail("E_INFER","nested result blocks require an explicit Result[T, E]",stmt.span);
                    matches.push_back(&*stmt.match_result);
                    for (auto& arm:stmt.cases) if (arm.value) returned(*arm.value);
                }
                for (auto& access:stmt.target_path) if (access.index) expression(expression,*access.index);
                for (auto& e:stmt.expressions) expression(expression,e);
                if (stmt.iterator_next) expression(expression,*stmt.iterator_next);
                self(self,stmt.body);self(self,stmt.alternate);
                for (auto& arm:stmt.cases) {
                    if (arm.guard) expression(expression,*arm.guard);
                    self(self,arm.body);
                    if (arm.value) expression(expression,*arm.value);
                }
            }
        };
        statements(statements,output_.body);
        if (output_.cell_output && output_.cell_output->display)
            expression(expression,*output_.cell_output->display);
        if (named && errors.members.empty())
            fail("E_INFER","no error type to infer; return the success type directly or specify Result[T, E]",output_.span);
        if (!uses.empty() || named) {
            // The final operation may itself be fallible. Its Err is a peer
            // of earlier ? exits, never an extra Result in the success type.
            const bool final_result=task_boundary_ && output_.signature.result.is_result();
            if (final_result) errors.add(output_.signature.result.type_arguments[1],origin);
            auto error=errors.finish();
            for (auto* use:uses) {
                const auto& source=use->args[0].type.type_arguments[1];
                if (source!=error && !inferred_errors(source)) use->index=error_tag(error,source).value();
            }
            if (named) {
                auto contract=Type::result(output_.signature.result.type_arguments[0],std::move(error));
                check_type(contract,limits_,output_.span);
                for (auto* type:matches) *type=contract;
                for (auto* value:returns) {
                    if (value->type==contract) continue;
                    if (pending_result(value->type)) {value->type=contract;continue;}
                    // Forward the active cause once, even if the callee's
                    // inferred set is only a subset of this function's set.
                    Expression unwrap{ExprKind::Propagate,contract.type_arguments[0],{},{},{},{},value->span};
                    const auto& cause=value->type.type_arguments[1];
                    if (!inferred_errors(cause)) unwrap.index=error_tag(contract.type_arguments[1],cause).value();
                    unwrap.args.push_back(std::move(*value));
                    Expression ok{ExprKind::VariantConstruct,contract,{},{},{},{},unwrap.span,0};
                    ok.args.push_back(std::move(unwrap));
                    *value=std::move(ok);
                }
                output_.signature.result=std::move(contract);
                return;
            }
            if (final_result) {
                if (error==output_.signature.result.type_arguments[1]) return;
                auto& value=output_.body.front().expressions.front();
                auto success=value.type.type_arguments[0];
                const auto& cause=value.type.type_arguments[1];
                Expression unwrap{ExprKind::Propagate,success,{},{},{},{},value.span};
                if (!inferred_errors(cause)) unwrap.index=error_tag(error,cause).value();
                unwrap.args.push_back(std::move(value));
                value=std::move(unwrap);
                output_.signature.result=std::move(success);
            }
            output_.signature.result=Type::result(std::move(output_.signature.result),std::move(error));
            check_type(output_.signature.result,limits_,origin);
            if (task_boundary_) {
                // A worker has one expression return. Its local ? exits
                // only the worker. Join decides whether to propagate again.
                auto& value=output_.body.front().expressions.front();
                Expression ok{ExprKind::VariantConstruct,output_.signature.result,{},{},{},{},value.span,0};
                ok.args.push_back(std::move(value));
                value=std::move(ok);
            }
        }
    }
    void depth(std::size_t value, const Span& span) const {
        stack_.check();
        if (value > limits_.nesting) fail("E_LIMIT", "HIR nesting budget exceeded", span);
    }
    LocalId bind(const std::string& name, Type type, bool mut, const Span& span) {
        if (name.empty() || name == "_") fail("E_NAME", "binding requires a name in this fragment", span);
        auto& stack = bindings_[name];
        if (!stack.empty() && !scopes_.back().empty() && stack.back() >= scopes_.back().front())
            duplicate_binding(name,span,output_.locals[stack.back()].span);
        if (output_.locals.size() >= std::numeric_limits<LocalId>::max())
            fail("E_LIMIT", "too many local bindings", span);
        auto id = static_cast<LocalId>(output_.locals.size());
        output_.locals.push_back({name,type,mut,span});
        stack.push_back(id);
        scopes_.back().push_back(id);
        return id;
    }
    std::optional<LocalId> view_id(const Expr& e) const {
        if (e.kind!=ExprKind::Name || e.argument_mode!=ParameterMode::Value || !e.args.empty() || !e.specialization.empty()) return {};
        auto found=bindings_.find(e.name);
        if (found==bindings_.end()) return {};
        auto id=found->second.back();
        return output_.locals[id].view?std::optional(id):std::nullopt;
    }
    Expression local_value(LocalId id,const Span& at) const {
        return {ExprKind::Name,output_.locals[id].type,{},id,{},{},at};
    }
    void require_owned_binding(LocalId id,const Span& at) const {
        check_source_available(id,at);
        if (numbering_.contains(id))
            fail("E_ACCESS","a scoped enumeration requires next(), for or an inout Input parameter",at);
        const auto& local=output_.locals[id];
        if (readers_.contains(id))
            fail("E_ACCESS","scoped reader '"+local.name+"' can only be used with next(), for or an inout Reader or Input parameter",at,
                 {{"reader bound here",local.span}});
        if (local.view)
            fail("E_ACCESS","borrowed rest '"+local.name+"' is limited to this case; use indexing, iteration or explicit materialization",at,
                 {{"rest bound here",local.span}});
    }
    LocalId lookup(const std::string& name, const Span& span) const {
        auto it = bindings_.find(name);
        if (it == bindings_.end()) fail("E_NAME", "unknown local binding '" + name + "'", span);
        require_owned_binding(it->second.back(),span);
        return it->second.back();
    }
    std::string visible_name(const std::string& name,const Span& at) {
        if (!namespaces_ || bindings_.contains(name.substr(0,name.find('.')))) return name;
        auto key=std::pair(at.file,name);
        if (auto prior=name_lookups_.find(key);prior!=name_lookups_.end()) return prior->second;
        auto identity=namespaces_->lookup(name,at);
        if (name_lookups_.size()>=limits_.specialization_nodes)
            fail("E_LIMIT","name lookup dependency budget exceeded",at);
        name_lookups_.emplace(std::move(key),identity);
        return identity;
    }
    std::optional<std::string> namespace_path(const Expr& expr,bool allow_specialized_owner=false) const {
        if (!namespaces_) return {};
        std::vector<std::string_view> suffix;
        const auto* node=&expr;
        while (node->kind==ExprKind::Field && node->args.size()==1) {
            suffix.push_back(node->name);
            node=&node->args[0];
            if (!node->specialization.empty() && (!allow_specialized_owner || node!=&expr.args.front())) return {};
        }
        if (node->kind!=ExprKind::Name || bindings_.contains(node->name)) return {};
        auto name=node->name;
        for (auto part=suffix.rbegin();part!=suffix.rend();++part) {name+='.';name+=*part;}
        return name;
    }
    Signatures::const_iterator observe_signature(const std::string& name) {
        auto found=signatures_.find(name);
        if (found!=signatures_.end()) consult(name,found->second,false);
        else {Signature missing;missing.missing=true;dependency(name,std::move(missing));}
        return found;
    }
    void field_access(const Type& owner,const std::string& name,const Span& at) {
        if (owner.kind!=TypeKind::Struct) return;
        // Record absence as well, so making a field module-only invalidates
        // readers in an existing compiler session.
        auto rule=observe_signature(module_field_key(owner.nominal,name));
        if (rule!=signatures_.end() && rule->second.contract_domain!=at.file)
            fail("E_VISIBILITY","field '"+name+"' of "+owner.nominal+" is only accessible inside its module",at);
    }
    Signatures::const_iterator callable(const std::string& name,const Type* expected,const Span& at) {
        auto found=observe_signature(name);
        if (namespaces_ && (found==signatures_.end() || found->second.variant))
            if (const auto* scope=namespaces_->file(at.file)) {
                auto local=observe_signature(variant_alias(scope->module,name));
                if (local!=signatures_.end()) found=local;
            }
        if (expected && expected->is_sum() && name.find('.')==std::string::npos &&
            (found==signatures_.end() || found->second.variant)) {
            auto qualified=observe_signature(expected->nominal+"."+name);
            if (qualified!=signatures_.end() && qualified->second.variant) return qualified;
        }
        return found;
    }
    Signature expand(const Signature& signature,const Span& span) const {
        if (signature.enum_owner.empty()) return signature;
        auto owner=signatures_.find(signature.enum_owner);
        if (owner==signatures_.end()) fail("E_HIR","invalid nominal constructor contract",span);
        const auto& type=owner->second.result;
        if (signature.variant) {
            if (!type.is_sum() || *signature.variant>=type.elements.size()) fail("E_HIR","invalid enum constructor contract",span);
            return {type.elements[*signature.variant].elements,type,type.variant_fields[*signature.variant],true,signature.variant,signature.enum_owner,owner->second.type_parameters};
        }
        if (!type.is_distinct() && type.kind!=TypeKind::Struct) fail("E_HIR","invalid nominal constructor contract",span);
        if (signature.fallible_constructor) {
            // Result stores the success shape in both its payload and type
            // identity. Bound that expansion before cloning a large owner.
            std::size_t nodes=0;
            measure_type(type,1,nodes,span);
            if (nodes>(Limits{}.specialization_nodes-9)/2)
                fail("E_LIMIT","checked constructor Result exceeds structural type budget",span);
        }
        auto result=signature.fallible_constructor?Type::construction_result(type):type;
        Signature expanded{type.elements,std::move(result),type.is_distinct()?std::vector<std::string>{"value"}:type.fields,true,{},signature.enum_owner,owner->second.type_parameters};
        expanded.fallible_constructor=signature.fallible_constructor;
        return expanded;
    }
    void dependency(const std::string& name,Signature value,bool named=false) {
        auto [found,inserted]=dependencies_.try_emplace(name,std::move(value));
        if (!inserted && named) found->second.names=std::move(value.names);
    }
    std::string demand_specialization(const std::string& name,std::vector<Type> arguments,const Span& span) {
        auto key=specialization_name(name,arguments,span);
        auto existing=output_.specializations.find(key);
        if (existing==output_.specializations.end()) {
            if (output_.specializations.size()>=limits_.specializations)
                fail("E_LIMIT","generic function specialization count exceeds implementation budget",span);
            for (const auto& arg:arguments) {
                std::size_t nodes=0;measure_type(arg,1,nodes,span);
                if (requested_nodes_>limits_.specialization_nodes || nodes>limits_.specialization_nodes-requested_nodes_)
                    fail("E_LIMIT","generic specialization request arguments exceed implementation budget",span);
                requested_nodes_+=nodes;
            }
            if (speculative_) speculative_specializations_.push_back(key);
            output_.specializations.emplace(key,SpecializationRequest{name,std::move(arguments),span});
        } else if (existing->second.arguments!=arguments)
            fail("E_HIR","inconsistent specialization identity",span);
        return key;
    }
    void consult(const std::string& name,const Signature& raw,bool named) {
        if (raw.type_parameters.empty() && pending_result(raw.result)) throw NeedResult{name};
        if (auto prior=dependencies_.find(name);prior!=dependencies_.end() &&
            (!named || !prior->second.names.empty() || raw.names.empty())) return;
        auto used=raw;
        if (!raw.constructor && !named) used.names.clear();
        dependency(name,std::move(used),named);
        if (!raw.enum_owner.empty()) dependency(raw.enum_owner,signatures_.at(raw.enum_owner));
    }
    Type instance_result(const std::string& key) {
        auto found=signatures_.find(key);
        if (found==signatures_.end() || pending_result(found->second.result)) {
            NeedResult need{key};
            need.instance=output_.specializations.at(key);
            throw need;
        }
        consult(key,found->second,false);
        return found->second.result;
    }
    void infer_interface_arguments(const Signature& signature,std::vector<std::optional<Type>>& inferred,const Span& span) {
        // Interfaces can determine a result type that is not present in
        // any ordinary parameter, from exact method contract equations.
        // No overload choice or inference through opaque method bodies.
        auto known=[&]{return std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();});};
        for (;;) {
            auto before=known();
            if (static_cast<std::size_t>(before)==inferred.size()) return;
            for (std::size_t i=0;i<signature.constraints.size();++i) {
                if (i>=inferred.size() || !inferred[i]) continue;
                for (const auto& schema:signature.constraints[i]) {
                    if (++inference_work_>200000) fail("E_LIMIT","generic interface inference budget exceeded",span);
                    std::vector<Type> replacements;
                    for (unsigned j=0;j<inferred.size();++j)
                        replacements.push_back(inferred[j].value_or(Type::generic_parameter(j)));
                    std::size_t nodes=0;
                    auto ref=substitute(schema,replacements,1,nodes,span);
                    if (!symbolic(ref)) continue;
                    auto describe=[&](const Type& pattern) {
                        auto names=replacements;
                        for (unsigned j=0;j<names.size();++j)
                            if (names[j].kind==TypeKind::GenericParam)
                                names[j]=Type::named(signature.type_parameters.at(j));
                        std::size_t printed=0;
                        return substitute(pattern,names,1,printed,span).display();
                    };
                    auto key=interface_key(ref.nominal);
                    auto declaration=signatures_.find(key);
                    if (declaration==signatures_.end()) fail("E_HIR","missing interface declaration",span);
                    consult(key,declaration->second,true);
                    std::vector<Type> arguments{*inferred[i]};
                    arguments.insert(arguments.end(),ref.type_arguments.begin(),ref.type_arguments.end());
                    for (const auto& member:declaration->second.names) {
                        if (++inference_work_>200000) fail("E_LIMIT","generic interface inference budget exceeded",span);
                        auto contract=contract_key(ref.nominal,member);
                        const auto& requirement=signatures_.at(contract);
                        consult(contract,requirement,true);
                        auto expected=substitute_contract(requirement,arguments,span);
                        auto actual=find_method(signatures_,*inferred[i],member,span,
                            [&](const auto& name,const auto& sig){consult(name,sig,true);},expected.receiver,&inference_work_,200000);
                        if (!actual && scoped_input(*inferred[i]) && ref.nominal=="Input" && member=="next") {
                            const auto result=scoped_next_type(*inferred[i]);
                            if (!infer_type(expected.result,result,inferred)) {
                                fail("E_INTERFACE",inferred[i]->display()+".next() returns "+result.display()+
                                    ", but the Input constraint requires "+describe(expected.result),span);
                            }
                            continue;
                        }
                        if (!actual && ref.nominal=="Iterable" && member=="iter" && builtin_iterable(*inferred[i])) {
                            auto cursor=builtin_cursor_type(signatures_,*inferred[i],limits_,span,inference_work_,
                                [&](const auto& name,const auto& sig){consult(name,sig,true);});
                            if (!infer_type(expected.result,cursor,inferred))
                                fail("E_INTERFACE","iter() conflicts with the inferred cursor type",span);
                            continue;
                        }
                        if (!actual || actual->signature->type_parameters.size()!=actual->owner_arguments.size())
                            fail("E_INTERFACE","type "+inferred[i]->display()+" has no compatible method '"+member+"' for "+describe(ref),span);
                        consult(actual->key,*actual->signature,true);
                        auto concrete=owner_contract(*actual,span);
                        bool compatible=expected.names==concrete.names && expected.modes==concrete.modes && expected.parameters.size()==concrete.parameters.size() &&
                            infer_type(expected.result,concrete.result,inferred);
                        for (std::size_t j=0;compatible && j<expected.parameters.size();++j)
                            compatible=infer_type(expected.parameters[j],concrete.parameters[j],inferred);
                        if (!compatible)
                            fail("E_INTERFACE","method '"+member+"' of "+inferred[i]->display()+" conflicts with inferred interface "+describe(ref),span);
                    }
                }
            }
            if (known()==before) return;
        }
    }
    std::optional<Value> known_integer(const Expression& expression) {
        if (expression.kind==ExprKind::Literal && expression.type.is_integer()) return expression.literal;
        if (expression.kind==ExprKind::Pos && expression.args[0].kind==ExprKind::Literal)
            return expression.args[0].literal;
        if (expression.kind==ExprKind::Neg && expression.type.is_big_integer() &&
            expression.args[0].kind==ExprKind::Literal) {
            const Value* operand=&*expression.args[0].literal;
            return numeric::evaluate(Op::Neg,expression.type,std::span(&operand,1),expression.span,limits_.mir.bigint_bits);
        }
        return {};
    }
    void contextual_distinct_literal(Expression& value,const Type& target,const Signature& signature) {
        const auto& constructed=signature.fallible_constructor?signature.result.type_arguments[0]:signature.result;
        if (!signature.constructor || !constructed.is_distinct() || !target.is_fixed_integer() || value.type==target) return;
        if (auto known=known_integer(value);known && numeric::representable(*known,target)) {
            value.literal=numeric::convert_exact(*known,target,value.span);
            value.type=target;value.kind=ExprKind::Literal;value.args.clear();
        }
    }
    Expression resolve_lambda(const Expr& input,std::size_t nesting,const Type* expected,
                              std::optional<Expression> immediate={},LambdaUse use=LambdaUse::Ordinary) {
        const auto& span=input.span;
        if (input.args.size()!=1 || input.lambda_parameters.size()!=input.lambda_parameter_spans.size() ||
            !input.specialization.empty() || !input.labels.empty() || input.target)
            fail("E_HIR","malformed lambda expression",span);
        const bool task=use==LambdaUse::Task;
        const bool direct=task || immediate.has_value();
        if (!direct && (!expected || !expected->is_callable()))
            fail("E_INFER","lambda needs an expected function type (including its effect bound)",span);
        if (!direct)
            for (std::size_t i=0;i<expected->parameter_count();++i)
                if (symbolic(expected->elements[i]))
                    fail("E_INFER","cannot infer lambda parameter type yet",span);
        const bool infer_result=direct?!expected:symbolic(expected->callable_result());
        if (input.lambda_parameters.size()!=(task?0:immediate?1:expected->parameter_count()))
            fail("E_ARGUMENT","lambda parameter count does not match expected type",span);
        // Expression-only syntax has no declaration-bearing expression
        // other than nested lambdas. Track their lexical parameter scopes
        // while collecting free local roots, including named call targets.
        std::map<std::string,std::size_t> excluded;
        std::map<std::string,Span> declared;
        Definition child;
        child.name="<lambda:"+output_.name+":"+std::to_string(output_.nested.size())+">";
        if (child.name.size()>65536) fail("E_LIMIT","lifted function identity exceeds budget",span);
        child.span=span;
        child.result=infer_result?Type::unit():(direct?*expected:expected->callable_result());
        if (!direct) {child.effect_upper=expected->callable_effects;child.effect_span=span;}
        for (std::size_t i=0;i<input.lambda_parameters.size();++i) {
            auto name=input.lambda_parameters[i];
            auto site=input.lambda_parameter_spans[i];
            if (name.empty()) fail("E_NAME","lambda parameter requires a name",site);
            if (name!="_") {
                auto [old,added]=declared.emplace(name,site);
                if (!added) fail("E_NAME","duplicate lambda parameter '"+name+"'",site,{{"first parameter",old->second}});
                ++excluded[name];
            } else name="<discard:"+std::to_string(i)+">";
            child.parameters.push_back({name,direct?immediate->type:expected->elements[i],site,
                direct?ParameterMode::Value:expected->parameter_mode(i)});
        }
        std::vector<Expression> captures;
        std::set<LocalId> captured;
        auto capture=[&](const std::string& name,const Span& site) {
            if (excluded.contains(name)) return;
            auto local=bindings_.find(name);
            if (local==bindings_.end()) return;
            auto id=local->second.back();
            require_owned_binding(id,site);
            if (!captured.insert(id).second) return;
            const auto& type=output_.locals[id].type;
            if (type.contains_result())
                fail("E_MUST_USE","lambda cannot snapshot a Result-bearing capture '"+name+"'; handle it before capture",site,
                    {{"binding declared here",output_.locals[id].span}});
            if (captures.size()>=UINT32_MAX) fail("E_LIMIT","too many captures in lambda",site);
            child.parameters.push_back({name,type,site,ParameterMode::Borrow});
            captures.push_back({ExprKind::Name,type,{},id,{}, {},site});
        };
        std::size_t scan_work=0;
        auto scan=[&](auto&& self,const Expr& e,std::size_t level)->void {
            depth(level,e.span);
            if (++scan_work>limits_.specialization_nodes) fail("E_LIMIT","lambda capture analysis budget exhausted",e.span);
            if (e.kind==ExprKind::Lambda) {
                for (const auto& name:e.lambda_parameters) if (name!="_") ++excluded[name];
                for (const auto& arg:e.args) self(self,arg,level+1);
                for (const auto& name:e.lambda_parameters) if (name!="_" && --excluded.at(name)==0) excluded.erase(name);
                return;
            }
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Call)
                capture(e.name.substr(0,e.name.find('.')),e.span);
            for (const auto& arg:e.args) self(self,arg,level+1);
        };
        scan(scan,input.args[0],nesting+1);
        if (!direct && !captures.empty()) {
            std::vector<Type> fields;
            for (const auto& value:captures) fields.push_back(value.type);
            check_type(Type::shared(Type::tuple(std::move(fields))),limits_,span);
        }
        child.body.push_back({StmtKind::Return,{},{},{input.args[0]},{},{},span});
        auto resolver=Resolver(child,signatures_,limits_,namespaces_,this);
        // The outer ? collects the stage error. Supplying a success type
        // should help infer Ok(...), without forcing the stage to return a list.
        auto resolved=infer_result || use==LambdaUse::CollectErrors
            ?resolver.inferred_lambda_body(input.args[0],direct?expected:&expected->callable_result(),use)
            :resolver.run(child);
        resolved.capture_count=direct?0:captures.size();
        check_access(resolved,signatures_,dependencies_);check_must_use(resolved,dependencies_,false);
        for (const auto& [name,request]:resolved.specializations) {
            (void)name;demand_specialization(request.function,request.arguments,request.span);
        }
        auto count=1+resolved.nested_count;
        if (output_.nested_count>limits_.specializations || count>limits_.specializations-output_.nested_count)
            fail("E_LIMIT","lifted lambda function count exceeds implementation budget",span);
        output_.nested_count+=count;
        auto name=resolved.name;auto result=resolved.signature.result;
        output_.nested.push_back(std::move(resolved));
        if (direct) {
            // Pipeline input precedes captures. A scoped worker has only
            // borrowed captures, kept alive until all tasks have joined.
            Expression out{ExprKind::Call,std::move(result),{}, {},std::move(name),{},span};
            if (immediate) {
                out.args.push_back(std::move(*immediate));
                out.argument_modes.push_back(ParameterMode::Value);
            }
            for (auto& capture:captures) {out.args.push_back(std::move(capture));out.argument_modes.push_back(ParameterMode::Borrow);}
            if (captures.empty()) out.argument_modes.clear();
            return out;
        }
        auto callable=*expected;
        if (infer_result) {
            callable.elements.back()=std::move(result);
            check_type(callable,limits_,span);
        }
        return {captures.empty()?ExprKind::FunctionRef:ExprKind::ClosureCreate,std::move(callable),std::move(captures),{},std::move(name),{},span};
    }
    Expression task_call(const Expr& job,std::size_t nesting) {
        const auto& body=job.args.front();
        auto trivial=[](const auto& arg) {
            return arg.kind==ExprKind::Name || arg.kind==ExprKind::Literal || arg.kind==ExprKind::FloatLiteral;
        };
        // Bypass a wrapper only when lowering the call arguments in the
        // parent cannot evaluate any part of the task computation.
        if (body.kind==ExprKind::Call && std::all_of(body.args.begin(),body.args.end(),trivial)) {
            Attempt attempt(*this);
            auto call=expr(body,nesting);
            // ReadGroup carries paths only. Keep per-call limits inside the worker.
            if ((call.kind==ExprKind::Call || (call.args.size()==1 &&
                 (call.kind==ExprKind::FilesReadText || call.kind==ExprKind::FilesReadBytes)))
                && std::all_of(call.args.begin(),call.args.end(),trivial)) {
                attempt.commit();
                return call;
            }
        }
        return resolve_lambda(job,nesting,nullptr,{},LambdaUse::Task);
    }
    // Bind only the function's own parameters. Method owners are already
    // resolved, and explicit constructor specializations still name a full type.
    bool bind_type_prefix(const Expr& input,const Signature& sig,std::vector<std::optional<Type>>& inferred) {
        const auto supplied=input.specialization.size();
        if (!supplied) return !inferred.empty();
        const auto arity=inferred.size()-sig.owner_parameters;
        const bool exact=sig.constructor || sig.variant || sig.fallible_constructor;
        if (supplied>arity || (exact && supplied!=arity))
            fail("E_INFER","'"+input.name+"' expects "+(exact?"":"at most ")+std::to_string(arity)+" generic arguments",input.span);
        for (std::size_t i=0;i<supplied;++i) {
            check_type(input.specialization[i],limits_,input.span);
            inferred[sig.owner_parameters+i]=input.specialization[i];
        }
        return supplied<arity;
    }
    Expression function_reference(const Expr& input,const Type* expected,const Signature& sig,const std::string& resolved_name) {
        const auto& span=input.span;
        if (sig.result.returns_reader()) fail("E_ACCESS","a reader factory requires a direct call in with val or match",span);
        if (sig.constructor || sig.receiver || sig.owner_parameters)
            fail("E_UNSUPPORTED","only named noncapturing functions can form function values in this prototype",span);
        if (expected && !symbolic(*expected) && !expected->is_callable())
            fail("E_TYPE","name '"+input.name+"' denotes a function, not a value of expected type "+expected->display(),span);
        if (expected && !expected->is_callable()) expected=nullptr;
        const bool exact_context=expected && !symbolic(*expected);
        if (!expected && !sig.effect_upper)
            fail("E_INFER","function value '"+input.name+"' needs a known effect bound; annotate its function type or declaration",span);
        std::vector<std::optional<Type>> inferred(sig.type_parameters.size());
        if (bind_type_prefix(input,sig,inferred) && exact_context) {
            if (expected->parameter_count()!=sig.parameters.size()) fail("E_TYPE","function reference parameter count differs from expected type",span);
            for (std::size_t i=0;i<sig.parameters.size();++i)
                if (!infer_type(sig.parameters[i],expected->elements[i],inferred))
                    fail("E_TYPE","function reference parameter type conflicts with expected type",span);
            const auto& wanted=expected->callable_result();
            if (pending_result(sig.result)
                ? !wanted.is_result() || !infer_type(sig.result.type_arguments[0],wanted.type_arguments[0],inferred)
                : !infer_type(sig.result,wanted,inferred))
                fail("E_TYPE","function reference result type conflicts with expected type",span);
        }
        std::vector<Type> arguments;
        for (const auto& arg:inferred) {
            if (!arg) fail("E_INFER","generic function reference requires ::[types] or a concrete expected function type",span);
            arguments.push_back(*arg);
        }
        for (std::size_t i=0;i<sig.constraints.size();++i)
            for (const auto& constraint:sig.constraints[i])
                require_conformance(signatures_,arguments.at(i),instantiate_interface(constraint,arguments,limits_,span),limits_,span,conformance_work_,
                    [&](const std::string& key,const Signature& proof){consult(key,proof,true);});
        auto params=sig.parameters;
        auto result=sig.result;
        if (!arguments.empty()) {
            for (auto& param:params) param=concrete_type(param,arguments,limits_,span);
            result=concrete_type(result,arguments,limits_,span);
        }
        auto bound=expected?expected->callable_effects:*sig.effect_upper;
        if (sig.effect_upper && (*sig.effect_upper&~bound))
            fail("E_EFFECT","function '"+input.name+"' publishes effects "+effects_str(*sig.effect_upper)+
                ", outside expected callable bound "+effects_str(bound),span);
        auto target=arguments.empty()?resolved_name:demand_specialization(resolved_name,std::move(arguments),span);
        if (pending_result(result)) result=instance_result(target);
        auto type=Type::callable(std::move(params),std::move(result),sig.modes,bound);
        check_type(type,limits_,span);
        if (exact_context) expect(type,*expected,span);
        consult(resolved_name,sig,false);
        // Type correctness is required even if lowering proves the
        // enclosing path dead. Retain deferred inferred bound evidence
        // independently from actual FunctionRef operations.
        if (!sig.effect_upper) {
            if (output_.reference_effects.size()>=limits_.mir.effect_work)
                fail("E_LIMIT","function reference evidence exceeds effect analysis budget",span);
            output_.reference_effects.push_back({target,bound,span});
        }
        return {ExprKind::FunctionRef,std::move(type),{}, {},std::move(target),{},span};
    }
    Expression resolve_indirect(const Expr& input,std::size_t nesting,std::optional<Expression> target={}) {
        auto span=input.span;
        if (input.args.empty()) fail("E_HIR","indirect call requires a target",span);
        if (!input.specialization.empty() || !input.owner_specialization.empty())
            fail("E_ARGUMENT","a function value is already specialized",span);
        if (std::any_of(input.labels.begin(),input.labels.end(),[](const auto& label){return !label.empty();}))
            fail("E_ARGUMENT","indirect calls use positional arguments; function types do not contain parameter names",span);
        auto callee=target?std::move(*target):expr(input.args[0],nesting+1);
        auto type=callee.type;
        if (!type.is_callable()) fail("E_TYPE","expression of type "+type.display()+" is not callable",span);
        if (input.args.size()!=type.parameter_count()+1) fail("E_ARGUMENT","wrong argument count for function value",span);
        Expression out{ExprKind::IndirectCall,type.callable_result(),{std::move(callee)}, {},{}, {},span};
        out.argument_modes.push_back(ParameterMode::Value);
        for (std::size_t i=0;i<type.parameter_count();++i) {
            const auto& arg=input.args[i+1];
            auto required=type.parameter_mode(i),supplied=arg.argument_mode;
            if ((required==ParameterMode::Inout || required==ParameterMode::Take || required==ParameterMode::Share) && supplied!=required)
                fail("E_ACCESS","indirect call requires explicit argument mode from its function type",arg.span);
            if (supplied!=ParameterMode::Value && supplied!=required)
                fail("E_ACCESS","argument mode does not match function type",arg.span);
            auto value=call_argument(arg,nesting+1,&type.elements[i]);
            expect(value.type,type.elements[i],value.span);
            out.argument_modes.push_back(required);
            out.args.push_back(std::move(value));
        }
        if (std::all_of(out.argument_modes.begin(),out.argument_modes.end(),[](auto mode){return mode==ParameterMode::Value;}))
            out.argument_modes.clear();
        return out;
    }
    Expression view_index(LocalId id,const Expr& index,std::size_t nesting,const Span& at,bool optional) {
        auto owner=local_value(id,at);
        auto offset=expr(index,nesting+1);
        if (!offset.type.is_integer()) fail("E_TYPE","sequence index must be integer",index.span);
        auto element=owner.type.sequence_element();
        return {optional?ExprKind::GetIndex:ExprKind::Index,optional?Type::option(element):element,
                {std::move(owner),std::move(offset)},{},{},{},at};
    }
    Expression resolve_member(const Expr& input,std::size_t nesting,const Type* expected,bool acquire=false) {
        if (input.args.empty()) fail("E_HIR","member call requires a receiver",input.span);
        const auto& base=input.args.front();
        if (base.kind==ExprKind::Name && bindings_.contains(base.name)) {
            const auto index=bindings_.at(base.name).back();
            if (auto it=numbering_.find(index);it!=numbering_.end()) {
                if (input.name!="next" || input.args.size()!=1 || !input.specialization.empty() ||
                    !input.owner_specialization.empty() || !base.specialization.empty())
                    fail("E_ARGUMENT","a scoped enumeration supports next() without arguments",input.span);
                const auto& loan=it->second;
                auto result=scoped_next_type(loan.logical);
                check_type(result,limits_,input.span);
                const std::string helper=detail::numbered_next_name;
                consult(helper,signatures_.at(helper),false);
                auto target=demand_specialization(helper,loan.logical.type_arguments,input.span);
                Expression call{ExprKind::Call,result,{}, {},std::move(target),{},input.span};
                for (auto id:{loan.source,index,loan.step}) {
                    call.args.push_back(local_value(id,input.span));
                    call.argument_modes.push_back(ParameterMode::Inout);
                }
                return call;
            }
        }
        if (auto id=reader_id(input.args.front())) {
            if (input.name!="next" || input.args.size()!=1 || !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT","a scoped reader supports next() without arguments",input.span);
            auto kind=readers_.at(*id).kind;
            auto result=Type::option(stream_item(kind));
            check_type(result,limits_,input.span);
            return {line_stream(kind)?ExprKind::StreamLinePull:ExprKind::StreamPull,result,{},id,{},{},input.span};
        }
        if (auto base=namespace_path(input.args[0])) {
            auto path=*base+"."+input.name;
            if (visible_name(path,input.span)!=path) {
                auto call=input;
                call.kind=ExprKind::Call;
                call.name=std::move(path);
                call.owner_specialization=std::move(call.args.front().specialization);
                call.args.erase(call.args.begin());
                if (!call.labels.empty()) call.labels.erase(call.labels.begin());
                if (!call.label_spans.empty()) call.label_spans.erase(call.label_spans.begin());
                return resolve_call(call,nesting,expected,false,{},{},acquire);
            }
        }
        if (auto id=view_id(input.args.front())) {
            const auto bounds=*output_.locals[*id].view;
            auto owner=local_value(*id,input.span);
            auto count=local_value(bounds.length,input.span);
            if (input.name!="length" && input.name!="is_empty" && input.name!="get" && input.name!="to_list")
                fail("E_ACCESS","unsupported operation on read-only rest '"+input.args.front().name+"'",input.span);
            if (!input.specialization.empty() || input.args.size()!=(input.name=="get"?2u:1u) ||
                std::any_of(input.labels.begin(),input.labels.end(),[](const auto& label){return !label.empty();}))
                fail("E_ARGUMENT","invalid borrowed range arguments",input.span);
            if (input.name=="length") return count;
            if (input.name=="is_empty") {
                Expression zero{ExprKind::Literal,count.type,{},{},{},Value::integer(count.type,llvm::APInt(64,0)),input.span};
                return {ExprKind::Equal,Type::boolean(),{std::move(count),std::move(zero)},{},{},{},input.span};
            }
            if (input.name=="to_list") {
                auto start=local_value(bounds.begin,input.span);
                Expression stop{ExprKind::Add,count.type,{start,count},{},{},{},input.span};
                auto type=owner.type.slice_type();
                check_type(type,limits_,input.span);
                return {ExprKind::Slice,std::move(type),{owner,start,std::move(stop)},{},{},{},input.span,3};
            }
            return view_index(*id,input.args[1],nesting,input.span,true);
        }
        auto receiver=expr(input.args[0],nesting+1);
        auto method=find_method(signatures_,receiver.type,input.name,input.span,
            [&](const auto& key,const auto& sig){consult(key,sig,true);},true,&conformance_work_,limits_.interface_checks);
        if (!method && input.name=="iter" && builtin_iterable(receiver.type)) {
            if (input.args.size()!=1 || !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT","iter takes no arguments or type parameters",input.span);
            auto cursor=builtin_cursor_type(signatures_,receiver.type,limits_,input.span,conformance_work_,
                [&](const auto& name,const auto& sig){consult(name,sig,true);});
            return make_cursor(std::move(receiver),cursor,nesting+1,input.span);
        }
        if (!method && receiver.type.is_named_product()) {
            auto found=std::find(receiver.type.fields.begin(),receiver.type.fields.end(),input.name);
            if (found!=receiver.type.fields.end()) {
                auto index=static_cast<std::uint32_t>(found-receiver.type.fields.begin());
                if (receiver.type.elements[index].is_callable()) {
                    field_access(receiver.type,input.name,input.span);
                    auto field_type=receiver.type.elements[index];
                    Expression target{ExprKind::Project,std::move(field_type),{std::move(receiver)}, {},{}, {},input.span};
                    target.index=index;
                    return resolve_indirect(input,nesting,std::move(target));
                }
            }
        }
        if (!method && receiver.type.is_char() && (input.name=="code_point" || input.name=="to_text")) {
            if (input.args.size()!=1 || !input.specialization.empty())
                fail("E_ARGUMENT","Char operation takes no arguments or specialization",input.span);
            auto code=input.name=="code_point";
            return {code?ExprKind::CodePoint:ExprKind::CharText,code?Type::natural(32):Type::text(),
                    {std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method && receiver.type.is_shared() && input.name=="get") {
            if (input.args.size()!=1 || !input.specialization.empty())
                fail("E_ARGUMENT","Shared.get takes no arguments or specialization",input.span);
            auto type=receiver.type.elements[0];
            return {ExprKind::SharedGet,std::move(type),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method && receiver.type.is_array() && receiver.type.sequence_element()==Type::natural(8) && input.name=="to_bytes") {
            if (input.args.size()!=1 || !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT","Array.to_bytes takes no arguments or type parameters",input.span);
            return {ExprKind::ArrayToBytes,Type::bytes(),{std::move(receiver)},{},{},{},input.span};
        }
        if (!method && (receiver.type.is_list() || receiver.type==Type::bytes()) && input.name=="to_array") {
            const bool bytes=receiver.type==Type::bytes();
            const std::string operation=bytes?"Bytes.to_array":"List.to_array";
            const auto& at=input.span;
            if (input.args.size()!=2 || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || input.args[1].argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT",operation+" takes one positional compile-time length",at);
            if (receiver.type.contains_result())
                fail("E_MUST_USE","List.to_array could discard unhandled results on length mismatch",at);
            auto extent=array_extent(expr(input.args[1],nesting+1),operation);
            auto array=Type::array(receiver.type.sequence_element(),extent);
            auto result=Type::option(array);
            check_type(result,limits_,at);
            // Bind once so the guard and conversion observe the same snapshot.
            auto id=hidden_local(receiver.type,at,"<array source>");
            auto u64=Type::natural(64);
            Expression length{bytes?ExprKind::ByteLength:ExprKind::ListLength,u64,{local_value(id,at)},{},{},{},at};
            Expression expected_size{ExprKind::Literal,u64,{},{},{},Value::integer(u64,llvm::APInt(64,extent)),at};
            Expression equal{ExprKind::Equal,Type::boolean(),{std::move(length),std::move(expected_size)},{},{},{},at};
            Expression converted{bytes?ExprKind::BytesToArray:ExprKind::ListToArray,array,{local_value(id,at)},{},{},{},at};
            Expression some{ExprKind::VariantConstruct,result,{std::move(converted)},{},{},{},at,1};
            Expression none{ExprKind::VariantConstruct,result,{},{},{},{},at,0};
            Expression checked{ExprKind::If,result,{std::move(equal),std::move(some),std::move(none)},{},{},{},at};
            return {ExprKind::Pipe,result,{std::move(receiver),std::move(checked)},id,{},{},at};
        }
        if (!method && receiver.type.is_list() && input.name=="append") {
            if (input.args.size()!=2 || !input.labels.empty() || !input.specialization.empty())
                fail("E_ARGUMENT","List.append takes one positional element",input.span);
            auto value=expr(input.args[1],nesting+1,&receiver.type.elements[0]);
            expect(value.type,receiver.type.elements[0],value.span);
            Expression out{ExprKind::ListAppendInout,Type::unit(),{std::move(receiver),std::move(value)}, {},{}, {},input.span};
            out.argument_modes={ParameterMode::Inout,ParameterMode::Value};return out;
        }
        if (!method && (receiver.type.is_blob() || receiver.type.is_collection()) && input.name=="is_empty") {
            if (input.args.size()!=1 || !input.specialization.empty())
                fail("E_ARGUMENT","is_empty takes no arguments or specialization",input.span);
            auto length=receiver.type.is_blob()?ExprKind::ByteLength:
                receiver.type.is_list()?ExprKind::ListLength:ExprKind::ArrayLength;
            auto size=Type::natural(64);
            Expression count{length,size,{std::move(receiver)},{},{},{},input.span};
            Expression zero{ExprKind::Literal,size,{},{},{},Value::integer(size,llvm::APInt(64,0)),input.span};
            return {ExprKind::Equal,Type::boolean(),{std::move(count),std::move(zero)},{},{},{},input.span};
        }
        if (!method && receiver.type.is_collection() && input.name=="length") {
            if (input.args.size()!=1 || !input.specialization.empty())
                fail("E_ARGUMENT","sequence length takes no arguments or specialization",input.span);
            return {receiver.type.is_list()?ExprKind::ListLength:ExprKind::ArrayLength,Type::natural(64),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method && ((receiver.type.is_blob() && (input.name=="get" || input.name=="try_slice")) ||
                        (receiver.type.is_collection() && (input.name=="get" || input.name=="try_slice")))) {
            if (!input.specialization.empty()) fail("E_INFER","sequence operation is not generic",input.span);
            auto get=input.name=="get";
            if ((get && input.args.size()!=2) || (!get && input.args.size()!=3 && input.args.size()!=4))
                fail("E_ARGUMENT","get takes one index; try_slice takes start, stop and optional step",input.span);
            for (const auto& label:input.labels) if (!label.empty()) fail("E_ARGUMENT","sequence operation uses positional bounds",input.span);
            auto result=get?Type::option(receiver.type.sequence_element()):
                Type::slice_result(receiver.type.slice_type());
            check_type(result,limits_,input.span);
            Expression out{get?ExprKind::GetIndex:ExprKind::TrySlice,std::move(result),{std::move(receiver)}, {},{}, {},input.span};
            for (std::size_t i=1;i<input.args.size();++i) {
                auto value=expr(input.args[i],nesting+1);
                if (!value.type.is_integer()) fail("E_TYPE","sequence index/bound must be integer",value.span);
                out.args.push_back(std::move(value));
            }
            if (!get) out.index=input.args.size()==3?3u:7u;
            return out;
        }
        if (!method && receiver.type.is_blob() && input.name=="join") {
            if (input.args.size()!=2 || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || input.args[1].argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT",receiver.type.display()+".join takes one positional list",input.span);
            auto type=Type::list(receiver.type);
            auto parts=expr(input.args[1],nesting+1,&type);
            expect(parts.type,type,parts.span);
            return {ExprKind::JoinList,receiver.type,{std::move(receiver),std::move(parts)}, {},{}, {},input.span};
        }
        if (!method && receiver.type.is_text() && (input.name=="trim_byte_range" || input.name=="next_field_byte_range")) {
            bool trim=input.name=="trim_byte_range";
            if (input.args.size()!=(trim?1u:2u) || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || (!trim && input.args[1].argument_mode!=ParameterMode::Value))
                fail("E_ARGUMENT",trim?"Text.trim_byte_range takes no arguments":
                    "Text.next_field_byte_range takes one positional UInt[64] byte offset",input.span);
            auto u64=Type::natural(64);
            auto pair=Type::tuple({u64,u64});
            Expression out{ExprKind::TextBounds,trim?pair:Type::option(pair),{std::move(receiver)},{},{},{},input.span};
            if (!trim) {
                auto start=expr(input.args[1],nesting+1,&u64);
                expect(start.type,u64,start.span);
                out.args.push_back(std::move(start));
            }
            return out;
        }
        if (!method && receiver.type==Type::bytes() && (input.name=="find" || input.name=="find_any" || input.name=="skip_any")) {
            if ((input.args.size()!=2 && input.args.size()!=3) || !input.labels.empty() ||
                !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT","Bytes."+input.name+" takes positional Bytes and optional UInt[64] start",input.span);
            std::vector<Expression> args;
            args.push_back(std::move(receiver));
            for (std::size_t i=1;i<input.args.size();++i) {
                if (input.args[i].argument_mode!=ParameterMode::Value)
                    fail("E_ARGUMENT","Bytes."+input.name+" requires ordinary arguments",input.span);
                auto type=i==1?Type::bytes():Type::natural(64);
                args.push_back(expr(input.args[i],nesting+1,&type));
                expect(args.back().type,type,args.back().span);
            }
            if (input.name=="skip_any")
                return {ExprKind::SkipAnyByte,Type::natural(64),std::move(args), {},{}, {},input.span};
            return {input.name=="find"?ExprKind::FindBytes:ExprKind::FindAnyByte,Type::option(Type::natural(64)),std::move(args), {},{}, {},input.span};
        }
        if (!method && receiver.type==Type::bytes() && input.name=="count_byte") {
            if (input.args.size()!=2 || !input.labels.empty() || !input.specialization.empty())
                fail("E_ARGUMENT","Bytes.count_byte takes one positional UInt[8]",input.span);
            auto byte=Type::natural(8);
            auto value=expr(input.args[1],nesting+1,&byte);
            expect(value.type,byte,value.span);
            return {ExprKind::CountByte,Type::natural(64),{std::move(receiver),std::move(value)}, {},{}, {},input.span};
        }
        if (!method && receiver.type.is_blob()) {
            std::optional<ExprKind> kind;
            Type result=Type::natural(64);
            if (input.name=="byte_length") kind=ExprKind::ByteLength;
            else if (receiver.type.is_text() && input.name=="scalar_length") kind=ExprKind::ScalarLength;
            else if (receiver.type.is_text() && input.name=="encode_utf8") {kind=ExprKind::EncodeUtf8;result=Type::bytes();}
            else if (!receiver.type.is_text() && input.name=="decode_utf8") {kind=ExprKind::DecodeUtf8;result=Type::decode_result();}
            if (kind) {
                if (input.args.size()!=1) fail("E_ARGUMENT","Text/Bytes operation takes no runtime arguments",input.span);
                if (!input.specialization.empty()) fail("E_INFER","Text/Bytes operation is not generic",input.span);
                return {*kind,std::move(result),{std::move(receiver)}, {},{}, {},input.span};
            }
        }
        if (!method && input.name=="parse_float" && receiver.type.is_text()) {
            if (input.args.size()!=1) fail("E_ARGUMENT","parse_float takes no runtime arguments",input.span);
            const Type* target=nullptr;
            if (input.specialization.size()==1) target=&input.specialization[0];
            else if (input.specialization.empty() && expected && expected->is_result())
                target=&expected->type_arguments[0];
            if (!target) fail("E_INFER","parse_float requires a Float type argument or an expected Result type",input.span);
            check_type(*target,limits_,input.span);
            if (!target->is_float()) fail("E_TYPE","parse_float expects Float[32] or Float[64]",input.span);
            return {ExprKind::ParseFloat,Type::float_parse_result(*target),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method && input.name=="to_text" && receiver.type.is_float()) {
            if (input.args.size()!=1) fail("E_ARGUMENT","Float.to_text takes no runtime arguments",input.span);
            if (!input.specialization.empty()) fail("E_INFER","Float.to_text is not generic",input.span);
            return {ExprKind::FloatText,Type::text(),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method && receiver.type.is_fixed_number() && (input.name=="to_le_bytes" || input.name=="to_be_bytes")) {
            if (input.args.size()!=1 || !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT",input.name+" takes no arguments or type parameters",input.span);
            return {input.name=="to_le_bytes"?ExprKind::WriteLE:ExprKind::WriteBE,Type::bytes(),{std::move(receiver)},{},{},{},input.span};
        }
        if (!method && receiver.type==Type::bytes() && (input.name=="read_le" || input.name=="read_be" ||
                                                        input.name=="read_le_at" || input.name=="read_be_at")) {
            const bool at=input.name.ends_with("_at");
            if (input.args.size()!=(at?2u:1u) || !input.owner_specialization.empty() || !input.labels.empty() ||
                (at && input.args[1].argument_mode!=ParameterMode::Value))
                fail("E_ARGUMENT",input.name+(at?" takes one positional UInt[64] byte offset":" takes no runtime arguments"),input.span);
            if (input.specialization.size()!=1)
                fail("E_INFER",input.name+" requires one explicit fixed-width integer or Float type",input.span);
            const auto& target=input.specialization.front();
            check_type(target,limits_,input.span);
            if (!target.is_fixed_number()) fail("E_TYPE",input.name+" requires a fixed-width integer or Float type",input.span);
            auto result=Type::option(target);
            check_type(result,limits_,input.span);
            auto kind=input.name.starts_with("read_le")?ExprKind::ReadLE:ExprKind::ReadBE;
            Expression out{kind,std::move(result),{std::move(receiver)},{},{},{},input.span};
            if (at) {
                auto offset=Type::natural(64);
                out.args.push_back(expr(input.args[1],nesting+1,&offset));
                expect(out.args.back().type,offset,out.args.back().span);
            }
            return out;
        }
        if (!method && input.name=="try_as" && receiver.type.is_integer()) {
            if (input.args.size()!=1) fail("E_ARGUMENT","try_as takes no runtime arguments",input.span);
            if (input.specialization.size()!=1) fail("E_INFER","try_as requires exactly one explicit target type",input.span);
            const auto& target=input.specialization[0];
            check_type(target,limits_,input.span);
            const auto& base=target.is_distinct()?target.elements[0]:target;
            if (!base.is_integer() && !target.is_char()) fail("E_TYPE","integer try_as requires an integer, integer distinct or Char target",input.span);
            auto result=Type::conversion_result(target);
            check_type(result,limits_,input.span);
            return {ExprKind::TryConvert,std::move(result),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method) fail("E_NAME","type "+receiver.type.display()+" has no receiver method '"+input.name+"'",input.span);
        auto call=input;
        call.kind=ExprKind::Call;
        call.name=method->key;
        return resolve_call(call,nesting,expected,false,std::move(receiver),std::move(method->owner_arguments),acquire);
    }
    static Expression transfer_value(Expression value) {
        auto site=value.span;
        Expression transfer{ExprKind::IdentityValue,value.type,{std::move(value)},{},{},{},site};
        transfer.argument_modes={ParameterMode::Take};
        return transfer;
    }
    Expression transfer_binding(const Expr& e) const {
        if (e.kind!=ExprKind::Name || !e.args.empty() || !e.specialization.empty())
            fail("E_MOVE","take requires a whole local binding",e.span);
        return transfer_value(local_value(lookup(e.name,e.span),e.span));
    }
    Expression call_argument(const Expr& arg,std::size_t nesting,const Type* expected=nullptr) {
        if (arg.argument_mode==ParameterMode::Value) return expr(arg,nesting,expected);
        auto ordinary=arg;ordinary.argument_mode=ParameterMode::Value;
        if (arg.argument_mode==ParameterMode::Inout && expected && expected->is_reader()) {
            auto id=reader_id(ordinary);
            if (!id) fail("E_ACCESS","inout Reader requires a scoped reader or reader parameter",arg.span);
            return local_value(*id,arg.span);
        }
        auto value=expr(ordinary,nesting,expected);
        if ((arg.argument_mode==ParameterMode::Take || arg.argument_mode==ParameterMode::Inout) &&
            ordinary.kind!=ExprKind::Cast && value.kind==ExprKind::FunctionWiden && expression_place(value.args[0]))
            fail("E_TYPE","take/inout of a callable place requires its exact function type; implicit effect widening would change the place contract",arg.span);
        return value;
    }
    bool stream_source(const Expr& e) {
        if (e.kind!=ExprKind::Call) return false;
        const bool standard=e.name=="stdin.lines" || e.name=="stdin.chunks" || e.name=="stdin.text_chunks";
        return (standard || e.name=="files.lines" || e.name=="files.chunks" || e.name=="files.text_chunks") &&
            !bindings_.contains(standard?"stdin":"files") && visible_name(e.name,e.span)==e.name && !signatures_.contains(e.name);
    }
    static void check_enumerate_arguments(const Expr& operand,bool scoped=false) {
        const auto count=operand.args.size();
        if (count<1 || count>2 || operand.argument_mode!=ParameterMode::Value ||
            !operand.specialization.empty() || !operand.owner_specialization.empty() ||
            (!operand.labels.empty() && (operand.labels.size()!=count || !operand.labels[0].empty() ||
             (count==2 && !operand.labels[1].empty() && operand.labels[1]!="start"))) ||
            operand.args[0].argument_mode!=(scoped?ParameterMode::Inout:ParameterMode::Value) ||
            (count==2 && operand.args[1].argument_mode!=ParameterMode::Value))
            fail("E_ARGUMENT",scoped?"expected enumerate(inout source, start = UInt[64])":"expected enumerate(source, start = UInt[64])",operand.span);
    }
    static bool implicit_range_start(const Expr& call) {
        return call.args.size()==1 || (call.args.size()==2 &&
            std::find(call.labels.begin(),call.labels.end(),"step")!=call.labels.end());
    }
    // Map source arguments to parameters without changing evaluation order.
    static std::vector<std::size_t> argument_positions(const Expr& input,std::span<const std::string> names,
                                                       std::size_t count,Expression& out) {
        std::vector<std::size_t> positions(input.args.size());
        std::iota(positions.begin(),positions.end(),0);
        if (!input.labels.empty()) {
            if (names.size()!=count) fail("E_ARGUMENT","named arguments require a named contract",input.span);
            out.order.resize(count,UINT32_MAX);
            std::vector<std::optional<std::size_t>> supplied(count);
            bool named=false;
            std::size_t next=0;
            for (std::size_t i=0;i<input.args.size();++i) {
                const auto& label=input.labels[i];
                const auto& site=input.label_spans.empty()?input.args[i].span:input.label_spans[i];
                std::size_t pos;
                if (label.empty()) {
                    if (named) fail("E_ARGUMENT","positional argument follows a named argument",site);
                    pos=next++;
                } else {
                    named=true;
                    auto it=std::find(names.begin(),names.end(),label);
                    if (it==names.end()) fail("E_ARGUMENT","unknown parameter or field '"+label+"'",site);
                    pos=static_cast<std::size_t>(it-names.begin());
                }
                if (supplied[pos]) fail("E_ARGUMENT","parameter or field '"+names[pos]+"' supplied twice",site,
                    {{"previous argument",input.label_spans.empty()?input.args[*supplied[pos]].span:input.label_spans[*supplied[pos]]}});
                supplied[pos]=i; positions[i]=pos; out.order[pos]=static_cast<std::uint32_t>(i);
            }
        }
        return positions;
    }
    Expression timeout_argument(const Expr& arg,std::size_t nesting) {
        const auto type=Type::natural(32);
        const auto optional=Type::option(type);
        const bool constructor=arg.name=="Some" || arg.name=="None" ||
                               arg.name=="Option.Some" || arg.name=="Option.None";
        auto value=expr(arg,nesting,constructor?&optional:&type);
        if (value.type!=optional && value.type!=type)
            fail("E_TYPE","timeout_ms expects UInt[32] or Option[UInt[32]]",arg.span);
        return value;
    }
    Expression process_call(const Expr& input,std::size_t nesting,bool pipeline) {
        const auto& s=input.span;
        static const std::string capture_names[]{"executable","arguments","timeout_ms","stdin"};
        static const std::string pipeline_names[]{"commands","timeout_ms","stdin"};
        const std::span<const std::string> names=pipeline?std::span<const std::string>(pipeline_names):
                                                         std::span<const std::string>(capture_names);
        if (input.args.empty() || input.args.size()>names.size() || !input.specialization.empty())
            fail("E_ARGUMENT",pipeline?"process.pipeline expects commands and optional timeout_ms, stdin":
                                        "process.capture expects executable and optional arguments, timeout_ms, stdin",s);
        Expression out{pipeline?ExprKind::ProcessPipeline:ExprKind::ProcessCapture,
                       pipeline?Type::pipeline_result():Type::process_result(),{},{},{},{},s};
        auto positions=argument_positions(input,names,names.size(),out);
        if (out.order.empty()) {
            out.order.resize(names.size(),UINT32_MAX);
            std::iota(out.order.begin(),out.order.begin()+input.args.size(),0);
        }
        if (out.order[0]==UINT32_MAX) fail("E_ARGUMENT","missing required parameter '"+names[0]+"'",s);
        auto words=Type::list(Type::text());
        const auto timeout=names.size()-2;
        for (std::size_t i=0;i<input.args.size();++i) {
            const auto& arg=input.args[i];
            auto pos=positions[i];
            if (arg.argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT","expected value argument '"+names[pos]+"'",arg.span);
            if (pos==timeout) out.args.push_back(timeout_argument(arg,nesting+1));
            else {
                auto type=pos==0?(pipeline?Type::list(words):Type::text()):pos==1?words:Type::bytes();
                out.args.push_back(expr(arg,nesting+1,&type));
                expect(out.args.back().type,type,arg.span);
            }
        }
        if (!pipeline && out.order[1]==UINT32_MAX) {
            out.order[1]=out.args.size();
            out.args.push_back({ExprKind::List,words,{},{},{},{},s});
        }
        if (out.order[timeout]==UINT32_MAX) {
            out.order[timeout]=out.args.size();
            out.args.push_back({ExprKind::VariantConstruct,Type::option(Type::natural(32)),{},{},{},{},s,0});
        }
        if (out.order.back()==UINT32_MAX) out.order.pop_back();
        return out;
    }
    Expression resolve_call(const Expr& input,std::size_t nesting,const Type* expected,bool bare=false,
                            std::optional<Expression> receiver={},std::vector<Type> owner_arguments={},bool acquire=false) {
        const auto& s=input.span;
        auto name=receiver?input.name:visible_name(input.name,s);
        auto dot=name.find('.');
        auto root=name.substr(0,dot);
        // Consuming receiver calls deliberately use a qualified form:
        // Type.method(take object, ...). Ordinary obj.method() never
        // silently consumes self. Generic owner arguments may be inferred
        // from that explicitly supplied receiver, or specified as usual.
        if (!receiver && dot!=std::string::npos && !bindings_.contains(root) && !input.args.empty() &&
            input.args[0].argument_mode==ParameterMode::Take) {
            auto owner=observe_signature("<type:"+root+">");
            if (owner==signatures_.end()) owner=observe_signature("<enum:"+root+">");
            // Non-generic structures store their schema directly on the
            // constructor. Generic owners and enums have separate entries.
            if (owner==signatures_.end()) {
                auto direct=observe_signature(root);
                if (direct!=signatures_.end() && direct->second.constructor &&
                    direct->second.enum_owner.empty() && direct->second.result.nominal==root)
                    owner=direct;
            }
            if (owner!=signatures_.end()) {
                Attempt attempt(*this);
                std::optional<Expression> object;
                std::optional<Type> target;
                if (!input.owner_specialization.empty())
                    target=instantiate(owner->second.result,input.owner_specialization,limits_,s);
                else if (owner->second.type_parameters.empty()) target=owner->second.result;
                else {
                    object=call_argument(input.args[0],nesting+1);
                    if (object->type.kind==owner->second.result.kind && object->type.nominal==owner->second.result.nominal)
                        target=object->type;
                }
                if (target) {
                    auto method=find_method(signatures_,*target,name.substr(dot+1),s,
                        [&](const auto& key,const auto& sig){consult(key,sig,true);},true,&conformance_work_,limits_.interface_checks);
                    if (method && method->signature->mode(0)==ParameterMode::Take) {
                        if (!input.labels.empty() && !input.labels[0].empty() && input.labels[0]!="self")
                            fail("E_ARGUMENT","consuming receiver must be the first explicit argument",input.args[0].span);
                        if (!object) object=call_argument(input.args[0],nesting+1,&*target);
                        expect(object->type,*target,object->span);
                        auto call=input;
                        call.name=method->key;call.owner_specialization.clear();
                        consult(owner->first,owner->second,true);
                        attempt.commit();
                        return resolve_call(call,nesting,expected,false,std::move(object),std::move(method->owner_arguments));
                    }
                }
            }
        }
        if (!input.owner_specialization.empty()) {
            if (receiver || dot==std::string::npos || bindings_.contains(root))
                fail("E_INFER","explicit owner specialization requires a type namespace",s);
            auto owner=observe_signature("<type:"+root+">");
            if (owner==signatures_.end()) owner=observe_signature("<enum:"+root+">");
            if (owner==signatures_.end()) fail("E_NAME","unknown generic type namespace '"+root+"'",s);
            auto target=instantiate(owner->second.result,input.owner_specialization,limits_,s);
            consult(owner->first,owner->second,true);
            auto method=find_method(signatures_,target,name.substr(dot+1),s,
                [&](const auto& key,const auto& sig){consult(key,sig,true);},false,&conformance_work_,limits_.interface_checks);
            auto call=input;
            call.owner_specialization.clear();
            if (method) {
                call.name=method->key;
                return resolve_call(call,nesting,expected,false,{},std::move(method->owner_arguments));
            }
            // Enum constructor qualification uses owner type arguments,
            // not a second independent generic argument list.
            auto variant=signatures_.find(name);
            if (variant==signatures_.end() || (!variant->second.variant && !variant->second.fallible_constructor))
                fail("E_NAME","type "+target.display()+" has no associated function '"+name.substr(dot+1)+"'",s);
            if (!call.specialization.empty()) fail("E_INFER","constructor cannot have two specialization lists",s);
            call.specialization=input.owner_specialization;
            return resolve_call(call,nesting,expected,bare);
        }
        if (!receiver && bindings_.contains(root)) {
            if (dot==std::string::npos) {
                if (bare) fail("E_TYPE","local binding is not an enum namespace",s);
                auto call=input;
                call.kind=ExprKind::IndirectCall;call.name.clear();
                call.args.insert(call.args.begin(),Expr{ExprKind::Name,{},root,{},Span{s.file,s.begin,s.begin+root.size()}});
                if (!call.labels.empty()) {call.labels.insert(call.labels.begin(),"");call.label_spans.insert(call.label_spans.begin(),s);}
                return resolve_indirect(call,nesting);
            }
            if (bare) fail("E_TYPE","local binding is not an enum namespace",s);
            auto member=input;
            member.kind=ExprKind::MemberCall;
            member.name=name.substr(dot+1);
            member.args.insert(member.args.begin(),Expr{ExprKind::Name,{},root,{},Span{s.file,s.begin,s.begin+root.size()}});
            if (!member.labels.empty()) {
                member.labels.insert(member.labels.begin(),"");
                member.label_spans.insert(member.label_spans.begin(),s);
            }
            return resolve_member(member,nesting,expected);
        }
        if (name=="Shared" && !receiver && !bare && !signatures_.contains(name)) {
            if (input.args.size()!=1 || (!input.labels.empty() && !input.labels[0].empty()) || input.specialization.size()>1)
                fail("E_ARGUMENT","Shared takes one positional value and at most one type argument",s);
            const Type* hint=!input.specialization.empty()?&input.specialization[0]:
                expected && expected->is_shared()?&expected->elements[0]:nullptr;
            auto value=expr(input.args[0],nesting+1,hint);
            if (hint) expect(value.type,*hint,value.span);
            auto type=Type::shared(value.type);
            check_type(type,limits_,s);
            return {ExprKind::SharedCreate,std::move(type),{std::move(value)}, {},{}, {},s};
        }
        if (name=="enumerate" && !receiver && !bare && !bindings_.contains(name) && !signatures_.contains(name)) {
            Signature missing;missing.missing=true;dependency(name,std::move(missing));
            check_enumerate_arguments(input);
            if (stream_source(input.args[0]))
                fail("E_ACCESS","a stream must be traversed directly in for; use for (index, item) in enumerate(stream)",input.args[0].span);
            Expr factory=input;
            factory.name="Enumerated";
            if (factory.args.size()==1) {
                factory.args.push_back({ExprKind::Literal,{},{},Value::integer(Type::natural(64),llvm::APInt(64,0)),s});
                if (!factory.labels.empty()) factory.labels.push_back("start");
                if (!factory.label_spans.empty()) factory.label_spans.push_back(s);
            }
            return resolve_call(factory,nesting,expected);
        }
        const bool core_range=name=="range" && !receiver && !bare && signatures_.contains("range") &&
            signatures_.at("range").type_parameters.size()==2 && signatures_.at("range").result.nominal=="Range";
        if (core_range && input.args.size()<3) {
            auto call=input;
            auto named=[&](std::string_view label) {
                return std::find(input.labels.begin(),input.labels.end(),label)!=input.labels.end();
            };
            const bool step=named("step");
            if (input.args.empty() || (input.args.size()==1 && (step || named("start"))) ||
                (step && named("start")))
                fail("E_ARGUMENT","range requires a stop bound. Use range(stop), range(start, stop) or range(start, stop, step)",s);
            if (implicit_range_start(input)) {
                // Insert a contextual literal. The supplied bound must determine
                // the endpoint type, including signed one-bit and wrapping types.
                call.args.insert(call.args.begin(),Expr{ExprKind::Literal,{},{},Value::big_integer(llvm::APInt(1,0)),s});
                if (!call.labels.empty()) call.labels.insert(call.labels.begin(),"");
                if (!call.label_spans.empty()) call.label_spans.insert(call.label_spans.begin(),s);
            }
            if (!step) {
                call.args.push_back({ExprKind::Literal,{},{},Value::integer(Type::natural(1),llvm::APInt(1,1)),s});
                if (!call.labels.empty()) call.labels.push_back("step");
                if (!call.label_spans.empty()) call.label_spans.push_back(s);
                if (call.specialization.size()==1) call.specialization.push_back(Type::natural(1));
            }
            return resolve_call(call,nesting,expected);
        }
        if ((name=="<core:read>" || name=="<core:length>") && !receiver && !bare) {
            const bool read=name=="<core:read>";
            if (input.args.size()!=(read?2u:1u) || s.file!=detail::iteration_file)
                fail("E_HIR","invalid internal cursor operation",s);
            auto source=expr(input.args[0],nesting+1);
            auto type=source.type;
            if (!type.is_blob() && !type.is_collection()) fail("E_TYPE","expected a sequence",s);
            auto u64=Type::natural(64);
            if (!read) {
                auto kind=type.is_blob()?ExprKind::ByteLength:type.is_array()?ExprKind::ArrayLength:ExprKind::ListLength;
                return {kind,u64,{std::move(source)},{},{},{},s};
            }
            auto position=expr(input.args[1],nesting+1,&u64);
            expect(position.type,u64,s);
            auto item=type.sequence_element();
            auto pair=Type::tuple({item,u64});
            if (type.is_text()) return {ExprKind::TextNext,pair,{std::move(source),std::move(position)},{},{},{},s};
            Expression value{ExprKind::Index,item,{std::move(source),position},{},{},{},s};
            Expression one{ExprKind::Literal,u64,{},{},{},Value::integer(u64,llvm::APInt(64,1)),s};
            Expression after{ExprKind::Add,u64,{std::move(position),std::move(one)},{},{},{},s};
            return {ExprKind::Tuple,pair,{std::move(value),std::move(after)},{},{},{},s};
        }
        if (name=="<core:range_advance>" && !receiver && !bare) {
            if (input.args.size()!=3 || !input.labels.empty() || !input.specialization.empty())
                fail("E_HIR","invalid internal range advancement",s);
            auto current=expr(input.args[0],nesting+1);
            auto stop=expr(input.args[1],nesting+1,&current.type);
            auto step=expr(input.args[2],nesting+1);
            if (!current.type.is_integer() || current.type!=stop.type || !step.type.is_integer())
                fail("E_TYPE","range endpoints must share an exact integer type and step must be integer",s);
            auto type=current.type;
            return {ExprKind::RangeAdvance,std::move(type),{std::move(current),std::move(stop),std::move(step)}, {},{}, {},s};
        }
        if (!receiver && !bare && !signatures_.contains(name) &&
            (name=="console.write" || name=="console.write_line" || name=="console.write_bytes" ||
             name=="stdout.write" || name=="stdout.write_line" || name=="stdout.write_bytes" ||
             name=="stderr.write" || name=="stderr.write_line" || name=="stderr.write_bytes")) {
            Signature missing; missing.missing=true; dependency(name,std::move(missing));
            const bool binary=name.ends_with(".write_bytes"), line=name.ends_with(".write_line");
            const auto kind=name.starts_with("stderr.")?
                (binary?ExprKind::StderrWriteBytes:line?ExprKind::StderrWriteLine:ExprKind::StderrWrite):
                (binary?ExprKind::ConsoleWriteBytes:line?ExprKind::ConsoleWriteLine:ExprKind::ConsoleWrite);
            if (input.args.size()!=1 || !input.specialization.empty() ||
                (!input.labels.empty() && !input.labels[0].empty() && input.labels[0]!=(binary?"data":"text")) ||
                input.args[0].argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT",binary?"write_bytes takes one ordinary Bytes argument":"console write takes one ordinary Text argument",s);
            auto type=binary?Type::bytes():Type::text();
            auto value=expr(input.args[0],nesting+1,&type);
            expect(value.type,type,value.span);
            return {kind,Type::console_result(),{std::move(value)}, {},{}, {},s};
        }
        if ((name=="process.pipeline" || name=="process.capture") && !receiver && !bare && !signatures_.contains(name)) {
            Signature missing; missing.missing=true; dependency(name,std::move(missing));
            return process_call(input,nesting,name=="process.pipeline");
        }
        const bool read_file=name=="files.read_text" || name=="files.read_bytes";
        const bool write_file=name=="files.write_text" || name=="files.write_bytes";
        if ((read_file || write_file) && !receiver && !bare && !signatures_.contains(name)) {
            Signature missing; missing.missing=true; dependency(name,std::move(missing));
            if ((write_file?(input.args.size()!=2 && input.args.size()!=3):(input.args.size()!=1 && input.args.size()!=2)) || !input.specialization.empty() ||
                std::any_of(input.args.begin(),input.args.end(),[](const auto& arg){return arg.argument_mode!=ParameterMode::Value;}))
                fail("E_ARGUMENT",name+" expects a Text path"+(write_file?", a value and optional sync_data: Bool":" and optional max_bytes: UInt[64]"),s);
            if ((!input.labels.empty() && !input.labels[0].empty() && input.labels[0]!="path") ||
                (input.labels.size()>1 && !input.labels[1].empty() && input.labels[1]!=(read_file?"max_bytes":"data")) ||
                (input.labels.size()>2 && !input.labels[2].empty() && input.labels[2]!="sync_data"))
                fail("E_ARGUMENT",read_file?"expected path and optional max_bytes":"expected path, then data and optional sync_data for writes",s);
            const auto text=Type::text();
            const bool text_file=name.ends_with("_text");
            auto payload=text_file?text:Type::bytes();
            std::vector<Expression> args;
            args.push_back(expr(input.args[0],nesting+1,&text));
            expect(args[0].type,text,args[0].span);
            if (read_file && input.args.size()==2) {
                const auto limit=Type::natural(64);
                args.push_back(expr(input.args[1],nesting+1,&limit));
                expect(args[1].type,limit,args[1].span);
            }
            if (write_file) {
                args.push_back(expr(input.args[1],nesting+1,&payload));
                expect(args[1].type,payload,args[1].span);
                if (input.args.size()==3) {
                    const auto boolean=Type::boolean();
                    args.push_back(expr(input.args[2],nesting+1,&boolean));
                    expect(args[2].type,boolean,args[2].span);
                }
            }
            auto kind=read_file?(text_file?ExprKind::FilesReadText:ExprKind::FilesReadBytes):
                (text_file?ExprKind::FilesWriteText:ExprKind::FilesWriteBytes);
            return {kind,Type::result(read_file?payload:Type::unit(),Type::file_error()),std::move(args),{},{},{},s};
        }
        if (name=="array.fill" && !receiver && !bare && !signatures_.contains(name)) {
            Signature missing; missing.missing=true; dependency(name,std::move(missing));
            if (input.args.size()!=2 || !input.specialization.empty() || !input.labels.empty())
                fail("E_ARGUMENT","array.fill takes a value and a positional compile-time length",s);
            auto value=expr(input.args[0],nesting+1,expected && expected->is_array()?&expected->elements[0]:nullptr);
            auto count=expr(input.args[1],nesting+1);
            auto extent=array_extent(count,"array.fill");
            if (!extent && value.type.contains_result())
                fail("E_MUST_USE","zero-length array.fill cannot discard a Result-bearing value",value.span);
            auto result=Type::array(value.type,extent);
            check_type(result,limits_,s);
            return {ExprKind::ArrayFill,std::move(result),{std::move(value)}, {},{}, {},s};
        }
        auto found=callable(name,expected,s);
        if (found==signatures_.end()) fail("E_NAME","unknown or ambiguous function/constructor '"+input.name+"'",s);
        auto sig=expand(found->second,s);
        if (sig.receiver!=receiver.has_value()) fail("E_ARGUMENT","receiver method requires a bound receiver",s);
        if (bare && (!sig.variant || !sig.parameters.empty())) fail("E_ARGUMENT","enum variant '"+input.name+"' requires a payload",s);
        if (!bare && sig.variant && sig.parameters.empty()) fail("E_ARGUMENT","nullary enum variant is written without parentheses",s);
        const bool omitted=input.args.size()<sig.parameters.size();
        const auto& constructed=sig.fallible_constructor?sig.result.type_arguments.at(0):sig.result;
        if (input.args.size()>sig.parameters.size() ||
            (omitted && sig.constructor && (sig.variant || constructed.kind!=TypeKind::Struct)))
            fail("E_ARGUMENT","wrong number of arguments for '"+input.name+"'",s);
        Expression out{ExprKind::Call,Type::unit(),{}, {},{}, {},s};
        auto positions=argument_positions(input,sig.names,sig.parameters.size(),out);
        if (sig.constructor && constructed.kind==TypeKind::Struct)
            for (std::size_t i=0;i<positions.size();++i)
                field_access(constructed,sig.names.at(positions[i]),input.args[i].span);
        if (omitted) {
            if (out.order.empty()) {
                out.order.resize(sig.parameters.size(),UINT32_MAX);
                std::iota(out.order.begin(),out.order.begin()+input.args.size(),0);
            }
            for (std::size_t i=0;i<out.order.size();++i) {
                if (out.order[i]!=UINT32_MAX) continue;
                if (sig.names.size()!=sig.parameters.size()) fail("E_ARGUMENT","wrong number of arguments for '"+input.name+"'",s);
                auto key=sig.constructor?initializer_key(constructed.nominal,sig.names[i]):parameter_key(found->first,i);
                if (observe_signature(key)==signatures_.end())
                    fail("E_ARGUMENT",std::string("missing required ")+(sig.constructor?"field":"parameter")+" '"+sig.names[i]+"' of '"+input.name+"'",s);
            }
        }
        for (std::size_t i=0;i<input.args.size();++i) {
            auto required=sig.mode(positions[i]);
            auto supplied=input.args[i].argument_mode;
            if (required==ParameterMode::Inout && supplied!=ParameterMode::Inout && !(i==0 && receiver))
                fail("E_ACCESS","mutating argument '"+sig.names.at(positions[i])+"' requires explicit inout",input.args[i].span);
            if (required==ParameterMode::Take && supplied!=ParameterMode::Take)
                fail("E_ACCESS",i==0 && receiver?
                    "consuming receiver requires an explicit qualified call Type.method(take object, ...)":
                    "consuming argument '"+sig.names.at(positions[i])+"' requires explicit take",input.args[i].span);
            if (required==ParameterMode::Share && supplied!=ParameterMode::Share)
                fail("E_ACCESS","shared argument requires explicit share",input.args[i].span);
            if (sig.constructor && supplied==ParameterMode::Take && required==ParameterMode::Value) {
                if (input.args[i].kind!=ExprKind::Name)
                    fail("E_MOVE","a constructor takes a whole binding",input.args[i].span);
                supplied=ParameterMode::Value; // mark the operand after inference
            }
            if (supplied!=ParameterMode::Value && supplied!=required)
                fail("E_ACCESS","explicit argument mode does not match parameter contract",input.args[i].span);
            out.argument_modes.push_back(required);
        }
        if (std::all_of(out.argument_modes.begin(),out.argument_modes.end(),[](auto m){return m==ParameterMode::Value;}))
            out.argument_modes.clear();
        std::vector<std::optional<Type>> inferred(sig.type_parameters.size());
        if (owner_arguments.size()!=sig.owner_parameters || owner_arguments.size()>inferred.size())
            fail("E_HIR","generic method owner argument mismatch",s);
        for (std::size_t i=0;i<owner_arguments.size();++i) inferred[i]=owner_arguments[i];
        if (bind_type_prefix(input,sig,inferred) && expected) {
            if (pending_result(*expected) || (pending_result(sig.result) && expected->is_result())) {
                // A missing error argument is not a type argument to pass
                // to arbitrary generic callees. Only Ok needs a temporary
                // payload-free result until the body has been checked.
                if (sig.result.is_result()) {
                    if (!infer_type(sig.result.type_arguments[0],expected->type_arguments[0],inferred))
                        fail("E_TYPE","incompatible success type for '"+input.name+"'",s);
                    if (sig.variant==0 && inferred.size()==2) inferred[1]=expected->type_arguments[1];
                }
            } else if (!infer_type(sig.result,*expected,inferred))
                fail("E_TYPE","result of '"+input.name+"' cannot have expected type "+expected->display(),s);
        }
        // Preserve known halves of a contextual Result even when the other
        // type argument still depends on the callback body.
        const bool callback_variant=callback_result_hint_ && nesting==1 && sig.variant &&
            sig.result.is_result() && inferred.size()==2;
        if (callback_variant)
            for (std::size_t i=0;i<2;++i) {
                const auto& hint=callback_result_hint_->type_arguments[i];
                if (!inferred[i] && !symbolic(hint)) inferred[i]=hint;
            }
        if (!inferred.empty()) infer_interface_arguments(sig,inferred,s);
        if (inferred.empty()) {
            // Ordinary calls do not need speculative argument inference.
            for (std::size_t i=0;i<input.args.size();++i) {
                const auto& parameter=sig.parameters[positions[i]];
                auto actual=i==0 && receiver?std::move(*receiver):call_argument(input.args[i],nesting+1,&parameter);
                contextual_distinct_literal(actual,parameter,sig);
                expect(actual.type,parameter,actual.span);
                out.args.push_back(std::move(actual));
            }
        } else {
            std::vector<std::optional<Expression>> typed(input.args.size());
            std::vector<std::size_t> pending(input.args.size());
            std::iota(pending.begin(),pending.end(),0);
            bool allow_literal_defaults=false;
            while (!pending.empty()) {
                auto known=std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();});
                std::vector<std::size_t> deferred;
                std::exception_ptr first_error;
                for (auto i:pending) {
                    const auto& parameter=sig.parameters[positions[i]];
                    Type hint=parameter;
                    {
                        if (++inference_work_>200000)
                            fail("E_LIMIT","generic type inference work exceeds implementation budget",s);
                        std::vector<Type> args;
                        for (unsigned j=0;j<inferred.size();++j) args.push_back(inferred[j].value_or(Type::generic_parameter(j)));
                        std::size_t nodes=0;
                        hint=substitute(parameter,args,1,nodes,input.args[i].span);
                    }
                    const bool input_loan=parameter.kind==TypeKind::GenericParam &&
                        parameter.bits<sig.constraints.size() && sig.mode(positions[i])==ParameterMode::Inout &&
                        std::any_of(sig.constraints[parameter.bits].begin(),sig.constraints[parameter.bits].end(),
                            [](const Type& ref){return ref.nominal=="Input";});
                    if (scoped_input(hint) && !parameter.is_reader() && !input_loan)
                        fail("E_ACCESS","a generic scoped input requires an inout parameter constrained by Input",input.args[i].span);
                    if (i==0 && receiver) typed[i]=std::move(*receiver);
                    else if (input_loan && input.args[i].kind==ExprKind::Name &&
                             bindings_.contains(input.args[i].name) &&
                             numbering_.contains(bindings_.at(input.args[i].name).back())) {
                        const auto& arg=input.args[i];
                        if (!arg.specialization.empty() || !arg.args.empty())
                            fail("E_ACCESS","expected the scoped enumeration name",arg.span);
                        const auto index=bindings_.at(arg.name).back();
                        typed[i]=local_value(index,arg.span);
                        typed[i]->type=numbering_.at(index).logical;
                    } else if (input_loan && input.args[i].kind==ExprKind::Name &&
                             bindings_.contains(input.args[i].name) &&
                             readers_.contains(bindings_.at(input.args[i].name).back())) {
                        // Only a direct, explicitly exclusive Input argument
                        // may reveal a scoped reader to generic inference.
                        auto arg=input.args[i];
                        arg.argument_mode=ParameterMode::Value;
                        typed[i]=local_value(*reader_id(arg),arg.span);
                    } else if (symbolic(hint)) {
                        // A typed argument can anchor a literal before its default applies.
                        if (!allow_literal_defaults && (integer_literal_shape(input.args[i]) || float_literal_shape(input.args[i]))) {
                            deferred.push_back(i);
                            continue;
                        }
                        Attempt attempt(*this);
                        try {
                            // A symbolic callable shape may already
                            // specify its effect bound. A concrete named
                            // function can infer the remaining types.
                            typed[i]=call_argument(input.args[i],nesting+1,
                                (hint.is_callable() || hint.is_reader())?&hint:nullptr);
                            attempt.commit();
                        } catch (const Diagnostic& d) {
                            // A nested constructor/call may require a context,
                            // including ambiguous short names of enum variants.
                            if (d.code!="E_INFER" && d.code!="E_NAME") throw;
                            typed[i].reset();
                            deferred.push_back(i);
                            if (!first_error) first_error=std::current_exception();
                            continue;
                        }
                    } else typed[i]=call_argument(input.args[i],nesting+1,&hint);
                    auto& actual=*typed[i];
                    contextual_distinct_literal(actual,hint,sig);
                    if (core_range && !actual.type.is_integer())
                        fail("E_TYPE","range "+sig.names.at(positions[i])+" must be an integer, found "+actual.type.display(),actual.span);
                    // Only the outer callable bound is covariant here;
                    // nominal/container arguments and nested signatures
                    // still require exact shape matching.
                    if (parameter.is_callable() && actual.type.is_callable() &&
                        actual.type.callable_effects!=parameter.callable_effects &&
                        !(actual.type.callable_effects&~parameter.callable_effects) &&
                        actual.type.callable_modes==parameter.callable_modes) {
                        auto mode=sig.mode(positions[i]);
                        if ((mode==ParameterMode::Inout || mode==ParameterMode::Take) && expression_place(actual))
                            fail("E_TYPE","take/inout of callable place requires exact effect bound",actual.span);
                        auto wider=actual.type;wider.callable_effects=parameter.callable_effects;
                        auto site=actual.span;
                        actual={ExprKind::FunctionWiden,std::move(wider),{std::move(actual)}, {},{}, {},std::move(site)};
                    }
                    if (!infer_type(parameter,actual.type,inferred))
                        fail("E_TYPE","argument type "+actual.type.display()+" conflicts with generic parameter type "+hint.display(),actual.span);
                    infer_interface_arguments(sig,inferred,s);
                }
                if (deferred.empty()) break;
                if (std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();})==known) {
                    if (!allow_literal_defaults && std::any_of(deferred.begin(),deferred.end(),
                            [&](auto i){return integer_literal_shape(input.args[i]) || float_literal_shape(input.args[i]);}))
                        allow_literal_defaults=true;
                    else if (first_error) std::rethrow_exception(first_error);
                    else fail("E_INFER","cannot infer generic arguments for "+input.name,s);
                } else allow_literal_defaults=false;
                pending=std::move(deferred);
            }
            // Inference order is not evaluation order. Explicit source argument
            // positions are restored unconditionally, including named arguments.
            for (auto& arg:typed) out.args.push_back(std::move(*arg));
        }
        if (callback_variant && !inferred[1]) {
            // Ok(payload) can infer E from a local '?' in the payload. Scan
            // only accepted expressions, excluding separately lifted lambdas.
            auto find_error=[&](auto&& self,const Expression& value)->void {
                if (inferred[1]) return;
                if (value.kind==ExprKind::Propagate) inferred[1]=value.args.at(0).type.type_arguments.at(1);
                for (const auto& child:value.args) self(self,child);
            };
            for (const auto& arg:out.args) find_error(find_error,arg);
        }
        std::vector<Type> default_types;
        if (!inferred.empty()) {
            std::vector<Type> arguments;
            for (std::size_t i=0;i<inferred.size();++i) {
                if (!inferred[i]) fail("E_INFER","cannot infer generic parameter '"+sig.type_parameters[i]+"' of "+input.name+"; provide an expected type or ::[...]",s);
                arguments.push_back(std::move(*inferred[i]));
            }
            for (std::size_t i=0;i<sig.constraints.size();++i) {
                if (i>=arguments.size()) fail("E_HIR","malformed generic constraint metadata",s);
                for (const auto& interface:sig.constraints[i])
                    require_conformance(signatures_,arguments[i],instantiate_interface(interface,arguments,limits_,s),limits_,s,conformance_work_,
                        [&](const std::string& key,const Signature& proof){consult(key,proof,true);});
            }
            out.type=concrete_type(sig.result,arguments,limits_,s);
            if (contains_input_loan(out.type) && !sig.result.returns_reader())
                fail("E_ACCESS","a function cannot return a scoped reader or enumeration, including inside another value",s);
            if (!sig.constructor) {
                if (omitted) default_types=arguments;
                out.callee=demand_specialization(found->first,std::move(arguments),s);
                if (pending_result(out.type)) out.type=instance_result(out.callee);
            }
        } else out.type=sig.result;
        if (sig.constructor) for (std::size_t i=0;i<input.args.size();++i)
            if (input.args[i].argument_mode==ParameterMode::Take) {
                if (out.args.at(i).kind!=ExprKind::Name || !out.args[i].local)
                    fail("E_MOVE","a constructor takes a whole binding",input.args[i].span);
                out.args[i]=transfer_value(std::move(out.args[i]));
            }
        if (out.type.returns_reader() && !acquire)
            fail("E_ACCESS","a returned reader needs an owning with val block or match arm",s);
        // Keep explicit expressions first, then evaluate only omitted defaults,
        // once each. Lowering permutes the resulting values after evaluation.
        if (omitted) {
            const auto& target=sig.fallible_constructor?out.type.type_arguments.at(0):out.type;
            for (std::size_t i=0;i<out.order.size();++i) {
                if (out.order[i]!=UINT32_MAX) continue;
                auto key=sig.constructor?initializer_key(target.nominal,target.fields.at(i)):parameter_key(found->first,i);
                const auto& init=signatures_.at(key);
                consult(key,init,true);
                const auto& types=sig.constructor?target.type_arguments:default_types;
                if (!types.empty()) key=demand_specialization(key,types,s);
                auto type=types.empty()?init.result:concrete_type(init.result,types,limits_,s);
                Expression value{ExprKind::Call,std::move(type),{},{},std::move(key),{},s};
                for (const auto& input_name:init.names) {
                    auto prior=std::find(sig.names.begin(),sig.names.begin()+i,input_name);
                    if (prior==sig.names.begin()+i) fail("E_HIR","invalid default dependency",s);
                    value.initializer_inputs.push_back(out.order.at(prior-sig.names.begin()));
                }
                if (!out.argument_modes.empty() || sig.mode(i)!=ParameterMode::Value) {
                    out.argument_modes.resize(out.args.size(),ParameterMode::Value);
                    out.argument_modes.push_back(sig.mode(i));
                }
                out.order[i]=static_cast<std::uint32_t>(out.args.size());
                out.args.push_back(std::move(value));
            }
        }
        if (sig.constructor && constructed.nominal=="Enumerated") {
            const auto& adapter=sig.fallible_constructor?out.type.type_arguments.at(0):out.type;
            check_adapter_source(adapter.elements.at(0),s);
        }
        if (sig.variant) { out.kind=ExprKind::VariantConstruct; out.index=sig.variant; }
        else if (sig.fallible_constructor) {
            check_type(out.type,limits_,s);
            const auto& target=out.type.type_arguments[0];
            if (target.range || !target.invariants.empty())
                for (const auto& arg:out.args) if (arg.type.contains_result())
                    fail("E_MUST_USE","potentially rejected construction would discard a result-bearing field; handle it before construction",arg.span);
            out.kind=ExprKind::TryConstruct;
        } else if (sig.constructor) out.kind=out.type.is_distinct()?ExprKind::WrapDistinct:ExprKind::Construct;
        else if (out.callee.empty()) out.callee=found->first;
        // A literal callback passed to run has no escaping function value.
        // Keep its actual effects on the direct edge while still checking the
        // declared callback bound, including when the caller is unreachable.
        if (sig.immediate_callback && input.args.front().kind==ExprKind::Lambda) {
            auto callback=std::move(out.args.front());
            auto& lifted=output_.nested.back();
            if (lifted.name!=callback.callee || lifted.capture_count!=callback.args.size())
                fail("E_HIR","invalid immediate callback",s);
            lifted.signature.effect_upper.reset();
            lifted.capture_count=0;
            output_.reference_effects.push_back({callback.callee,callback.type.callable_effects,callback.span});
            out.callee=std::move(callback.callee);
            out.args=std::move(callback.args);
            out.argument_modes.assign(out.args.size(),ParameterMode::Borrow);
            out.order.clear();
        }
        // Match the physical signature produced by InstanceExpansion. All
        // three places participate in ordinary access and write-back checks.
        const auto original=out.args.size();
        for (std::size_t pos=0;pos<original;++pos) {
            auto& arg=out.args.at(out.order.empty()?pos:out.order.at(pos));
            if (!numbered_input(arg.type)) continue;
            if (!arg.local || !numbering_.contains(*arg.local))
                fail("E_ACCESS","an enumeration loan requires a named scoped input",arg.span);
            const auto& loan=numbering_.at(*arg.local);
            arg.type=Type::natural(64);
            auto at=arg.span;
            for (auto id:{loan.source,loan.step}) {
                if (!out.order.empty()) out.order.push_back(out.args.size());
                out.args.push_back(local_value(id,at));
                out.argument_modes.push_back(ParameterMode::Inout);
            }
        }
        consult(found->first,found->second,omitted || !input.labels.empty());
        if (found->first!=name) {
            auto alias=signatures_.find(name);
            if (alias==signatures_.end()) {
                Signature missing;
                missing.missing=true;
                dependency(name,std::move(missing));
            } else consult(name,alias->second,false);
        }
        return out;
    }
    std::optional<Expression> nullary_variant(const std::string& name,const Span& span,const Type* expected,
                                              const std::vector<Type>& specialization,std::size_t nesting) {
        auto found=callable(visible_name(name,span),expected,span);
        if (found==signatures_.end() || !found->second.variant) return {};
        Expr input{ExprKind::Call,{},name,{},span};
        input.specialization=specialization;
        return resolve_call(input,nesting,expected,true);
    }
    void pop_scope() {
        for (auto id : scopes_.back()) {
            auto it = bindings_.find(output_.locals[id].name);
            it->second.pop_back();
            if (it->second.empty()) bindings_.erase(it);
        }
        scopes_.pop_back();
    }
    ResolvedPattern bind_pattern(const BindingPattern& pattern,const Type& type,bool mut,std::size_t nesting) {
        depth(nesting,pattern.span);
        ResolvedPattern out{type,{}, {},pattern.span};
        if (!pattern.name.empty()) {
            if (!pattern.elements.empty()) fail("E_HIR","binding leaf has children",pattern.span);
            if (pattern.name!="_") out.local=bind(pattern.name,type,mut,pattern.span);
            else if (type.contains_result()) fail("E_MUST_USE","discard binding cannot silently discard Result-bearing value; use explicit ignore",pattern.span);
        } else {
            if (pattern.elements.empty()) fail("E_HIR","empty tuple binding",pattern.span);
            if (!type.is_tuple() || type.elements.size()!=pattern.elements.size())
                fail("E_TYPE","tuple binding shape does not match "+type.display(),pattern.span);
            for (std::size_t i=0;i<pattern.elements.size();++i)
                out.elements.push_back(bind_pattern(pattern.elements[i],type.elements[i],mut,nesting+1));
        }
        return out;
    }
    static bool integer_literal_shape(const Expr& e) {
        if (e.kind==ExprKind::Literal) return e.literal && e.literal->type.is_big_integer();
        return (e.kind==ExprKind::Neg || e.kind==ExprKind::Pos) && e.args.size()==1 &&
            e.args[0].kind==ExprKind::Literal && e.args[0].literal && e.args[0].literal->type.is_big_integer();
    }
    static bool float_literal_shape(const Expr& e,bool arithmetic=true) {
        if (e.kind==ExprKind::FloatLiteral) return true;
        if ((e.kind==ExprKind::Neg || e.kind==ExprKind::Pos) && e.args.size()==1)
            return float_literal_shape(e.args[0],arithmetic);
        if (arithmetic && e.kind==ExprKind::Chain)
            return std::all_of(e.steps.begin(),e.steps.end(),[](const auto& step) {
                return step.kind==ExprKind::Add || step.kind==ExprKind::Sub ||
                       step.kind==ExprKind::Mul || step.kind==ExprKind::FloatDiv;
            }) && std::all_of(e.args.begin(),e.args.end(),[](const Expr& term){return float_literal_shape(term);});
        if (!arithmetic || e.args.size()!=2) return false;
        if (e.kind==ExprKind::Power)
            return float_literal_shape(e.args[0]) && (float_literal_shape(e.args[1]) || integer_literal_shape(e.args[1]));
        return (e.kind==ExprKind::Add || e.kind==ExprKind::Sub || e.kind==ExprKind::Mul || e.kind==ExprKind::FloatDiv) &&
            float_literal_shape(e.args[0]) && float_literal_shape(e.args[1]);
    }
    Expression contextual_integer(Expression value,const Type& target) {
        auto known=known_integer(value);
        if (!known || !known->type.is_big_integer() || !target.is_fixed_integer()) return value;
        if (!numeric::representable(*known,target))
            fail("E_LITERAL","integer literal is outside the representable range of "+target.display(),value.span);
        return {ExprKind::Literal,target,{}, {},{},numeric::convert_exact(*known,target,value.span),value.span};
    }
    static void check_exponent(const Type& base,const Type& exponent,const Span& at) {
        if (exponent.is_integer()) return;
        if (!exponent.is_float())
            fail("E_TYPE","** requires an integer or Float exponent",at);
        if (!base.is_float())
            fail("E_TYPE","a Float exponent requires a Float base; use e.g. 9.0 ** 0.5",at);
        expect(exponent,base,at);
    }
    static bool contextual_binary(ExprKind kind) {
        switch (kind) {
        case ExprKind::Add: case ExprKind::Sub: case ExprKind::Mul: case ExprKind::FloatDiv: case ExprKind::FloorDiv: case ExprKind::Mod:
        case ExprKind::BitAnd: case ExprKind::BitOr: case ExprKind::BitXor:
        case ExprKind::Equal: case ExprKind::NotEqual: case ExprKind::Less: case ExprKind::LessEqual:
        case ExprKind::Greater: case ExprKind::GreaterEqual:return true;
        default:return false;
        }
    }
    Expression expr(const Expr& input,std::size_t nesting,const Type* expected=nullptr,bool acquire=false) {
        auto value=expr_impl(input,nesting,expected,acquire);
        if (expected && value.type!=*expected && value.type.callable_widens_to(*expected))
            return {ExprKind::FunctionWiden,*expected,{std::move(value)}, {},{}, {},input.span};
        return value;
    }
    static Expression* pipe_invocation(Expression& invoked) {
        // Propagation and effect widening wrap the call without moving its arguments.
        auto* target=&invoked;
        while ((target->kind==ExprKind::Propagate || target->kind==ExprKind::FunctionWiden) &&
               target->args.size()==1) target=&target->args.front();
        return target;
    }
    static void check_binary(ExprKind kind,const Type& left,const Expression& right,const Span& s) {
        if (kind==ExprKind::And || kind==ExprKind::Or) {
            expect(left,Type::boolean(),s);
            expect(right.type,Type::boolean(),right.span);
            return;
        }
        if (kind==ExprKind::Shl || kind==ExprKind::Shr) {
            if (!left.is_integer() || !right.type.is_integer()) fail("E_TYPE","shift requires integer operands",s);
            return;
        }
        bool ordering=kind==ExprKind::Less || kind==ExprKind::LessEqual ||
            kind==ExprKind::Greater || kind==ExprKind::GreaterEqual;
        const bool accepts_float=ordering || kind==ExprKind::Add || kind==ExprKind::Sub ||
            kind==ExprKind::Mul || kind==ExprKind::FloatDiv;
        if (kind==ExprKind::FloatDiv && !left.is_float())
            fail("E_TYPE","division with / requires Float operands; use // for integer division",s);
        if (!left.is_integer() && !(accepts_float && left.is_float()) && !(left.is_blob() && (kind==ExprKind::Add || ordering)) &&
            !(left.is_char() && ordering) && !(left.is_list() && kind==ExprKind::Add))
            fail("E_TYPE","operation requires compatible operands",s);
        expect(right.type, left, right.span);
    }
    Expression chain(const Expr& input,std::size_t nesting,const Type* expected) {
        const auto family=chain_family(input.args.front().kind);
        if (family==ExprKind::Literal || input.args.front().args.size()!=2)
            fail("E_HIR","invalid first operation in chain",input.span);
        const bool contextual=contextual_binary(family);
        // Only floating context passes through a binary left operand.
        const Type* hint=contextual && expected && expected->is_float()?expected:nullptr;
        auto first=expr(input.args.front(),nesting+1,hint);
        Expression out{ExprKind::Chain,first.type,{}, {},{}, {},input.span};
        out.steps=input.steps;
        out.args.reserve(input.args.size());
        out.args.push_back(std::move(first));
        bool literals=float_literal_shape(input.args.front());
        for (std::size_t i=1;i<input.args.size();++i) {
            const auto& step=input.steps[i-1];
            if (chain_family(step.kind)!=family) fail("E_HIR","incompatible operation in chain",step.span);
            const auto& term=input.args[i];
            const bool floating=float_literal_shape(term);
            const Type* target=nullptr;
            if (contextual) {
                if ((out.type.is_fixed_integer() && integer_literal_shape(term)) ||
                    (out.type.is_float() && floating) ||
                    (out.type.is_list() && term.kind==ExprKind::List && step.kind==ExprKind::Add))
                    target=&out.type;
                else if (expected && expected->is_float()) target=expected;
                else if (expected && expected->is_fixed_integer() && integer_literal_shape(term)) target=expected;
            }
            auto right=expr(term,nesting+1,target);
            // A later typed Float may set the precision of the entire
            // literal prefix. Only pure literal expressions can be revisited.
            if (contextual && literals && right.type.is_float() && right.type!=out.type) {
                out.type=right.type;
                for (std::size_t j=0;j<i;++j)
                    out.args[j]=expr(input.args[j],nesting+1,&out.type);
            }
            check_binary(step.kind,out.type,right,step.span);
            out.args.push_back(std::move(right));
            literals=literals && floating;
        }
        return out;
    }
    Expression expr_impl(const Expr& input, std::size_t nesting,const Type* expected,bool acquire) {
        depth(nesting, input.span);
        const auto& s = input.span;
        if (defer_depth_ && input.kind==ExprKind::Propagate)
            fail("E_CONTROL","propagation '?' cannot leave a defer block; handle the Result inside it",s);
        if (input.argument_mode!=ParameterMode::Value) fail("E_ACCESS","ownership modifier is only valid for a matching function argument",s);
        Expression out{input.kind, Type::unit(), {}, {}, {}, {}, s};
        auto arity = [&](std::size_t count) {
            if (input.args.size() != count) fail("E_HIR", "wrong expression operand count", s);
        };
        if (input.kind!=ExprKind::TaskScope && input.joins.checked) fail("E_HIR","unexpected task joins",s);
        if (input.kind==ExprKind::Lambda) return resolve_lambda(input,nesting,expected);
        if (!input.lambda_parameters.empty() || !input.lambda_parameter_spans.empty())
            fail("E_HIR","lambda parameters attached to non-lambda expression",s);
        if (input.kind!=ExprKind::Slice && input.slice_mask)
            fail("E_HIR","unexpected slice mask",s);
        if (input.kind != ExprKind::Literal && input.literal)
            fail("E_HIR", "unexpected literal payload", s);
        if (input.kind != ExprKind::Cast && input.kind!=ExprKind::Array && input.kind!=ExprKind::List && input.kind!=ExprKind::ListToArray && input.target)
            fail("E_HIR", "unexpected conversion target",s);
        if (input.kind != ExprKind::FloatLiteral && input.kind != ExprKind::Name && input.kind != ExprKind::Call && input.kind!=ExprKind::Field && input.kind!=ExprKind::MemberCall && !input.name.empty())
            fail("E_HIR", "unexpected name payload", s);
        if ((!input.labels.empty() || !input.label_spans.empty()) && input.kind!=ExprKind::TaskScope && input.kind!=ExprKind::Call && input.kind!=ExprKind::Record && input.kind!=ExprKind::MemberCall && input.kind!=ExprKind::IndirectCall && input.kind!=ExprKind::Array && input.kind!=ExprKind::List)
            fail("E_HIR","unexpected argument labels",s);
        if ((!input.labels.empty() && input.labels.size()!=input.args.size()) ||
            (!input.label_spans.empty() && input.label_spans.size()!=input.labels.size()))
            fail("E_HIR","invalid argument label metadata",s);
        if (!input.owner_specialization.empty() && input.kind!=ExprKind::Call)
            fail("E_HIR","unexpected owner type specialization",s);
        if (input.kind==ExprKind::Chain) {
            if (input.steps.empty() || input.args.size()!=input.steps.size()+1)
                fail("E_HIR","wrong operator count in chain",s);
            return chain(input,nesting,expected);
        }
        if (!input.steps.empty()) fail("E_HIR","unexpected operator sequence",s);
        if (input.kind==ExprKind::JsonQuote || input.kind==ExprKind::JsonReadString) {
            const bool quote=input.kind==ExprKind::JsonQuote;
            arity(quote?1:2);
            const auto u64=Type::natural(64);
            for (std::size_t i=0;i<input.args.size();++i) {
                auto type=quote?Type::text():i==0?Type::bytes():u64;
                out.args.push_back(expr(input.args[i],nesting+1,&type));
                expect(out.args.back().type,type,out.args.back().span);
            }
            out.type=quote?Type::text():Type::option(Type::tuple({Type::text(),u64}));
            return out;
        }
        if (input.kind==ExprKind::CheckedEntry) {
            arity(1);
            auto checked=expr(input.args.front(),nesting+1,nullptr);
            if (!checked.type.is_tuple() || checked.type.elements.size()!=2 || checked.type.elements[0]!=Type::boolean())
                fail("E_HIR","invalid Map key check",s);
            auto payload=checked.type.elements[1];
            return {ExprKind::CheckedEntry,std::move(payload),{std::move(checked)},{},{},{},s};
        }
        if (input.kind==ExprKind::MapLiteral) {
            if (input.args.size()%2 || !input.specialization.empty()) fail("E_HIR","malformed Map literal",s);
            if (input.args.size()/2>limits_.mir.list_elements) fail("E_LIMIT","Map literal exceeds element budget",s);
            const auto map=module_identity("std.collections","Map");
            if (!signatures_.contains(map)) fail("E_IMPORT","Map literals require std.collections in the source project",s);
            if (expected && expected->nominal!=map) fail("E_TYPE","expected "+expected->display()+", found a Map literal",s);
            if (input.args.empty()) {
                if (!expected) fail("E_INFER","empty Map literal needs a Map[K, V] context",s);
                return expr(Expr{ExprKind::Call,{},map,{},s},nesting+1,expected);
            }
            Expr first{ExprKind::Call,{input.args[0],input.args[1]},module_identity("std.collections","literal_start"),{},s};
            auto initial=expr(first,nesting+1,expected);
            if (input.args.size()==2) return initial;
            // Evaluate only typed, effect-free integer keys. Overflow and
            // other failed folds retain their normal runtime evaluation order.
            std::map<std::string,Span> integers;
            auto remember=[&](const Expression& key) {
                if (!key.type.is_integer()) return;
                std::optional<Value> value;
                try { value=constant_index(key,limits_.mir.bigint_bits); }
                catch (const Diagnostic&) { return; }
                if (!value) return;
                auto [it,unique]=integers.emplace(value->str(),key.span);
                if (!unique) throw Diagnostic("E_DUPLICATE_KEY","duplicate key in Map literal",key.span,
                                             {{"first occurrence",it->second}});
            };
            remember(initial.args.at(0)); // literal_start(key, value)
            // Keep a flat sequence. Neither the type checker nor lowering
            // should recurse once per pair in a large, shallow literal.
            scopes_.emplace_back();
            const auto name="<map-literal>";
            auto local=bind(name,initial.type,false,s);
            output_.locals[local].temporary=true;
            Expression out{ExprKind::MapLiteral,initial.type,{},local,{},{},s};
            out.args.push_back(std::move(initial));
            try {
                for (std::size_t i=2;i<input.args.size();i+=2) {
                    const auto& key=input.args[i];
                    Expr prior{ExprKind::Name,{},name,{},key.span};
                    Expr check{ExprKind::Call,{std::move(prior),key},module_identity("std.collections","literal_check"),{},key.span};
                    Expr pending{ExprKind::CheckedEntry,{std::move(check)},{},{},key.span};
                    Expr put{ExprKind::Call,{std::move(pending),input.args[i+1]},module_identity("std.collections","literal_put"),{},key.span};
                    auto insertion=expr(put,nesting+1,&out.type);
                    const auto& checked_pair=insertion.args.at(0).args.at(0);
                    remember(checked_pair.args.at(1)); // literal_check(prior, key)
                    out.args.push_back(std::move(insertion));
                }
            } catch (...) {pop_scope();throw;}
            pop_scope();
            return out;
        }
        if (input.kind==ExprKind::Pipe) {
            arity(2);
            if (!input.specialization.empty()) fail("E_HIR","unexpected pipeline specialization",s);
            auto stage=input.args[1];
            auto* call=&stage;
            if (stage.kind==ExprKind::Propagate && stage.args.size()==1) call=&stage.args[0];
            if (call->kind==ExprKind::Lambda) {
                auto source=expr(input.args[0],nesting+1);
                bool propagate=stage.kind==ExprKind::Propagate;
                std::optional<Type> result_hint;
                if (propagate) {
                    if (defer_depth_) fail("E_CONTROL","propagation '?' cannot leave a defer block",stage.span);
                    check_propagation_target(stage.span);
                    if (!inferred_boundary() && expected && !symbolic(*expected))
                        result_hint=Type::result(*expected,return_type().type_arguments[1]);
                } else if (expected && !symbolic(*expected)) result_hint=*expected;
                auto use=propagate && result_hint && (result_hint->type_arguments[1].is_list() || result_hint->type_arguments[1].is_sum())
                    ?LambdaUse::CollectErrors:LambdaUse::Ordinary;
                auto invoked=resolve_lambda(*call,nesting+1,result_hint?&*result_hint:nullptr,std::move(source),use);
                if (!propagate) return invoked;
                check_propagation_operand(invoked.type,stage.span);
                auto tag=propagated_error(invoked.type.type_arguments[1],stage.span);
                auto success=invoked.type.type_arguments[0];
                return {ExprKind::Propagate,std::move(success),{std::move(invoked)}, {},{}, {},stage.span,tag};
            }
            if (call->kind!=ExprKind::Call) fail("E_HIR","pipeline stage must be a call",s);
            const auto& source=input.args[0];
            auto marker=std::find_if(call->args.begin(),call->args.end(),[](const auto& arg){return arg.kind==ExprKind::PipeInput;});
            if (marker==call->args.end() || std::any_of(marker+1,call->args.end(),[](const auto& arg){return arg.kind==ExprKind::PipeInput;}))
                fail("E_HIR","pipeline stage requires exactly one input marker",s);
            if (!marker->args.empty() || marker->literal || !marker->name.empty() || marker->target || !marker->specialization.empty())
                fail("E_HIR","malformed pipeline input marker",marker->span);
            // Give contextual expressions the ordinary call's inference, including
            // named positions, generic constraints, omitted defaults and result hints.
            // Pull the typed input out again so it still runs before all other args.
            if ((marker->argument_mode==ParameterMode::Value || marker->argument_mode==ParameterMode::Borrow) &&
                source.argument_mode==ParameterMode::Value &&
                (integer_literal_shape(source) || float_literal_shape(source) || source.kind==ExprKind::Lambda ||
                 source.kind==ExprKind::List || source.kind==ExprKind::Array || source.kind==ExprKind::MapLiteral ||
                 source.kind==ExprKind::Tuple ||
                 (source.kind==ExprKind::Name && source.name=="None" && !bindings_.contains(source.name)))) {
                const bool indirect=bindings_.contains(call->name);
                bool direct=false;
                auto index=static_cast<std::size_t>(marker-call->args.begin());
                if (indirect) ++index; // callable value is the first operand
                if (!bindings_.contains(call->name.substr(0,call->name.find('.')))) {
                    auto known=callable(visible_name(call->name,call->span),nullptr,call->span);
                    direct=known!=signatures_.end() && !known->second.receiver && !known->second.immediate_callback;
                    if (direct && known->first=="range" && known->second.type_parameters.size()==2 &&
                        known->second.result.nominal=="Range" && implicit_range_start(*call)) ++index;
                }
                if (direct || indirect) {
                    auto mode=marker->argument_mode;
                    *marker=source;
                    marker->argument_mode=mode;
                    auto invoked=expr(stage,nesting+1,expected);
                    auto* target=pipe_invocation(invoked);
                    if (index>=target->args.size()) fail("E_HIR","missing typed pipeline argument",s);
                    auto value=std::move(target->args[index]);
                    auto local=hidden_local(value.type,source.span,"<pipe input>");
                    target->args[index]=local_value(local,source.span);
                    auto result=invoked.type;
                    return {ExprKind::Pipe,std::move(result),{std::move(value),std::move(invoked)},local,{}, {},s};
                }
            }
            auto value=expr(source,nesting+1);
            auto name="<pipe:"+std::to_string(output_.locals.size())+">"; // impossible source name
            bool writable=marker->argument_mode==ParameterMode::Inout;
            marker->kind=ExprKind::Name;
            marker->name=name;
            scopes_.emplace_back();
            auto local=bind(name,value.type,writable,s);
            output_.locals[local].temporary=true;
            auto invoked=[&] {
                try { return expr(stage,nesting+1,expected); }
                catch (...) {pop_scope();throw;}
            }();
            pop_scope();
            auto* typed_call=pipe_invocation(invoked);
            if (typed_call->kind==ExprKind::Call || typed_call->kind==ExprKind::IndirectCall) {
                for (std::size_t i=0;i<typed_call->args.size();++i) {
                    const auto& arg=typed_call->args[i];
                    if (arg.kind!=ExprKind::Name || arg.local!=local || typed_call->mode(i)==ParameterMode::Value) continue;
                    // Place-carrying pipe: evaluate input before receiver and
                    // other args, but pass it at its original parameter position.
                    auto& args=typed_call->args;auto& order=typed_call->order;
                    if (order.empty()) {order.resize(args.size());std::iota(order.begin(),order.end(),0);}
                    auto remap=[i](auto& position) {
                        if (position==i) position=0;
                        else if (position<i) ++position;
                    };
                    for (auto& position:order) remap(position);
                    // Defaults borrow source slots, so their references must
                    // follow the same permutation as the formal parameters.
                    for (auto& argument:args)
                        for (auto& position:argument.initializer_inputs) remap(position);
                    args[i]=std::move(value);
                    std::rotate(args.begin(),args.begin()+i,args.begin()+i+1);
                    auto& modes=typed_call->argument_modes;
                    std::rotate(modes.begin(),modes.begin()+i,modes.begin()+i+1);
                    return invoked;
                }
            }
            auto result=invoked.type;
            return {ExprKind::Pipe,std::move(result),{std::move(value),std::move(invoked)},local,{}, {},s};
        }
        if (input.kind==ExprKind::ListToArray) {
            arity(1);
            if (!input.target || !input.target->is_array() || !input.specialization.empty())
                fail("E_HIR","list conversion requires a fixed Array target",s);
            check_type(*input.target,limits_,s);
            auto items=expr(input.args.front(),nesting+1);
            expect(items.type,Type::list(input.target->elements.front()),s);
            out.type=*input.target;
            out.args.push_back(std::move(items));
            return out;
        }
        if (input.kind==ExprKind::List || input.kind==ExprKind::ListAppend) {
            if (!input.specialization.empty() || !input.labels.empty())
                fail("E_ARGUMENT","List operation takes positional elements",s);
            if (input.kind==ExprKind::ListAppend) {
                arity(2);
                auto list=expr(input.args[0],nesting+1);
                if (!list.type.is_list()) fail("E_TYPE","append requires List",s);
                auto value=expr(input.args[1],nesting+1,&list.type.elements[0]);
                expect(value.type,list.type.elements[0],value.span);
                out.type=list.type;out.args={std::move(list),std::move(value)};return out;
            }
            if (input.target && bindings_.contains("List")) fail("E_TYPE","local binding 'List' is not callable",s);
            const Type* target=input.target?&*input.target:(expected && expected->is_list()?expected:nullptr);
            if (target) {check_type(*target,limits_,s);if (!target->is_list()) fail("E_HIR","invalid List target",s);}
            if (!target && input.args.empty()) fail("E_INFER","empty List requires an explicit or contextual type",s);
            if (input.args.size()>limits_.mir.list_elements) fail("E_LIMIT","List constructor exceeds element budget",s);
            std::optional<Expression> anchor;
            std::size_t anchor_index=0;
            if (!target) {
                while (anchor_index<input.args.size() && (integer_literal_shape(input.args[anchor_index]) || float_literal_shape(input.args[anchor_index]))) ++anchor_index;
                if (anchor_index<input.args.size()) anchor=expr(input.args[anchor_index],nesting+1);
            }
            for (std::size_t i=0;i<input.args.size();++i) {
                const Type* hint=target?&target->elements[0]:anchor?&anchor->type:out.args.empty()?nullptr:&out.args[0].type;
                auto value=anchor && i==anchor_index?*anchor:expr(input.args[i],nesting+1,hint);
                if (hint) expect(value.type,*hint,value.span);
                out.args.push_back(std::move(value));
            }
            out.type=target?*target:Type::list(out.args[0].type);
            check_type(out.type,limits_,s);return out;
        }
        if (input.kind==ExprKind::Array) {
            if (bindings_.contains("Array")) fail("E_TYPE","local binding 'Array' is not callable",s);
            if (!input.specialization.empty() || !input.labels.empty())
                fail("E_ARGUMENT","Array constructor takes only positional elements",s);
            const Type* target=input.target?&*input.target:(expected && expected->is_array()?expected:nullptr);
            if (target) {
                check_type(*target,limits_,s);
                if (!target->is_array()) fail("E_HIR","invalid Array constructor target",s);
                if (input.args.size()!=target->extent) fail("E_ARGUMENT","Array constructor element count differs from "+target->display(),s);
                out.type=*target;
            } else if (input.args.empty()) fail("E_INFER","empty Array requires an explicit or contextual type",s);
            if (input.args.size()>UINT32_MAX) fail("E_LIMIT","Array length exceeds UInt32 representation",s);
            for (const auto& arg:input.args) {
                const Type* hint=target?&target->elements[0]:out.args.empty()?nullptr:&out.args[0].type;
                auto value=expr(arg,nesting+1,hint);
                if (hint) expect(value.type,*hint,value.span);
                out.args.push_back(std::move(value));
            }
            if (!target) out.type=Type::array(out.args[0].type,static_cast<std::uint32_t>(out.args.size()));
            check_type(out.type,limits_,s);
            return out;
        }
        if (input.kind==ExprKind::Call) return resolve_call(input,nesting,expected,false,{},{},acquire);
        if (input.kind==ExprKind::IndirectCall) return resolve_indirect(input,nesting);
        if (input.kind==ExprKind::MemberCall) return resolve_member(input,nesting,expected,acquire);
        if (input.kind==ExprKind::Name && input.args.empty() && !bindings_.contains(input.name)) {
            auto name=visible_name(input.name,s);
            if (auto found=observe_signature(name);found!=signatures_.end() && !found->second.constructor && !found->second.missing)
                return function_reference(input,expected,found->second,found->first);
            if (auto variant=nullary_variant(input.name,s,expected,input.specialization,nesting)) return std::move(*variant);
        }
        if (input.kind==ExprKind::Field) if (auto path=namespace_path(input,true)) {
            auto name=visible_name(*path,s);
            if (name!=*path) {
                if (auto found=observe_signature(name);found!=signatures_.end() && !found->second.constructor && !found->second.missing)
                    return function_reference(input,expected,found->second,found->first);
                const auto& specialization=input.specialization.empty()?input.args[0].specialization:input.specialization;
                if (auto variant=nullary_variant(name,s,expected,specialization,nesting)) return std::move(*variant);
            }
        }
        if (input.kind==ExprKind::Field && input.args.size()==1 && input.args[0].kind==ExprKind::Name
            && !bindings_.contains(input.args[0].name)) {
            const auto& specialization=input.specialization.empty()?input.args[0].specialization:input.specialization;
            if (auto variant=nullary_variant(input.args[0].name+"."+input.name,s,expected,specialization,nesting)) return std::move(*variant);
        }
        if (!input.specialization.empty()) fail("E_INFER","explicit specialization requires a generic call or constructor",s);
        if (input.kind==ExprKind::TextJoin) {
            if (input.args.empty()) fail("E_HIR","formatted Text requires a segment",s);
            auto text=Type::text();
            for (const auto& arg:input.args) {
                auto value=expr(arg,nesting+1);
                auto field=value.span;
                if (value.type.is_char())
                    value={ExprKind::CharText,text,{std::move(value)},{},{},{},field};
                else if (value.type.is_integer())
                    value={ExprKind::IntegerText,text,{std::move(value)},{},{},{},field};
                else if (value.type.is_float())
                    value={ExprKind::FloatText,text,{std::move(value)},{},{},{},field};
                else if (value.type==Type::boolean()) {
                    auto literal=[&](std::string word)->Expression {
                        return {ExprKind::Literal,text,{},{},{},Value::blob(text,std::move(word)),field};
                    };
                    value={ExprKind::If,text,{std::move(value),literal("true"),literal("false")},{},{},{},field};
                } else if (value.type!=text)
                    fail("E_TYPE","cannot interpolate "+value.type.display()+"; supply a Text expression",field);
                out.args.push_back(std::move(value));
            }
            // Bound native join scratch space without limiting the literal.
            // Each subtree covers a contiguous range in source order.
            // A propagating field must release all prior live temporaries
            // on its error edge. Keep the tree narrow for long literals.
            constexpr std::size_t fanout=16;
            static_assert(fanout<=maximum_text_join_parts);
            const auto group_size=out.args.size()>maximum_text_join_parts?fanout:maximum_text_join_parts;
            while (out.args.size()>group_size) {
                std::vector<Expression> groups;
                for (std::size_t first=0;first<out.args.size();) {
                    auto n=std::min(group_size,out.args.size()-first);
                    if (n==1) groups.push_back(std::move(out.args[first]));
                    else {
                        Expression part{ExprKind::TextJoin,text,{},{},{},{},s};
                        part.args.reserve(n);
                        for (std::size_t j=0;j<n;++j) part.args.push_back(std::move(out.args[first+j]));
                        groups.push_back(std::move(part));
                    }
                    first+=n;
                }
                out.args=std::move(groups);
            }
            if (out.args.size()==1) return std::move(out.args.front());
            out.type=text;
            return out;
        }
        if (input.kind==ExprKind::TaskScope) {
            if (!input.joins.valid(input.args.size())) fail("E_TASK","invalid scoped joins",s);
            out.joins=input.joins;
            std::vector<Type> fields;
            bool reads=false,computes=false,pending=false;
            for (std::size_t i=0;i<input.args.size();++i) {
                const auto& job=input.args[i];
                if (job.kind!=ExprKind::Lambda || !job.lambda_parameters.empty() || job.args.size()!=1)
                    fail("E_TASK","spawn expects a zero-argument lambda",job.span);
                auto call=task_call(job,nesting+1);
                if (call.kind==ExprKind::Call) computes=true;
                else reads=true;
                for (std::size_t j=0;j<call.args.size();++j)
                    if (call.mode(j)!=ParameterMode::Value && call.mode(j)!=ParameterMode::Borrow)
                        fail("E_TASK","task arguments must be values or read-only borrows",call.span);
                if (input.joins.propagates(i)) {
                    const auto& join=input.label_spans.empty()?call.span:input.label_spans[i];
                    if (!call.type.is_result()) fail("E_TASK","a join with ? requires a Result",join);
                    if (pending) fail("E_MUST_USE","a later join with ? could discard an earlier Result; handle errors explicitly",join);
                    fields.push_back(call.type.type_arguments[0]);
                } else fields.push_back(call.type);
                pending|=fields.back().contains_result();
                out.args.push_back(std::move(call));
            }
            // Keep the batched reader for pure file groups. In a mixed
            // scope a read is a normal worker with immutable path captures.
            if (reads && computes) for (std::size_t i=0;i<out.args.size();++i) {
                auto& read=out.args[i];
                if (read.kind==ExprKind::Call) continue;
                read=resolve_lambda(input.args[i],nesting+1,nullptr,{},LambdaUse::Task);
            }
            out.type=Type::tuple(std::move(fields));
            if (out.joins.checked) {
                ErrorSet errors;
                for (std::size_t i=0;i<out.args.size();++i) if (out.joins.propagates(i))
                    errors.add(out.args[i].type.type_arguments[1],out.args[i].span);
                out.type=Type::result(std::move(out.type),errors.finish());
            }
            check_type(out.type,limits_,s);
            return out;
        }
        if (input.kind==ExprKind::Project && input.args.size()==2)
            if (auto id=view_id(input.args.front())) return view_index(*id,input.args[1],nesting,s,false);
        std::optional<Expression> list_anchor;
        bool list_context_binary=input.kind==ExprKind::Add || input.kind==ExprKind::Equal || input.kind==ExprKind::NotEqual;
        if (list_context_binary && input.args.size()==2 && input.args[0].kind==ExprKind::List && !input.args[0].target &&
            (input.args[1].kind!=ExprKind::List || input.args[1].target) && !(input.kind==ExprKind::Add && expected && expected->is_list()))
            list_anchor=expr(input.args[1],nesting+1);
        for (std::size_t i=0;i<input.args.size();++i) {
            const Type* hint=nullptr;
            if (input.kind==ExprKind::Power && i==0 && expected && (expected->is_fixed_integer() || expected->is_float()))
                hint=expected;
            if (input.kind==ExprKind::Power && i==1 && out.args[0].type.is_float() && float_literal_shape(input.args[i]))
                hint=&out.args[0].type;
            if (contextual_binary(input.kind) && integer_literal_shape(input.args[i])) {
                if (i==1 && out.args[0].type.is_fixed_integer()) hint=&out.args[0].type;
                else if (expected && expected->is_fixed_integer()) hint=expected;
            }
            if (contextual_binary(input.kind)) {
                if (i==1 && out.args[0].type.is_float() && float_literal_shape(input.args[i])) hint=&out.args[0].type;
                else if (expected && expected->is_float()) hint=expected;
            }
            if ((input.kind==ExprKind::Neg || input.kind==ExprKind::Pos) && expected &&
                (expected->is_float() || (expected->is_fixed_integer() && input.args[i].kind==ExprKind::Power))) hint=expected;
            if (input.kind==ExprKind::Cast && input.target && input.target->is_float() && float_literal_shape(input.args[i],false))
                hint=&*input.target;
            if (list_context_binary && input.args[i].kind==ExprKind::List) {
                if (input.kind==ExprKind::Add && expected && expected->is_list()) hint=expected;
                else if (i==1 && out.args[0].type.is_list()) hint=&out.args[0].type;
                else if (i==0 && list_anchor && list_anchor->type.is_list()) hint=&list_anchor->type;
            }
            if (expected && input.kind==ExprKind::Tuple && expected->is_tuple() && expected->elements.size()==input.args.size())
                hint=&expected->elements[i];
            else if (expected && input.kind==ExprKind::Record && expected->kind==TypeKind::Record && !input.labels.empty()) {
                auto found=std::find(expected->fields.begin(),expected->fields.end(),input.labels[i]);
                if (found!=expected->fields.end()) hint=&expected->elements[found-expected->fields.begin()];
            } else if (input.kind==ExprKind::If && i>0) hint=expected?expected:(i==2?&out.args[1].type:nullptr);
            else if (!hint && (input.kind==ExprKind::Equal || input.kind==ExprKind::NotEqual) && i==1) hint=&out.args[0].type;
            std::optional<Type> propagation_type;
            if (input.kind==ExprKind::Propagate && expected && return_type().is_result() && !pending_result(return_type())) {
                auto owner=signatures_.find("<enum:Result>");
                if (owner!=signatures_.end()) {
                    propagation_type=instantiate(owner->second.result,{*expected,return_type().type_arguments[1]},limits_,s);
                    hint=&*propagation_type;
                }
            }
            out.args.push_back(i==1 && list_anchor?std::move(*list_anchor):expr(input.args[i],nesting+1,hint,acquire && input.kind==ExprKind::Propagate));
        }
        // Infer a literal from the other operand in both directions, without
        // changing source evaluation order or converting existing variables.
        if (contextual_binary(input.kind) && out.args.size()==2) {
            for (unsigned i=0;i<2;++i)
                if (integer_literal_shape(input.args[i]) && out.args[i].type.is_big_integer() &&
                    out.args[1-i].type.is_fixed_integer())
                    out.args[i]=contextual_integer(std::move(out.args[i]),out.args[1-i].type);
        }
        if ((contextual_binary(input.kind) || input.kind==ExprKind::Power) && out.args.size()==2) {
            for (unsigned i=0;i<2;++i)
                if (float_literal_shape(input.args[i]) && out.args[1-i].type.is_float() &&
                    out.args[i].type!=out.args[1-i].type)
                    out.args[i]=expr(input.args[i],nesting+1,&out.args[1-i].type);
        }
        switch (input.kind) {
        case ExprKind::Tuple: {
            std::vector<Type> types;
            for (const auto& arg:out.args) types.push_back(arg.type);
            out.type=Type::tuple(std::move(types));
            check_type(out.type,limits_,s);
            break;
        }
        case ExprKind::Record: {
            if (input.labels.empty()) fail("E_TYPE","record requires named fields",s);
            std::map<std::string,std::size_t> fields;
            std::vector<Type> types;
            for (std::size_t i=0;i<input.labels.size();++i) {
                const auto& name=input.labels[i];
                const auto& site=input.label_spans.empty()?out.args[i].span:input.label_spans[i];
                if (name.empty() || name=="_") fail("E_NAME","record field requires a name",site);
                auto [prev,added]=fields.emplace(name,i);
                if (!added) fail("E_NAME","duplicate record field '"+name+"'",site,
                    {{"previous field",input.label_spans.empty()?out.args[prev->second].span:input.label_spans[prev->second]}});
                types.push_back(out.args[i].type);
            }
            out.type=Type::record(input.labels,std::move(types));
            check_type(out.type,limits_,s);
            for (const auto& [name,index]:fields) { (void)name; out.order.push_back(static_cast<std::uint32_t>(index)); }
            out.kind=ExprKind::Construct;
            break;
        }
        case ExprKind::Field: {
            arity(1);
            const auto& type=out.args[0].type;
            if (!type.is_named_product()) fail("E_TYPE","named field access requires a structure or record",s);
            auto field=std::find(type.fields.begin(),type.fields.end(),input.name);
            if (field==type.fields.end()) fail("E_FIELD","type "+type.display()+" has no field '"+input.name+"'",s);
            field_access(type,input.name,s);
            out.index=static_cast<std::uint32_t>(field-type.fields.begin());
            out.type=type.elements[*out.index];
            out.kind=ExprKind::Project;
            break;
        }
        case ExprKind::Project: {
            arity(2);
            if (out.args[0].type.is_blob() || out.args[0].type.is_collection()) {
                if (!out.args[1].type.is_integer()) fail("E_TYPE","sequence index must be integer",out.args[1].span);
                out.type=out.args[0].type.sequence_element();
                out.kind=ExprKind::Index;
                break;
            }
            if (!out.args[0].type.is_tuple()) fail("E_TYPE","indexing requires a tuple, Array, List, Text or Bytes",s);
            auto index=constant_index(out.args[1],limits_.mir.bigint_bits);
            if (!index || !index->type.is_integer()) fail("E_INDEX","tuple index must be a known compile-time integer",out.args[1].span);
            auto count=out.args[0].type.elements.size();
            if ((index->type.is_signed() && index->bits.isNegative()) || index->bits.getLimitedValue(count)>=count)
                fail("E_INDEX","tuple index is outside its valid range",out.args[1].span);
            out.index=static_cast<std::uint32_t>(index->bits.getLimitedValue());
            out.type=out.args[0].type.elements[*out.index];
            out.args.pop_back(); // compile-time-only index, no runtime evaluation
            break;
        }
        case ExprKind::Slice:
            if (input.slice_mask>7) fail("E_HIR","invalid slice mask",s);
            arity(1+std::popcount(input.slice_mask));
            if (!out.args[0].type.is_blob() && !out.args[0].type.is_collection()) fail("E_TYPE","slice requires Text, Bytes, Array or List",s);
            for (std::size_t i=1;i<out.args.size();++i)
                if (!out.args[i].type.is_integer()) fail("E_TYPE","slice bound must be integer",out.args[i].span);
            out.type=out.args[0].type.slice_type();
            check_type(out.type,limits_,s);
            out.index=input.slice_mask;
            break;
        case ExprKind::FloatLiteral:
            arity(0);
            out.type=expected && expected->is_float()?*expected:Type::floating(64);
            out.literal=numeric::parse_float(input.name,out.type,s);
            out.kind=ExprKind::Literal;
            break;
        case ExprKind::Literal:
            arity(0);
            if (!input.literal) fail("E_HIR", "missing literal payload", s);
            check_literal(*input.literal, limits_, s);
            out.type = input.literal->type;
            out.literal = input.literal;
            break;
        case ExprKind::Name:
            arity(0);
            out.local = lookup(input.name, s);
            out.type = output_.locals[*out.local].type;
            break;
        case ExprKind::Add: case ExprKind::Sub: case ExprKind::Mul: case ExprKind::FloatDiv:
        case ExprKind::FloorDiv: case ExprKind::Mod: case ExprKind::BitAnd: case ExprKind::BitOr: case ExprKind::BitXor:
        case ExprKind::Less: case ExprKind::LessEqual: case ExprKind::Greater: case ExprKind::GreaterEqual: {
            arity(2);
            check_binary(input.kind,out.args[0].type,out.args[1],s);
            out.type = input.kind==ExprKind::Less || input.kind==ExprKind::LessEqual
                || input.kind==ExprKind::Greater || input.kind==ExprKind::GreaterEqual ? Type::boolean() : out.args[0].type;
            break;
        }
        case ExprKind::Power:
            arity(2);
            if (!out.args[0].type.is_integer() && !out.args[0].type.is_float())
                fail("E_TYPE","** requires a numeric base",s);
            check_exponent(out.args[0].type,out.args[1].type,out.args[1].span);
            out.type=out.args[0].type;
            break;
        case ExprKind::Shl: case ExprKind::Shr:
            arity(2);
            if (!out.args[0].type.is_integer() || !out.args[1].type.is_integer())
                fail("E_TYPE","shift requires integer operands",s);
            out.type=out.args[0].type;
            break;
        case ExprKind::Neg: case ExprKind::BitNot: case ExprKind::Pos:
            arity(1);
            if (!out.args[0].type.is_integer() && !(input.kind!=ExprKind::BitNot && out.args[0].type.is_float()))
                fail("E_TYPE","operation requires a numeric operand of the appropriate kind",s);
            out.type=out.args[0].type;
            break;
        case ExprKind::Equal: case ExprKind::NotEqual:
            arity(2);
            if (!out.args[0].type.equality_defined()) fail("E_TYPE","function values (including stored function fields) do not define equality",s);
            expect(out.args[1].type, out.args[0].type, out.args[1].span);
            out.type = Type::boolean();
            break;
        case ExprKind::Cast:
            arity(1);
            if (!input.target) fail("E_HIR","missing conversion target",s);
            check_type(*input.target,limits_,s);
            out.type=*input.target;
            if (out.args[0].type.callable_widens_to(out.type)) {out.kind=ExprKind::FunctionWiden;break;}
            if (out.args[0].type.is_distinct() && out.type==out.args[0].type.elements[0]) {
                out.kind=ExprKind::UnwrapDistinct;
                break;
            }
            if (out.type.is_distinct()) {
                auto& source=out.args[0];
                if (source.type==out.type) {out.kind=ExprKind::IdentityValue;break;}
                const auto& base=out.type.elements[0];
                if (source.type==base) {
                    bool full=!out.type.range;
                    if (out.type.range && base.is_fixed_integer()) {
                        auto low=base.is_signed()?llvm::APInt::getSignedMinValue(base.bits):llvm::APInt(base.bits,0);
                        auto high=base.is_signed()?llvm::APInt::getSignedMaxValue(base.bits):llvm::APInt::getAllOnes(base.bits);
                        full=out.type.range->low==low && out.type.range->high==high;
                    }
                    if (full || (source.kind==ExprKind::Literal && out.type.accepts_range(source.literal->bits))) {
                        out.kind=ExprKind::WrapDistinct;break;
                    }
                }
                if (auto known=known_integer(source);known && base.is_integer() && numeric::representable(*known,base)) {
                    auto converted=numeric::convert_exact(*known,base,s);
                    if (out.type.accepts_range(converted.bits)) {
                        out.literal=Value::distinct(out.type,std::move(converted));
                        out.kind=ExprKind::Literal;out.args.clear();break;
                    }
                }
                fail("E_CONVERSION","cannot prove conversion into "+out.type.display()+"; use its checked constructor",s);
            }
            if (numeric::domain_included(out.args[0].type,out.type)) break;
            {
                const auto& source=out.args[0];
                std::optional<Value> known;
                if (source.kind==ExprKind::Literal) known=source.literal;
                else if (source.kind==ExprKind::Pos && source.args[0].kind==ExprKind::Literal)
                    known=source.args[0].literal;
                else if (source.kind==ExprKind::Neg && source.type.is_big_integer()
                         && source.args[0].kind==ExprKind::Literal) {
                    const Value* operand=&*source.args[0].literal;
                    known=numeric::evaluate(Op::Neg,source.type,std::span(&operand,1),source.span,limits_.mir.bigint_bits);
                }
                if (source.type.is_big_integer() && (source.kind==ExprKind::Power ||
                    ((source.kind==ExprKind::Neg || source.kind==ExprKind::Pos) && source.args[0].kind==ExprKind::Power)))
                    known=constant_index(source,limits_.mir.bigint_bits);
                if (known && numeric::representable(*known,out.type)) {
                    // A signed arbitrary literal proves e.g. -128 as Int[8]
                    // without prematurely narrowing the positive magnitude.
                    out.literal=numeric::convert_exact(*known,out.type,s);
                    out.kind=ExprKind::Literal;
                    out.args.clear();
                    break;
                }
            }
            if (out.type.is_float() || out.args[0].type.is_float())
                fail("E_CONVERSION","conversion from "+out.args[0].type.display()+" to "+out.type.display()+
                    " requires a supported exact conversion",s);
            fail("E_CONVERSION","cannot prove value-preserving conversion from "+out.args[0].type.display()
                 +" to "+out.type.display()+"; use an explicit fallible conversion",s);
        case ExprKind::Not: case ExprKind::And: case ExprKind::Or:
            arity(input.kind == ExprKind::Not ? 1 : 2);
            for (const auto& arg : out.args) expect(arg.type, Type::boolean(), arg.span);
            out.type = Type::boolean();
            break;
        case ExprKind::If:
            arity(3);
            expect(out.args[0].type, Type::boolean(), out.args[0].span);
            expect(out.args[2].type, out.args[1].type, out.args[2].span);
            out.type = out.args[1].type;
            break;
        case ExprKind::Propagate:
            arity(1);
            check_propagation_operand(out.args[0].type,s);
            check_propagation_target(s);
            out.index=propagated_error(out.args[0].type.type_arguments[1],s);
            out.type=out.args[0].type.type_arguments[0];
            break;
        case ExprKind::Call: fail("E_HIR","unexpected call dispatch",s);
        default: fail("E_HIR", "unknown expression kind", s);
        }
        if (expected && expected->is_fixed_integer() && integer_literal_shape(input))
            out=contextual_integer(std::move(out),*expected);
        return out;
    }
    struct Capture {
        std::string name;
        Type type;
        Span span;
        bool view{};
        std::vector<std::uint32_t> extents{};
    };
    using Captures=std::vector<Capture>;
    TypedPattern typed_pattern(const MatchPattern& input,const Type& expected,Captures& captures,std::size_t nesting,const ViewBounds* view=nullptr) {
        depth(nesting,input.span);
        using K=PatternKind;
        const auto& s=input.span;
        TypedPattern out{input.kind,expected,input.name,{},input.literal,{}, {},{},s};
        if (view && input.kind==K::Value)
            fail("E_TYPE","compare the elements of a borrowed range with a sequence pattern",s);
        // A bare capture of an entire borrowed subject aliases that same
        // range. It cannot turn the backing storage into an owned value.
        if (input.kind==K::Sequence || (view && input.kind==K::Capture)) {
            if (!expected.is_collection()) fail("E_TYPE","sequence pattern requires a List or Array, got "+expected.display(),s);
            if ((input.gap && *input.gap>input.children.size()) || input.rest || input.literal || !input.labels.empty() || input.has_payload)
                fail("E_HIR","invalid sequence pattern",s);
            out.kind=K::Sequence;
            out.gap=input.kind==K::Capture?std::optional<std::size_t>(0):input.gap;
            std::vector<std::uint32_t> extents;
            if (expected.is_array()) {
                auto consider=[&](std::uint32_t n) {
                    if (input.children.size()==n || (out.gap && input.children.size()<n))
                        extents.push_back(static_cast<std::uint32_t>(n-input.children.size()));
                };
                if (view) for (auto n:view->extents) consider(n);
                else consider(expected.extent);
                if (extents.empty()) fail("E_PATTERN",view?"pattern cannot match any possible length of the borrowed range":
                    "pattern cannot match an Array of length "+std::to_string(expected.extent),s);
            }
            if (!input.name.empty()) {
                if (!out.gap || input.name=="_") fail("E_HIR","invalid named sequence rest",s);
                if (expected.contains_result()) fail("E_MUST_USE","a borrowed range cannot discharge pending Result elements",s);
                for (const auto& prior:captures) if (prior.name==input.name)
                    fail("E_NAME","duplicate pattern capture '"+input.name+"'",s,{{"previous capture",prior.span}});
                captures.push_back({input.name,expected,s,true,std::move(extents)});
            }
            for (const auto& child:input.children)
                out.children.push_back(typed_pattern(child,expected.elements.front(),captures,nesting+1));
            return out;
        }
        if (input.kind==K::Value) {
            if (input.literal || !input.children.empty() || !input.labels.empty() || input.rest || input.has_payload)
                fail("E_HIR","invalid value pattern payload",s);
            if (input.name.find('.')!=std::string::npos)
                fail("E_UNSUPPORTED","qualified value patterns require package/name resolution",s);
            if (!expected.equality_defined()) fail("E_TYPE","function values do not define equality for value patterns",s);
            out.local=lookup(input.name,s);
            expect(output_.locals[*out.local].type,expected,s);
            return out;
        }
        if (input.kind==K::Wildcard || input.kind==K::Capture || input.kind==K::Literal) {
            if (!input.children.empty() || !input.labels.empty() || input.rest || input.has_payload)
                fail("E_HIR","invalid atomic pattern payload",s);
            if (input.kind==K::Capture) {
                if (input.name.empty() || input.name=="_") fail("E_NAME","capture requires a name",s);
                auto previous=std::find_if(captures.begin(),captures.end(),[&](const Capture& c){return c.name==input.name;});
                if (previous!=captures.end()) fail("E_NAME","duplicate pattern capture '"+input.name+"'",s,{{"previous capture",previous->span}});
                captures.push_back({input.name,expected,s});
            } else if (input.kind==K::Literal) {
                if (!input.literal) fail("E_HIR","literal pattern has no value",s);
                check_literal(*input.literal,limits_,s);
                if (out.literal->type!=expected) {
                    if (numeric::representable(*out.literal,expected)) out.literal=numeric::convert_exact(*out.literal,expected,s);
                    else fail("E_TYPE","literal pattern has type "+out.literal->type.display()+", expected "+expected.display(),s);
                }
                if (expected.is_product() || expected.is_sum()) fail("E_TYPE","use a constructor or structural pattern for a product/sum",s);
            }
            return out;
        }
        if (input.kind==K::Alternative) {
            if (input.children.size()<2) fail("E_HIR","alternative pattern needs at least two choices",s);
            auto initial=captures;
            std::optional<Captures> first;
            for (const auto& alternative:input.children) {
                auto branch=initial;
                out.children.push_back(typed_pattern(alternative,expected,branch,nesting+1,view));
                if (!first) first=branch;
                else {
                    if (branch.size()!=first->size()) fail("E_PATTERN","alternatives must bind the same names",alternative.span);
                    for (auto& capture:*first) {
                        auto found=std::find_if(branch.begin(),branch.end(),[&](const Capture& c){return c.name==capture.name;});
                        if (found==branch.end() || found->type!=capture.type || found->view!=capture.view)
                            fail("E_PATTERN","alternative capture '"+capture.name+"' is absent or has a different type",alternative.span);
                        capture.extents.insert(capture.extents.end(),found->extents.begin(),found->extents.end());
                    }
                }
            }
            captures=std::move(*first);
            for (auto& capture:captures) {
                auto& sizes=capture.extents;
                std::sort(sizes.begin(),sizes.end());
                sizes.erase(std::unique(sizes.begin(),sizes.end()),sizes.end());
            }
            Coverage coverage(s);
            PatternMatrix rows;
            for (const auto& child:out.children) {
                if (!coverage.subject_useful(rows,&child,expected,view)) fail("E_PATTERN","unreachable alternative pattern",child.span);
                rows.push_back({&child});
            }
            return out;
        }
        const std::vector<Type>* fields=nullptr;
        const std::vector<std::string>* names=nullptr;
        if (input.kind==K::Tuple) {
            if (!expected.is_tuple()) fail("E_TYPE","tuple pattern requires a tuple subject",s);
            fields=&expected.elements;
            out.kind=K::Product;
        } else if (input.kind==K::Record) {
            if (expected.kind!=TypeKind::Record) fail("E_TYPE","record pattern requires a structural record",s);
            fields=&expected.elements; names=&expected.fields; out.kind=K::Product;
        } else if (input.kind==K::Constructor) {
            auto root=input.name.substr(0,input.name.find('.'));
            if (bindings_.contains(root)) fail("E_PATTERN","value pattern must refer to a constant constructor, not local binding '"+root+"'",s);
            auto identity=visible_name(input.name,s);
            auto dot=identity.rfind('.');
            if (expected.is_sum()) {
                auto name=dot==std::string::npos?identity:identity.substr(dot+1);
                if (dot!=std::string::npos && identity.substr(0,dot)!=expected.nominal) fail("E_PATTERN","constructor belongs to another enum",s);
                auto found=std::find(expected.fields.begin(),expected.fields.end(),name);
                if (found==expected.fields.end()) fail("E_PATTERN","unknown variant '"+name+"' of "+expected.display(),s);
                auto tag=static_cast<std::uint32_t>(found-expected.fields.begin());
                out.variant=tag; fields=&expected.elements[tag].elements; names=&expected.variant_fields[tag];
            } else if (expected.kind==TypeKind::Struct && identity==expected.nominal) {
                out.kind=K::Product; fields=&expected.elements; names=&expected.fields;
            } else fail("E_PATTERN","constructor '"+input.name+"' is not a constructor of "+expected.display(),s);
            if (fields->empty() && input.has_payload) fail("E_PATTERN","nullary constructor pattern must be bare",s);
            if (!fields->empty() && !input.has_payload) fail("E_PATTERN","payload constructor requires a pattern",s);
        } else fail("E_HIR","unknown pattern kind",s);
        if (!input.labels.empty() && input.labels.size()!=input.children.size()) fail("E_HIR","invalid pattern labels",s);
        if (!input.label_spans.empty() && input.label_spans.size()!=input.children.size()) fail("E_HIR","invalid pattern label spans",s);
        std::vector<std::optional<Span>> used(fields->size());
        bool named=false; std::size_t next=0;
        for (std::size_t i=0;i<input.children.size();++i) {
            auto label=input.labels.empty()?std::string{}:input.labels[i];
            auto site=input.label_spans.empty()?input.children[i].span:input.label_spans[i];
            std::size_t index;
            if (label.empty()) {
                if (named || input.kind==K::Record) fail("E_PATTERN","positional pattern follows a named field or record",site);
                index=next++;
            } else {
                named=true;
                if (!names) fail("E_PATTERN","tuple pattern does not have named fields",site);
                auto found=std::find(names->begin(),names->end(),label);
                if (found==names->end()) fail("E_FIELD","unknown pattern field '"+label+"'",site);
                index=static_cast<std::size_t>(found-names->begin());
            }
            if (index>=fields->size()) fail("E_PATTERN","too many payload patterns",site);
            if (used[index]) fail("E_PATTERN","payload field matched twice",site,{{"previous pattern",*used[index]}});
            if (expected.kind==TypeKind::Struct) field_access(expected,expected.fields.at(index),site);
            used[index]=site;
            out.indices.push_back(static_cast<std::uint32_t>(index));
            out.children.push_back(typed_pattern(input.children[i],(*fields)[index],captures,nesting+1));
        }
        if (!input.rest && std::any_of(used.begin(),used.end(),[](const auto& value){return !value;}))
            fail("E_PATTERN","closed pattern must cover every field",s);
        if (input.rest && input.kind==K::Tuple) fail("E_PATTERN","tuple binding has no rest wildcard",s);
        return out;
    }
    void bind_captures(TypedPattern& pattern,const std::map<std::string,LocalId>& locals) {
        if (pattern.kind==PatternKind::Capture || (pattern.kind==PatternKind::Sequence && !pattern.name.empty())) pattern.local=locals.at(pattern.name);
        for (auto& child:pattern.children) bind_captures(child,locals);
    }
    static void check_compound(const Type& type,std::optional<ExprKind> compound,const Span& s) {
        if (compound && type.is_list() && type.contains_result())
            fail("E_MUST_USE","compound assignment of Result-bearing List requires explicit transfer; use ordinary assignment",s);
        if (compound) {
            const bool float_op=compound==ExprKind::Add || compound==ExprKind::Sub || compound==ExprKind::Mul || compound==ExprKind::Power || compound==ExprKind::FloatDiv;
            if ((compound==ExprKind::FloatDiv && !type.is_float()) ||
                (!type.is_integer() && !(type.is_float() && float_op) &&
                 !((type.is_blob() || type.is_list()) && compound==ExprKind::Add)))
                fail("E_TYPE","compound arithmetic assignment requires a compatible operand type",s);
        }
    }
    Type resolve_target(const Stmt& input,Statement& out,std::size_t nesting) {
        const auto& s=input.span;
        if (input.target_path.size()>limits_.nesting) fail("E_LIMIT","assignment path exceeds nesting budget",s);
        out.local = lookup(input.name, s);
        const auto& local = output_.locals[*out.local];
        if (!local.mutable_binding) fail("E_MUTABILITY", "cannot assign to immutable binding '" + input.name + "'", s,
                                         {{"immutable binding declared here",local.span}});
        Type assignment_type=local.type;
        for (const auto& step:input.target_path) {
            const auto& at=step.span;
            if (step.field.empty()==!step.index)
                fail("E_HIR","target step must be exactly one field or index",at);
            if (step.index) {
                if (!assignment_type.is_collection()) fail("E_TYPE","indexed assignment requires an Array or List",at);
                auto index=expr(*step.index,nesting+1);
                if (!index.type.is_integer()) fail("E_TYPE","assignment index must be integer",index.span);
                out.target_path.push_back({{},std::move(index),at});
                Type child=assignment_type.sequence_element();
                assignment_type=std::move(child);
                continue;
            }
            if (!assignment_type.is_named_product()) fail("E_TYPE","field assignment requires a named product",at);
            auto found=std::find(assignment_type.fields.begin(),assignment_type.fields.end(),step.field);
            if (found==assignment_type.fields.end()) fail("E_FIELD","type "+assignment_type.display()+" has no field '"+step.field+"'",at);
            field_access(assignment_type,step.field,at);
            auto index=static_cast<std::uint32_t>(found-assignment_type.fields.begin());
            if (assignment_type.kind!=TypeKind::Struct || !assignment_type.mutable_fields[index])
                fail("E_MUTABILITY","field '"+step.field+"' of "+assignment_type.display()+" is immutable",at);
            out.target_path.push_back({index,{},at});
            Type child=assignment_type.elements[index];
            assignment_type=std::move(child);
        }
        return assignment_type;
    }
    struct ScopeValue { const Type* hint; };
    std::pair<Statement,bool> match(const Stmt& input,std::size_t nesting,bool nested=false,
                                    const Type* hint=nullptr,bool shared_scope=false) {
        depth(nesting,input.span);
        const auto& s=input.span;
        if (input.expressions.size()!=1 || input.cases.empty() || !input.body.empty() || !input.alternate.empty() ||
            (!input.target_path.empty() && input.match_mode!=MatchMode::Assign)) fail("E_HIR","malformed match statement",s);
        Statement out{StmtKind::Match,{},{},{},{},s};
        out.match_mode=input.match_mode;
        const bool declaration=input.match_mode==MatchMode::Val || input.match_mode==MatchMode::Var;
        const bool assignment=input.match_mode==MatchMode::Assign;
        if (!declaration && (input.annotation || input.pattern)) fail("E_HIR","unexpected match binding metadata",s);
        if (!declaration && !assignment && !input.name.empty()) fail("E_HIR","unexpected match target",s);
        if (declaration && input.pattern && !input.name.empty()) fail("E_HIR","ambiguous match binding",s);
        out.match_compound=compound_operation(input.match_assignment);
        if (input.match_assignment!=StmtKind::Assign && (!assignment || !out.match_compound))
            fail("E_HIR","invalid match assignment operator",s);
        const bool shift=out.match_compound==ExprKind::Shl || out.match_compound==ExprKind::Shr;
        std::optional<Type> power_base;
        if (assignment) {
            auto target=resolve_target(input,out,nesting);
            check_compound(target,out.match_compound,s);
            if (out.match_compound==ExprKind::Power) power_base=target;
            else if (!shift) out.match_result=std::move(target);
        } else if (nested && hint) out.match_result=*hint;
        else if (input.match_mode==MatchMode::Return) out.match_result=return_type();
        else if (input.annotation) { check_type(*input.annotation,limits_,s); out.match_result=*input.annotation; }
        const auto& subject=input.expressions.front();
        auto id=view_id(subject);
        // Binding case locals can reallocate output_.locals.
        const auto bounds=id?output_.locals[*id].view:std::nullopt;
        const auto* view=bounds?&*bounds:nullptr;
        const bool direct=subject.kind==ExprKind::Call || subject.kind==ExprKind::MemberCall;
        out.expressions.push_back(subject.argument_mode==ParameterMode::Take?transfer_binding(subject):
                                  id?local_value(*id,subject.span):expr(subject,nesting+1,nullptr,direct));
        const auto& type=out.expressions[0].type;
        if (type.is_reader()) fail("E_ACCESS","a direct reader requires with val",subject.span);
        std::optional<std::size_t> reader_arm;
        bool falls=false;
        Coverage coverage(s);
        PatternMatrix rows;
        // A later arm can supply the type needed by None, [] or a lambda.
        // Save only the unresolved expression and its lexical bindings.
        // Prefix statements and guards are resolved exactly once.
        struct PendingValue { std::size_t arm; Expr expression; std::vector<LocalId> bindings; };
        std::vector<PendingValue> pending;
        std::exception_ptr first_inference_error;
        out.cases.reserve(input.cases.size()); // pattern pointers in matrix remain stable
        for (const auto& arm:input.cases) {
            Captures captures;
            auto pattern=typed_pattern(arm.pattern,type,captures,nesting+1,view);
            if (type.is_reader_wrapper()) {
                const bool success=pattern.kind==PatternKind::Constructor && pattern.variant==type.reader_tag();
                const bool fallback=pattern.kind==PatternKind::Wildcard && reader_arm.has_value();
                if (!fallback && pattern.kind!=PatternKind::Constructor)
                    fail("E_ACCESS","match a reader factory with explicit success and failure cases",arm.span);
                if (success) {
                    if (arm.guard || pattern.children.size()!=1 ||
                        (pattern.children[0].kind!=PatternKind::Capture && pattern.children[0].kind!=PatternKind::Wildcard))
                        fail("E_ACCESS","use an unguarded reader binding or an explicit discard on success",arm.span);
                    reader_arm=out.cases.size();
                }
            }
            if (!coverage.subject_useful(rows,&pattern,type,view)) fail("E_PATTERN","unreachable case",arm.pattern.span);
            // A synthetic with arm belongs to the same lexical scope as
            // the provided value, reader or numbered input.
            if (!shared_scope) scopes_.emplace_back();
            std::map<std::string,LocalId> names;
            std::vector<LocalId> ids;
            for (const auto& capture:captures) {
                auto id=bind(capture.name,capture.type,capture.type.is_reader(),capture.span);
                if (capture.type.is_reader())
                    readers_.emplace(id,ReaderBinding{capture.type.type_arguments[0].is_text()?
                        ExprKind::FilesTextChunks:ExprKind::FilesChunks,true});
                names.emplace(capture.name,id); ids.push_back(id);
                if (capture.view) {
                    auto start=bind("<start:"+capture.name+">",Type::natural(64),false,capture.span);
                    auto length=bind("<length:"+capture.name+">",Type::natural(64),false,capture.span);
                    output_.locals[id].view=ViewBounds{start,length,capture.extents};
                    ids.push_back(start);ids.push_back(length);
                }
            }
            bind_captures(pattern,names);
            TypedCase selected{std::move(pattern),{}, {},{},std::move(ids),arm.span};
            if (arm.guard) {
                selected.guard=expr(*arm.guard,nesting+1);
                expect(selected.guard->type,Type::boolean(),selected.guard->span);
            }
            bool value_mode=nested || input.match_mode!=MatchMode::Statement;
            std::vector<Stmt> prefix=arm.body;
            std::optional<Stmt> tail;
            if (value_mode && !prefix.empty() && (prefix.back().kind==StmtKind::Evaluate ||
                (prefix.back().kind==StmtKind::Scope && (prefix.back().pattern || !prefix.back().name.empty())) ||
                (prefix.back().kind==StmtKind::Match && prefix.back().match_mode==MatchMode::Statement))) {
                tail=std::move(prefix.back()); prefix.pop_back();
            }
            auto [body,arm_falls]=sequence(prefix,nesting+1);
            selected.body=std::move(body);
            if (tail) {
                auto context=out.match_result?&*out.match_result:nullptr;
                if (tail->kind==StmtKind::Match || tail->kind==StmtKind::Scope) {
                    ScopeValue value{context};
                    auto [inner,normal]=tail->kind==StmtKind::Scope
                        ? statement(*tail,nesting+1,&value)
                        : match(*tail,nesting+1,true,context);
                    arm_falls=arm_falls && normal;
                    if (arm_falls) selected.value=local_value(inner.scope_result?*inner.scope_result:*inner.local,tail->span);
                    selected.body.push_back(std::move(inner));
                } else {
                    if (tail->expressions.size()!=1) fail("E_HIR","malformed block value",tail->span);
                    if (!context && power_base && power_base->is_float() && float_literal_shape(tail->expressions[0]))
                        context=&*power_base;
                    if (!context && arm_falls && !shift && !power_base && input.cases.size()>1) {
                        Attempt attempt(*this);
                        try {
                            selected.value=expr(tail->expressions[0],nesting+1);
                            attempt.commit();
                        } catch (const Diagnostic& error) {
                            if (error.code!="E_INFER") throw;
                            if (!first_inference_error) first_inference_error=std::current_exception();
                            pending.push_back({out.cases.size(),std::move(tail->expressions[0]),scopes_.back()});
                        }
                    } else {
                        auto value=expr(tail->expressions[0],nesting+1,context);
                        if (arm_falls) selected.value=std::move(value);
                    }
                }
            } else if (value_mode && arm_falls) {
                if (selected.body.empty() || selected.body.back().kind!=StmtKind::LocalBlock)
                    fail("E_MATCH","a value block must end with an expression on every normal path",arm.span);
                const auto& last=selected.body.back();
                selected.value=local_value(*last.local,last.span);
            }
            if (selected.value) {
                const auto& value=*selected.value;
                if (power_base) check_exponent(*power_base,value.type,value.span);
                if (shift && !value.type.is_integer()) fail("E_TYPE","shift requires an integer count",value.span);
                if (out.match_result) expect_return(value.type,*out.match_result,value.span);
                else out.match_result=value.type;
            }
            falls|=arm_falls && input.match_mode!=MatchMode::Return;
            if (type.is_reader_wrapper()) for (auto local:selected.captures) readers_.erase(local);
            if (!shared_scope) pop_scope();
            out.cases.push_back(std::move(selected));
            if (!arm.guard) rows.push_back({&out.cases.back().pattern});
        }
        if (!out.match_result && first_inference_error) std::rethrow_exception(first_inference_error);
        for (auto& retry:pending) {
            scopes_.push_back(std::move(retry.bindings));
            for (auto local:scopes_.back()) bindings_[output_.locals.at(local).name].push_back(local);
            auto value=expr(retry.expression,nesting+1,&*out.match_result);
            expect(value.type,*out.match_result,value.span);
            out.cases[retry.arm].value=std::move(value);
            pop_scope();
        }
        out.exhaustive=!coverage.subject_useful(rows,nullptr,type,view);
        if (type.is_reader_wrapper()) {
            if (!out.exhaustive || !reader_arm) fail("E_MATCH","reader match must handle both outcomes",s);
            // Dispatch on the ownership tag before inspecting error payloads.
            // The unguarded success arm is disjoint from all earlier cases.
            std::rotate(out.cases.begin(),out.cases.begin()+*reader_arm,out.cases.begin()+*reader_arm+1);
        }
        if (!out.exhaustive && (nested || input.match_mode!=MatchMode::Statement)) fail("E_MATCH","non-exhaustive value match",s);
        if (nested && falls) {
            // Keep the result alive through the inner cleanup. The parent
            // consumes this temporary exactly like a local declaration.
            out.match_mode=MatchMode::Val;
            out.local=bind("<block result "+std::to_string(output_.locals.size())+">",*out.match_result,false,s);
            output_.locals[*out.local].temporary=true;
        }
        if (declaration) {
            if (!out.match_result) fail("E_TYPE","cannot infer type of match with no normal value",s);
            if (input.pattern) out.pattern=bind_pattern(*input.pattern,*out.match_result,input.match_mode==MatchMode::Var,nesting+1);
            else out.local=bind(input.name,*out.match_result,input.match_mode==MatchMode::Var,s);
        }
        auto normal=falls || (!out.exhaustive && input.match_mode==MatchMode::Statement);
        return {std::move(out),normal};
    }
    std::pair<std::vector<Statement>, bool> scoped(const std::vector<Stmt>& body, std::size_t nesting) {
        scopes_.emplace_back();
        auto result = sequence(body, nesting);
        pop_scope();
        return result;
    }
    std::pair<std::vector<Statement>, bool> sequence(const std::vector<Stmt>& body, std::size_t nesting) {
        std::vector<Statement> result;
        bool falls = true;
        for (const auto& stmt : body) {
            auto [typed, next_falls] = statement(stmt, nesting);
            result.push_back(std::move(typed));
            // Still check unreachable statements, without restoring reachability.
            falls = falls && next_falls;
        }
        return {std::move(result), falls};
    }
    std::optional<BoundMethod> protocol_method(const Type& type,const std::string& name,const Span& span) {
        return find_method(signatures_,type,name,span,
            [&](const auto& key,const auto& sig){consult(key,sig,true);},true,&conformance_work_,limits_.interface_checks);
    }
    // Bind each wrapper exactly once, even when both fields are needed.
    Expression make_cursor(Expression source,const Type& cursor,std::size_t nesting,const Span& at) {
        depth(nesting,at);
        auto u64=Type::natural(64);
        Expression zero{ExprKind::Literal,u64,{},{},{},Value::integer(u64,llvm::APInt(64,0)),at};
        const auto type=source.type;
        if (type.is_collection() || type.is_blob())
            return {ExprKind::Construct,cursor,{std::move(source),std::move(zero)},{},{},{},at};
        if (type.kind==TypeKind::Struct && type.nominal=="Enumerated") {
            auto id=hidden_iteration_local(type,at,false);
            auto field=[&](unsigned i)->Expression {
                return {ExprKind::Project,type.elements.at(i),{local_value(id,at)},{},{},{},at,i};
            };
            auto inner=make_cursor(field(0),cursor.elements.at(0),nesting+1,at);
            Expression numbered{ExprKind::Construct,cursor,{std::move(inner),field(1),std::move(zero)},{},{},{},at};
            return {ExprKind::Pipe,cursor,{std::move(source),std::move(numbered)},id,{},{},at};
        }
        check_adapter_source(type,at);
        if (auto method=protocol_method(type,"iter",at))
            source=protocol_call(*method,std::move(source),nesting+1,at);
        expect(source.type,cursor,at);
        return source;
    }
    Type iterator_element(const Type& cursor,const Type& result,const Span& s) {
        if (!result.is_sum() || result.nominal!="Option" || result.type_arguments.size()!=1)
            fail("E_INTERFACE","Iterator.next must return Option[(Item, Self)]",s);
        const auto& pair=result.type_arguments[0];
        if (!pair.is_tuple() || pair.elements.size()!=2 || pair.elements[1]!=cursor || result!=Type::option(pair))
            fail("E_INTERFACE","Iterator.next must return Option[(Item, Self)] with the same cursor type",s);
        const auto& element=pair.elements[0];
        require_conformance(signatures_,cursor,Type::named("Iterator",{element}),limits_,s,conformance_work_,
            [&](const auto& key,const auto& sig){consult(key,sig,true);});
        return element;
    }
    Type input_element(const Type& cursor,const Type& result,const Span& at) {
        if (!result.is_sum() || result.nominal!="Option" || result.type_arguments.size()!=1)
            fail("E_INTERFACE","Input.next must return Option[Item]",at);
        auto element=result.type_arguments[0];
        require_conformance(signatures_,cursor,Type::named("Input",{element}),limits_,at,conformance_work_,
            [&](const auto& key,const auto& sig){consult(key,sig,true);});
        return element;
    }
    Type protocol_result(const BoundMethod& method,const Span& at) {
        if (method.signature->type_parameters.size()!=method.owner_arguments.size())
            fail("E_INTERFACE","protocol methods cannot have method-level type parameters",at);
        return concrete_type(method.signature->result,method.owner_arguments,limits_,at);
    }
    void check_adapter_source(const Type& source,const Span& s) {
        // Check the protocol even if a saved value is never traversed. Inspect
        // contracts only: constructing an adapter must not execute iter/next.
        const Type* base=&source;
        while (base->kind==TypeKind::Struct && base->nominal=="Enumerated") base=&base->elements.at(0);
        if (base->is_collection() || base->is_blob()) return;
        Type cursor=*base;
        if (auto it=protocol_method(*base,"iter",s)) {
            cursor=protocol_result(*it,s);
            require_conformance(signatures_,*base,Type::named("Iterable",{cursor}),limits_,s,conformance_work_,
                [&](const auto& key,const auto& sig){consult(key,sig,true);});
        }
        auto next=protocol_method(cursor,"next",s);
        if (!next) fail("E_INTERFACE","enumerate requires an iterable source, found "+base->display(),s);
        iterator_element(cursor,protocol_result(*next,s),s);
    }
    bool input_source(const Expr& e) {
        if (e.kind!=ExprKind::Name || !bindings_.contains(e.name)) return false;
        const auto& type=output_.locals.at(bindings_.at(e.name).back()).type;
        if (type.is_collection() || type.is_blob() || protocol_method(type,"iter",e.span)) return false;
        auto next=protocol_method(type,"next",e.span);
        return next && next->signature->mode(0)==ParameterMode::Inout;
    }
    Expression protocol_call(const BoundMethod& method,Expression receiver,std::size_t nesting,const Span& span,
                              ParameterMode mode=ParameterMode::Value) {
        if (method.signature->type_parameters.size()!=method.owner_arguments.size() || method.signature->parameters.size()!=1 || method.signature->mode(0)!=mode)
            fail("E_INTERFACE","protocol method must take only self and have no method-level generic parameters",span);
        Expr call{ExprKind::Call,{{ExprKind::Name,{},"<protocol receiver>",{},span}},method.key,{},span};
        call.args.front().argument_mode=mode;
        return resolve_call(call,nesting,nullptr,false,std::move(receiver),method.owner_arguments);
    }
    std::uint32_t array_extent(const Expression& count,const std::string& operation) {
        auto constant=constant_index(count,limits_.mir.bigint_bits);
        if (!constant || !constant->type.is_integer())
            fail("E_TYPE",operation+" length must be a known compile-time integer",count.span);
        if (constant->type.is_signed() && constant->bits.isNegative())
            fail("E_ARGUMENT",operation+" length must be nonnegative",count.span);
        auto extent=constant->bits.getLimitedValue();
        if (extent>UINT32_MAX)
            fail("E_LIMIT",operation+" length exceeds UInt32 representation",count.span);
        return static_cast<std::uint32_t>(extent);
    }
    LocalId hidden_local(Type type,const Span& span,const char* name,bool tail=false) {
        if (output_.locals.size()>=std::numeric_limits<LocalId>::max()) fail("E_LIMIT","too many local bindings",span);
        auto id=static_cast<LocalId>(output_.locals.size());
        output_.locals.push_back({name,std::move(type),false,span,tail,{},true});
        return id;
    }
    LocalId hidden_iteration_local(Type type,const Span& span,bool tail) {
        return hidden_local(std::move(type),span,tail?"<unvisited for elements>":"<iterator cursor>",tail);
    }
    Expression numbering_start(const Expr& call,std::size_t nesting) {
        auto type=Type::natural(64);
        if (call.args.size()==1)
            return {ExprKind::Literal,type,{},{},{},Value::integer(type,llvm::APInt(64,0)),call.span};
        auto start=expr(call.args[1],nesting+1,&type);
        expect(start.type,type,start.span);
        return start;
    }
    Expression open_context(const Stmt& input,Expression acquisition,std::vector<Statement>& prefix,std::size_t nesting) {
        const auto& s=input.span;
        const auto type=acquisition.type;
        auto provide=protocol_method(type,"provide",s);
        auto close=protocol_method(type,"close",s);
        if (!provide || !close)
            fail("E_INTERFACE","with requires Context with provide(borrow self) and close(take self) -> Unit",s);
        auto value=protocol_result(*provide,s);
        auto completion=protocol_result(*close,s);
        auto protocol=Type::named("Context",{value});
        std::optional<std::uint32_t> error_variant;
        if (completion.is_result()) {
            const auto& error=completion.type_arguments[1];
            if (inferred_boundary() || !return_type().is_result() || !return_type().type_arguments[1].is_list())
                fail("E_INTERFACE","fallible close requires a function or do block returning Result[T, List["+error.display()+"]]",s);
            if (defer_depth_) fail("E_CONTROL","fallible close cannot propagate out of defer",s);
            error_variant=collected_error(error,return_type().type_arguments[1].elements[0],s,true);
            protocol=Type::named("FallibleContext",{value,error});
        }
        require_conformance(signatures_,type,protocol,limits_,s,conformance_work_,
            [&](const auto& key,const auto& sig){consult(key,sig,true);});

        // Keep the owner outside the bindings so body defers run before close.
        auto owner=bind("<with owner "+std::to_string(output_.locals.size())+">",type,false,s);
        prefix.push_back({StmtKind::Val,owner,{std::move(acquisition)},{},{},s});
        auto provided=protocol_call(*provide,local_value(owner,s),nesting+1,s,ParameterMode::Borrow);
        auto finish=protocol_call(*close,local_value(owner,s),nesting+1,s,ParameterMode::Take);
        Statement cleanup{StmtKind::Defer,{},{},{},{},s};
        if (completion.is_result()) cleanup.fallible_cleanup=FallibleCleanup{error_variant,return_type()};
        cleanup.body.push_back({completion.is_result()?StmtKind::Ignore:StmtKind::Evaluate,{},{std::move(finish)},{},{},s});
        prefix.push_back(std::move(cleanup));
        return provided;
    }
    Statement bind_context(const Stmt& input,Expression provided,std::size_t nesting) {
        const auto& s=input.span;
        auto value=provided.type;
        Statement binding{StmtKind::Val,{},{std::move(provided)},{},{},s};
        if (input.pattern) binding.pattern=bind_pattern(*input.pattern,value,false,nesting+1);
        else binding.local=bind(input.name,value,false,s);
        return binding;
    }
    bool scope_body(const Stmt& input,Statement& out,std::size_t nesting,const ScopeValue* value,
                    std::optional<Statement> binding={}) {
        if (value) {
            if (input.body.size()!=1 || input.body.front().kind!=StmtKind::Match ||
                input.body.front().cases.size()!=1 || input.body.front().cases.front().guard ||
                input.body.front().cases.front().pattern.kind!=PatternKind::Wildcard)
                fail("E_HIR","malformed with value block",input.span);
            auto [inner,falls]=match(input.body.front(),nesting+1,true,value->hint,true);
            if (binding) {
                auto& body=inner.cases.front().body;
                body.insert(body.begin(),std::move(*binding));
            }
            // The final expression must survive both user defers and resource
            // cleanup. The parent arm owns the temporary on normal exits.
            if (falls) out.scope_result=inner.local;
            out.body.push_back(std::move(inner));
            return falls;
        }
        auto [body,falls]=sequence(input.body,nesting+1);
        if (binding) {
            body.insert(body.begin(),std::move(*binding));
            out.body.push_back({StmtKind::Scope,{},{},std::move(body),{},input.span});
        } else {
            for (auto& stmt:body) out.body.push_back(std::move(stmt));
        }
        return falls;
    }
    std::pair<Statement,bool> context_scope(const Stmt& input,Expression acquisition,std::size_t nesting,
                                            const ScopeValue* value) {
        Statement out{StmtKind::Scope,{},{},{},{},input.span};
        scopes_.emplace_back();
        auto provided=open_context(input,std::move(acquisition),out.body,nesting);
        scopes_.emplace_back();
        auto cleanup=out.body.size()-1;
        bool falls=scope_body(input,out,nesting,value,bind_context(input,std::move(provided),nesting));
        if (auto& action=out.body.at(cleanup).fallible_cleanup; action && out.scope_result) {
            const auto& result=output_.locals.at(*out.scope_result).type;
            if (result.is_result()) {
                if (result.type_arguments[1]!=return_type().type_arguments[1])
                    fail("E_PROPAGATE","a fallible with result must use the same error list as its return target",input.span);
                action->result=out.scope_result;
            }
        }
        pop_scope();
        pop_scope();
        return {std::move(out),falls};
    }
    std::pair<Statement,bool> numbered_scope(const Stmt& input,std::size_t nesting,const ScopeValue* value) {
        const auto& call=input.expressions.front();
        check_enumerate_arguments(call,true);
        const auto& source=call.args.front();
        if (source.kind!=ExprKind::Name || !source.args.empty() || !source.specialization.empty() ||
            !bindings_.contains(source.name))
            fail("E_ACCESS","scoped enumerate requires a named mutable input",source.span);
        auto id=bindings_.at(source.name).back();
        check_source_available(id,source.span);
        Statement out{StmtKind::Scope,{},{},{},{},input.span};
        Type item;
        if (readers_.contains(id)) item=stream_item(readers_.at(id).kind);
        else {
            require_owned_binding(id,source.span);
            const auto& local=output_.locals.at(id);
            if (!local.mutable_binding) fail("E_MUTABILITY","scoped enumerate requires a mutable source",source.span);
            auto next=protocol_method(local.type,"next",source.span);
            if (!next || next->signature->mode(0)!=ParameterMode::Inout || local.type.is_collection() || local.type.is_blob())
                fail("E_INTERFACE","scoped enumerate requires an Input with inout next",source.span);
            item=input_element(local.type,protocol_result(*next,source.span),source.span);
            if (local.type.contains_result()) fail("E_MUST_USE","an inout input cannot contain outstanding Result obligations",source.span);
            // Check availability even if the body never enters a loop.
            out.expressions.push_back(local_value(id,source.span));
        }
        numbered_sources_.emplace(id,source.span);
        auto initial=numbering_start(call,nesting);
        scopes_.emplace_back();
        auto index=bind(input.name,Type::natural(64),true,input.span);
        auto step=bind("<enumerate step "+std::to_string(index)+">",Type::natural(64),true,input.span);
        auto logical=Type::distinct("$NumberedInput",Type::natural(64));
        logical.type_arguments={output_.locals.at(id).type,item};
        check_type(logical,limits_,source.span);
        numbering_.emplace(index,Numbering{id,step,std::move(logical)});
        Expression zero{ExprKind::Literal,Type::natural(64),{},{},{},
                        Value::integer(Type::natural(64),llvm::APInt(64,0)),call.span};
        out.body.push_back({StmtKind::Var,index,{std::move(initial)},{},{},input.span});
        out.body.push_back({StmtKind::Var,step,{std::move(zero)},{},{},input.span});
        bool falls=scope_body(input,out,nesting,value);
        numbering_.erase(index);
        numbered_sources_.erase(id);
        pop_scope();
        return {std::move(out),falls};
    }
    LocalId transferred_reader(const Expr& e) const {
        if (local_block_ || e.kind!=ExprKind::Name || e.argument_mode!=ParameterMode::Take)
            fail("E_ACCESS","transfer a named reader with take",e.span);
        auto name=e;
        name.argument_mode=ParameterMode::Value;
        auto id=reader_id(name);
        if (!id || !readers_.at(*id).owned)
            fail("E_ACCESS","return take requires a reader owned by this function",e.span);
        return *id;
    }
    std::pair<Statement, bool> statement(const Stmt& input, std::size_t nesting,const ScopeValue* scope_value=nullptr) {
        depth(nesting, input.span);
        if (input.kind==StmtKind::LocalBlock) {
            if (!input.annotation || input.body.size()!=1 || input.body.front().kind!=StmtKind::Match ||
                input.body.front().match_mode!=MatchMode::Return || !input.expressions.empty() || !input.alternate.empty() ||
                !input.cases.empty() || input.pattern || !input.name.empty() || !input.target_path.empty())
                fail("E_HIR","invalid local return block",input.span);
            check_type(*input.annotation,limits_,input.span);
            Statement out{StmtKind::LocalBlock,{},{},{},{},input.span};
            if (output_.locals.size()>=std::numeric_limits<LocalId>::max()) fail("E_LIMIT","too many local bindings",input.span);
            out.local=static_cast<LocalId>(output_.locals.size());
            output_.locals.push_back({"<do result>",*input.annotation,false,input.span,false,{},true});
            auto prior=local_block_;
            auto loops=loop_depth_,defers=defer_depth_;
            local_block_=&input;
            loop_depth_=defer_depth_=0;
            auto [body,falls]=scoped(input.body,nesting+1);
            local_block_=prior;
            loop_depth_=loops;defer_depth_=defers;
            if (falls) fail("E_HIR","local block has no result",input.span);
            out.body=std::move(body);
            return {std::move(out),true};
        }
        if (!local_block_ && (output_.implicit_script || output_.cell_output) && (input.kind==StmtKind::Return ||
            (input.kind==StmtKind::Match && input.match_mode==MatchMode::Return)))
            fail("E_CONTROL",output_.implicit_script?
                "return is not available in a root script; use @entry for an explicit return value":
                "return is not available in a REPL cell; enter an expression to display its value",input.span);
        if (defer_depth_ && (input.kind==StmtKind::Return ||
            (input.kind==StmtKind::Match && input.match_mode==MatchMode::Return)))
            fail("E_CONTROL","return cannot leave a defer block",input.span);
        if (input.kind==StmtKind::Match) {
            if (!input.diagnostic.empty()) fail("E_HIR","unexpected diagnostic message on match",input.span);
            return match(input,nesting);
        }
        if (!input.cases.empty() || input.match_mode!=MatchMode::Statement) fail("E_HIR","unexpected match metadata",input.span);
        const auto& s = input.span;
        Statement out{input.kind, {}, {}, {}, {}, s};
        if (!input.diagnostic.empty() && input.kind!=StmtKind::Assert)
            fail("E_HIR","unexpected diagnostic message on non-assert statement",s);
        if (input.diagnostic.size()>65536) fail("E_LIMIT","assertion diagnostic message exceeds implementation budget",s);
        out.diagnostic=input.diagnostic;
        bool falls = true;
        auto arity = [&](std::size_t count) {
            if (input.expressions.size() != count) fail("E_HIR", "wrong statement operand count", s);
        };
        bool declaration = input.kind == StmtKind::Val || input.kind == StmtKind::Var;
        auto compound=compound_operation(input.kind);
        bool assignment = input.kind == StmtKind::Assign || compound.has_value();
        Type assignment_type;
        if (!input.target_path.empty() && !assignment)
            fail("E_HIR","target path attached to non-assignment statement",s);
        if (!declaration && input.annotation) fail("E_HIR", "unexpected binding annotation", s);
        if (input.pattern && ((!declaration && input.kind!=StmtKind::For && input.kind!=StmtKind::Scope) || !input.name.empty())) fail("E_HIR","unexpected pattern payload",s);
        const bool managed_scope=input.kind==StmtKind::Scope && (!input.name.empty() || input.pattern);
        if (!declaration && !assignment && !managed_scope && !input.name.empty()) fail("E_HIR", "unexpected statement name", s);
        if (input.kind != StmtKind::If && !input.alternate.empty()) fail("E_HIR", "unexpected alternate body", s);
        if (input.kind != StmtKind::If && input.kind != StmtKind::While && input.kind != StmtKind::For && input.kind != StmtKind::Scope && input.kind != StmtKind::Defer
            && !input.body.empty()) fail("E_HIR", "unexpected statement body", s);
        // Resolve the assignment target before the RHS, and the new binding
        // only after resolving its initializer.
        if (assignment) assignment_type=resolve_target(input,out,nesting);
        const Type* expected=nullptr;
        if (declaration && input.annotation) expected=&*input.annotation;
        else if (compound==ExprKind::Power && assignment_type.is_float() && input.expressions.size()==1 &&
                 float_literal_shape(input.expressions.front())) expected=&assignment_type;
        else if (assignment && compound!=ExprKind::Power && compound!=ExprKind::Shl && compound!=ExprKind::Shr) expected=&assignment_type;
        else if (input.kind==StmtKind::Return) expected=&return_type();
        auto boolean=Type::boolean();
        if (input.kind==StmtKind::Assert) expected=&boolean;
        if (managed_scope && input.expressions.size()==1) {
            const auto& call=input.expressions.front();
            if (call.kind==ExprKind::Call && call.name=="enumerate" && !bindings_.contains(call.name) &&
                visible_name(call.name,call.span)==call.name && !signatures_.contains(call.name)) {
                Signature missing;missing.missing=true;dependency(call.name,std::move(missing));
                if (input.pattern) fail("E_TYPE","scoped enumerate requires one name",s);
                return numbered_scope(input,nesting,scope_value);
            }
        }
        const Expr* enumeration=nullptr;
        for (const auto& operand : input.expressions) {
            // Mutable inputs and case-local views need contextual enumeration.
            // Owned sources use the same evaluation order as saved values.
            if (input.kind==StmtKind::For && operand.kind==ExprKind::Call && operand.name=="enumerate" &&
                !bindings_.contains(operand.name) && visible_name(operand.name,operand.span)==operand.name &&
                !signatures_.contains(operand.name)) {
                Signature missing;missing.missing=true;dependency(operand.name,std::move(missing));
                check_enumerate_arguments(operand);
                if (stream_source(operand.args[0]) || reader_id(operand.args[0]) || view_id(operand.args[0]) || input_source(operand.args[0])) enumeration=&operand;
            }
            const auto& e=enumeration?enumeration->args.front():operand;
            const bool lines=e.name=="stdin.lines" || e.name=="files.lines";
            const bool standard=e.name=="stdin.lines" || e.name=="stdin.chunks" || e.name=="stdin.text_chunks";
            if (input.kind==StmtKind::For) {
                if (e.kind==ExprKind::Name && bindings_.contains(e.name)) {
                    auto index=bindings_.at(e.name).back();
                    if (auto it=numbering_.find(index);it!=numbering_.end()) {
                        if (e.argument_mode!=ParameterMode::Value || !e.args.empty() || !e.specialization.empty())
                            fail("E_ACCESS","expected the scoped enumeration name",e.span);
                        const auto& [id,step,logical]=it->second;
                        out.numbering=std::pair{index,step};
                        if (readers_.contains(id))
                            out.expressions.push_back({readers_.at(id).kind,Type::unit(),{},id,{},{},e.span});
                        else out.expressions.push_back(local_value(id,e.span));
                        continue;
                    }
                }
                if (auto id=reader_id(e)) {
                    out.expressions.push_back({readers_.at(*id).kind,Type::unit(),{},id,{},{},e.span});
                    continue;
                }
            }
            if (input.kind==StmtKind::Return && return_type().is_reader_wrapper()) {
                const auto& type=return_type();
                const bool result=type.is_result();
                const bool success=e.name==(result?"Ok":"Some");
                const bool empty=!result && e.name=="None";
                if ((!success && !empty && !(result && e.name=="Err")) ||
                    e.kind!=(empty?ExprKind::Name:ExprKind::Call) || e.args.size()!=(empty?0u:1u) ||
                    e.argument_mode!=ParameterMode::Value || !e.specialization.empty() || !e.labels.empty())
                    fail("E_ACCESS","return Some(take reader) or None, or Ok(take reader) or Err(error)",e.span);
                Expression value{ExprKind::VariantConstruct,type,{},{},{},{},e.span,
                                 success?type.reader_tag():1u-type.reader_tag()};
                if (success) {
                    auto id=transferred_reader(e.args[0]);
                    auto arg=local_value(id,e.args[0].span);
                    expect(arg.type,type.type_arguments[0],arg.span);
                    value.args.push_back(std::move(arg));
                } else if (result) {
                    auto error=expr(e.args[0],nesting+1,&type.type_arguments[1]);
                    expect(error.type,type.type_arguments[1],error.span);
                    value.args.push_back(std::move(error));
                }
                out.expressions.push_back(std::move(value));
                continue;
            }
            if (e.argument_mode==ParameterMode::Take &&
                (managed_scope || declaration || input.kind==StmtKind::Assign || input.kind==StmtKind::Return)) {
                if (input.kind==StmtKind::Return && return_type().is_reader()) {
                    out.expressions.push_back(local_value(transferred_reader(e),e.span));
                    continue;
                }
                auto transfer=transfer_binding(e);
                if (managed_scope) {
                    if (transfer.type.kind!=TypeKind::Struct)
                        fail("E_TYPE","with take requires a Context structure",e.span);
                    return context_scope(input,std::move(transfer),nesting,scope_value);
                }
                out.expressions.push_back(std::move(transfer));
                continue;
            }
            if (managed_scope && !stream_source(e)) {
                if (e.kind!=ExprKind::Call && e.kind!=ExprKind::MemberCall && e.kind!=ExprKind::Propagate)
                    fail("E_TYPE","with expects a stream, constructor, factory call or take of a named context",e.span);
                auto call=expr(e,nesting+1,nullptr,true);
                if (call.type.kind==TypeKind::Struct && !call.type.is_reader())
                    return context_scope(input,std::move(call),nesting,scope_value);
                if ((call.kind!=ExprKind::Call && call.kind!=ExprKind::Propagate) || !call.type.is_reader())
                    fail("E_TYPE","with expects a Context or reader; use match or propagate a Result with ?",e.span);
                out.expressions.push_back(std::move(call));
                continue;
            }
            if ((managed_scope || input.kind==StmtKind::For) && stream_source(e)) {
                Signature missing;missing.missing=true;dependency(e.name,std::move(missing));
                const auto arity=e.args.size();
                if ((!standard && !arity) || arity>2 ||
                    !e.specialization.empty() || !e.owner_specialization.empty() ||
                    e.argument_mode!=ParameterMode::Value || (!e.labels.empty() && e.labels.size()!=arity))
                    fail("E_ARGUMENT",e.name+(lines?(standard?" accepts optional max_bytes and timeout_ms":
                         " expects a Text path and optional max_bytes"):
                         standard?" accepts optional size and timeout_ms":
                         " expects a Text path and optional size"),e.span);
                std::vector<Expression> args;
                std::optional<unsigned> line_limit;
                bool timed=false,sized=false;
                for (std::size_t i=0;i<arity;++i) {
                    const bool path=!standard && i==0;
                    std::string_view label=e.labels.empty()?std::string_view{}:std::string_view(e.labels[i]);
                    const auto& arg=e.args[i];
                    if (arg.argument_mode!=ParameterMode::Value)
                        fail("E_ARGUMENT",e.name+" requires ordinary arguments",arg.span);
                    if (path) {
                        if (!label.empty() && label!="path") fail("E_ARGUMENT",e.name+" expects argument path",arg.span);
                    } else if (!lines && !sized && (label=="size" || (label.empty() && !timed))) {
                        sized=true;
                    } else if (lines && label=="max_bytes" && !line_limit) {
                        line_limit=static_cast<unsigned>(i);
                    } else if (standard && label=="timeout_ms" && !timed) {
                        timed=true;
                        args.push_back(timeout_argument(arg,nesting+1));
                        continue;
                    } else {
                        fail("E_ARGUMENT",e.name+(lines?(standard?" accepts max_bytes and timeout_ms once by name":
                             " accepts max_bytes once by name"):standard?" accepts size and timeout_ms once":
                             " accepts size once"),arg.span);
                    }
                    auto type=path?Type::text():Type::natural(64);
                    args.push_back(expr(arg,nesting+1,&type));
                    expect(args.back().type,type,arg.span);
                }
                bool text=e.name.ends_with(".text_chunks");
                auto kind=lines?(standard?ExprKind::StdinLines:ExprKind::FileLines):
                          standard?(text?ExprKind::StdinTextChunks:ExprKind::StdinChunks):
                                   (text?ExprKind::FilesTextChunks:ExprKind::FilesChunks);
                out.expressions.push_back({kind,Type::unit(),std::move(args), {},{}, {},e.span});
                out.expressions.back().line_limit_arg=line_limit;
                continue;
            }
            auto view=input.kind==StmtKind::For?view_id(e):std::nullopt;
            out.expressions.push_back(view?local_value(*view,e.span):expr(e,nesting+1,expected));
        }
        switch (input.kind) {
        case StmtKind::Val: case StmtKind::Var: {
            arity(1);
            Type type = out.expressions[0].type;
            if (input.annotation) {
                check_type(*input.annotation, limits_, s);
                expect(type, *input.annotation, out.expressions[0].span);
            }
            if (input.pattern) out.pattern=bind_pattern(*input.pattern,type,input.kind==StmtKind::Var,nesting+1);
            else out.local = bind(input.name, type, input.kind == StmtKind::Var, s);
            break;
        }
        case StmtKind::Assign: case StmtKind::AddAssign: case StmtKind::SubAssign: case StmtKind::MulAssign: case StmtKind::PowerAssign:
        case StmtKind::FloatDivAssign: case StmtKind::FloorDivAssign: case StmtKind::ModAssign: case StmtKind::BitAndAssign:
        case StmtKind::BitOrAssign: case StmtKind::BitXorAssign: case StmtKind::ShlAssign: case StmtKind::ShrAssign: {
            arity(1);
            Type type = assignment_type;
            check_compound(type,compound,s);
            if (compound==ExprKind::Power) {
                check_exponent(type,out.expressions[0].type,out.expressions[0].span);
            } else if (compound==ExprKind::Shl || compound==ExprKind::Shr) {
                if (!out.expressions[0].type.is_integer()) fail("E_TYPE","shift requires an integer count",s);
            } else expect(out.expressions[0].type, type, out.expressions[0].span);
            break;
        }
        case StmtKind::Return:
            if (out.expressions.empty()) expect_return(Type::unit(),return_type(),s);
            else { arity(1); expect_return(out.expressions[0].type, return_type(), out.expressions[0].span); }
            falls = false;
            break;
        case StmtKind::If: {
            arity(1);
            expect(out.expressions[0].type, Type::boolean(), out.expressions[0].span);
            auto [yes, yes_falls] = scoped(input.body, nesting+1);
            auto [no, no_falls] = scoped(input.alternate, nesting+1);
            out.body = std::move(yes);
            out.alternate = std::move(no);
            falls = yes_falls || no_falls;
            break;
        }
        case StmtKind::For: {
            arity(1);
            if (!input.pattern) fail("E_HIR","for requires a binding pattern",s);
            // Resolve the source before introducing names: for x in x
            // reads the outer binding. The source is evaluated once.
            // Bind a returned adapter once. Project through ordinary typed
            // locals so access, cleanup and Result checks see the same places.
            std::vector<Statement> setup;
            std::vector<Expression> starts;
            while (out.expressions[0].type.nominal=="Enumerated" && out.expressions[0].type.kind==TypeKind::Struct) {
                const auto type=out.expressions[0].type;
                auto id=hidden_iteration_local(type,s,false);
                setup.push_back({StmtKind::Val,id,{std::move(out.expressions[0])},{},{},s});
                auto field=[&](unsigned index) {
                    return Expression{ExprKind::Project,type.elements.at(index),{local_value(id,s)}, {},{}, {},s,index};
                };
                starts.push_back(field(1));
                out.expressions[0]=field(0);
            }
            const auto source=out.expressions[0].type;
            Type element;
            if (stream_chunks(out.expressions[0].kind)) {
                element=stream_item(out.expressions[0].kind);
                check_type(Type::option(element),limits_,s);
            } else if (source.is_collection() || source.is_blob()) {
                element=source.sequence_element();
                if (source.contains_result()) out.remaining=hidden_iteration_local(source,s,true);
            } else {
                // An explicit inout enumeration consumes next() even on a
                // source which also offers a repeatable iter() traversal.
                auto it=out.numbering?std::nullopt:protocol_method(source,"iter",s);
                if (it) {
                    auto initialized=protocol_call(*it,std::move(out.expressions[0]),nesting+1,s);
                    require_conformance(signatures_,source,Type::named("Iterable",{initialized.type}),limits_,s,conformance_work_,
                        [&](const auto& key,const auto& sig){consult(key,sig,true);});
                    out.expressions[0]=std::move(initialized);
                }
                const auto cursor=out.expressions[0].type;
                auto next=protocol_method(cursor,"next",s);
                if (!next) fail("E_INTERFACE","for source "+source.display()+" must implement Input, Iterator or Iterable with an Iterator cursor",s);
                if (!it && next->signature->mode(0)==ParameterMode::Inout) {
                    const auto& receiver=out.expressions[0];
                    if (receiver.kind!=ExprKind::Name || !receiver.local)
                        fail("E_ACCESS","iteration with inout next requires a mutable local source",receiver.span);
                    if (cursor.contains_result())
                        fail("E_MUST_USE","an inout input cannot contain outstanding Result obligations",receiver.span);
                    auto call=protocol_call(*next,receiver,nesting+1,s,ParameterMode::Inout);
                    element=input_element(cursor,call.type,s);
                    out.iterator_next=std::move(call);
                } else {
                    auto id=hidden_iteration_local(cursor,s,cursor.contains_result());
                    out.iterator_cursor=id;
                    if (cursor.contains_result()) out.remaining=id;
                    auto call=protocol_call(*next,Expression{ExprKind::Name,cursor,{},id,{}, {},s},nesting+1,s);
                    element=iterator_element(cursor,call.type,s);
                    out.iterator_next=std::move(call);
                }
            }
            for (auto it=starts.rbegin();it!=starts.rend();++it) {
                element=Type::tuple({it->type,element});
                check_type(element,limits_,s);
                out.expressions.push_back(std::move(*it));
            }
            if (enumeration || out.numbering) {
                auto index=Type::natural(64);
                if (enumeration) out.expressions.push_back(numbering_start(*enumeration,nesting));
                element=Type::tuple({index,element});
                check_type(element,limits_,s);
            }
            scopes_.emplace_back();
            out.pattern=bind_pattern(*input.pattern,element,false,nesting+1);
            ++loop_depth_;
            auto [body,body_falls]=sequence(input.body,nesting+1);
            --loop_depth_;pop_scope();
            out.body=std::move(body);
            if (!setup.empty()) {
                setup.push_back(std::move(out));
                return {Statement{StmtKind::Scope,{},{},std::move(setup),{},s},true};
            }
            // A source may be empty; normal exhaustion is a possible path.
            break;
        }
        case StmtKind::While: {
            arity(1);
            expect(out.expressions[0].type, Type::boolean(), out.expressions[0].span);
            ++loop_depth_;
            auto [body, body_falls] = scoped(input.body, nesting+1);
            --loop_depth_;
            out.body = std::move(body);
            // Conservatively allow the condition to be false; no termination proof yet.
            break;
        }
        case StmtKind::Defer: {
            arity(0);
            // Declaration is lexical, evaluation is deferred. A cleanup
            // may have its own loops, but may not target the registering
            // function's surrounding control flow.
            auto saved=loop_depth_;
            loop_depth_=0;++defer_depth_;
            auto [body,ignored]=scoped(input.body,nesting+1);
            --defer_depth_;loop_depth_=saved;
            out.body=std::move(body);
            break;
        }
        case StmtKind::Scope: {
            arity(managed_scope?1:0);
            scopes_.emplace_back();
            if (managed_scope) {
                if (input.pattern) fail("E_TYPE","a stream reader requires one name",s);
                const auto& init=out.expressions[0];
                auto kind=init.kind;
                if (init.type.is_reader())
                    kind=init.type.type_arguments[0].is_text()?ExprKind::FilesTextChunks:ExprKind::FilesChunks;
                out.local=bind(input.name,Type::reader(binary_chunks(kind)),true,s);
                readers_.emplace(*out.local,ReaderBinding{kind,true});
            }
            falls=scope_body(input,out,nesting,scope_value);
            if (managed_scope) readers_.erase(*out.local);
            pop_scope();
            break;
        }
        case StmtKind::Break: case StmtKind::Continue:
            arity(0);
            if (!loop_depth_) fail("E_CONTROL", "loop control used outside a loop", s);
            falls = false;
            break;
        case StmtKind::LocalBlock: case StmtKind::Match: fail("E_HIR","unexpected block dispatch",s);
        case StmtKind::Assert:
            arity(1); expect(out.expressions[0].type,Type::boolean(),out.expressions[0].span);
            break;
        case StmtKind::Evaluate: case StmtKind::Ignore:
            arity(1);
            // Scalar values in this fragment do not carry a must-use resource.
            break;
        default: fail("E_HIR", "unknown statement kind", s);
        }
        return {std::move(out), falls};
    }
};
} // namespace

void validate_cell_prefix(const Program& prefix,std::map<std::string,Span> bindings) {
    auto add=[&](const std::string& name,const Span& site) {
        if (name=="_") return;
        auto [previous,inserted]=bindings.emplace(name,site);
        if (!inserted) duplicate_binding(name,site,previous->second);
    };
    auto pattern=[&](auto&& self,const BindingPattern& node)->void {
        if (!node.name.empty()) add(node.name,node.span);
        for (const auto& child:node.elements) self(self,child);
    };
    // Future declarations can resolve names in initializers. Only inspect
    // completed binding sites whose names cannot change as input continues.
    for (const auto& stmt:prefix.script_body) {
        if (stmt.kind!=StmtKind::Val && stmt.kind!=StmtKind::Var &&
            (stmt.kind!=StmtKind::Match || (stmt.match_mode!=MatchMode::Val && stmt.match_mode!=MatchMode::Var))) continue;
        if (stmt.pattern) pattern(pattern,*stmt.pattern);
        else add(stmt.name,stmt.span);
    }
}

static void validate_script_definition(const Definition& def) {
    if (def.name!=implicit_script_name || def.entry_attribute || def.result!=Type::unit() ||
        !def.parameters.empty() || !def.generic_parameters.empty() || def.receiver || def.owner_target ||
        def.owner_parameters || !def.preconditions.empty() || !def.postconditions.empty() || def.effect_upper || def.cell_mutability)
        fail("E_HIR","invalid synthetic root script definition",def.span);
}
static void validate_cell_definition(const Definition& def) {
    if (def.name!=cell_function_name || def.entry_attribute || def.implicit_script || def.result!=Type::unit() ||
        def.parameters.size()!=def.cell_mutability->size() || !def.generic_parameters.empty() || def.receiver ||
        def.owner_target || def.owner_parameters || !def.preconditions.empty() || !def.postconditions.empty() || def.effect_upper ||
        std::any_of(def.parameters.begin(),def.parameters.end(),[](const auto& p){return p.mode!=ParameterMode::Value;}))
        fail("E_HIR","invalid synthetic REPL cell definition",def.span);
}
Signatures collect_signatures(const std::vector<Definition>& definitions, Limits limits) {
    Signatures result;
    std::map<std::string, const Span*> origins;
    const Span* entry=nullptr;
    std::map<std::string_view,const Span*> dependency_entries;
    bool script_entry=false;
    for (const auto& def : definitions) {
        if (def.implicit_script) validate_script_definition(def);
        else if (def.name==implicit_script_name) fail("E_NAME","reserved synthetic script identity",def.span);
        if (def.cell_mutability) validate_cell_definition(def);
        else if (def.name==cell_function_name) fail("E_NAME","reserved synthetic REPL cell identity",def.span);
        if (def.imported_entry && (!def.entry_attribute || def.implicit_script || def.cell_mutability))
            fail("E_HIR","invalid imported entry metadata",def.span);
        if (def.entry_attribute || def.implicit_script) {
            const auto& site=def.implicit_script?def.span:*def.entry_attribute;
            if (!def.generic_parameters.empty() || def.receiver || def.owner_target)
                fail("E_ENTRY","@entry requires a nongeneric top-level function",site);
            if (def.imported_entry) {
                auto [first,inserted]=dependency_entries.emplace(def.span.file,&site);
                if (!inserted) fail("E_ENTRY","multiple entry functions",site,{{"previous entry",*first->second}});
            } else {
                if (entry) fail("E_ENTRY",script_entry!=def.implicit_script?
                    "top-level executable statements cannot coexist with @entry (module-scope storage is not implemented)":
                    "multiple entry functions",site,{{"previous entry",*entry}});
                entry=&site;
                script_entry=def.implicit_script;
            }
        }
        if (def.name.empty()) fail("E_NAME", "empty function name", def.span);
        if (def.name=="Shared") fail("E_NAME","cannot redeclare core Shared constructor",def.span);
        auto [origin,added]=origins.emplace(def.name,&def.span);
        if (!added) fail("E_NAME", "duplicate function '" + def.name + "'", def.span,
                        {{"previous function",*origin->second}});
        if (!def.implicit_script && !def.cell_mutability) result.emplace(def.name,template_signature(def,limits));
    }
    return result;
}
static ResolvedFunction resolve_scoped(const Definition& def,const Signatures& signatures,Limits limits,
                                       const SourceNamespaces* namespaces) {
    auto it = signatures.find(def.name);
    if (def.implicit_script) {
        if (it!=signatures.end() || def.name!=implicit_script_name)
            fail("E_HIR","synthetic script cannot have a callable signature",def.span);
        validate_script_definition(def);
    } else if (def.cell_mutability) {
        validate_cell_definition(def);
        if (it!=signatures.end()) fail("E_HIR","synthetic REPL cell cannot have a callable signature",def.span);
    } else if (it == signatures.end() || it->second != signature(def, limits))
        fail("E_HIR", "function definition has no matching collected signature", def.span);
    auto function=compiler_stack::run([&] {
        return Resolver(def,signatures,limits,namespaces).run(def);
    });
    check_access(function,signatures,function.dependencies);
    check_must_use(function,function.dependencies,def.resource_close);
    return function;
}
ResolvedFunction resolve(const Definition& def,const Signatures& signatures,Limits limits) {
    return resolve_scoped(def,signatures,limits,nullptr);
}
// Check concrete nested payloads at the first user request. Waiting until a
// helper specializes would point the user at the library's encode(item) call.
static void check_json_type(const Type& type,const SerializationSchemas& schemas,const Span& at) {
    if (type.is_integer() || type.is_float() || type.is_text() || type.is_char() || type==Type::boolean()) return;
    if (type.is_collection()) return check_json_type(type.elements.front(),schemas,at);
    if (type.is_sum() && type.nominal=="Option") return check_json_type(type.type_arguments.at(0),schemas,at);
    if (type.kind!=TypeKind::Struct)
        fail("E_DERIVE","JSON encoding is not defined for "+type.display(),at);
    auto schema=schemas.find(type.nominal);
    if (schema==schemas.end())
        fail("E_DERIVE","JSON encoding of "+type.display()+" requires @derive(Serialize)",at);
    for (std::size_t i=0;i<type.elements.size();++i)
        check_json_type(type.elements[i],schemas,schema->second.fields.at(i).span);
}

// Build ordinary HIR before InstanceExpansion so generated nodes count toward
// the same budget and participate in dependency and effect checking.
static Definition json_encoder(const Definition& source,const Type& type,
        const SerializationSchemas& schemas,const Span& at) {
    check_json_type(type,schemas,at);
    auto def=source;
    def.source_extent.reset();
    def.derive_json=Definition::JsonDerivation::None;
    const auto site=source.span;
    auto literal=[&](std::string value)->Expr {
        return {ExprKind::Literal,{},{},Value::blob(Type::text(),std::move(value)),site};
    };
    auto call=[&](std::string name,Expr argument)->Expr {
        Expr result{ExprKind::Call,{},std::move(name),{},site};
        result.args.push_back(std::move(argument));
        return result;
    };
    auto join=[&](std::vector<Expr> parts)->Expr {
        return {ExprKind::TextJoin,std::move(parts),{},{},site};
    };
    Expr value{ExprKind::Name,{},source.parameters.at(0).name,{},site};
    auto generate=[&]()->Expr {
        if (type.is_integer() || type==Type::boolean()) return call("Ok",join({value}));
        if (type.is_text() || type.is_char()) return call("Ok",call("quote",join({value})));
        if (type.is_float()) return call("encode_float",value);
        if (type.is_collection()) return call("encode_items",value);
        if (type.is_sum() && type.nominal=="Option") return call("encode_optional",value);
        const auto& schema=schemas.at(type.nominal).fields;
        std::vector<Expr> parts;
        parts.push_back(literal("{"));
        for (std::size_t i=0;i<type.fields.size();++i) {
            if (i) parts.push_back(literal(","));
            parts.push_back(call("quote",literal(schema.at(i).key)));
            parts.push_back(literal(":"));
            Expr field{ExprKind::Field,{value},type.fields[i],{},site};
            parts.push_back({ExprKind::Propagate,{call("encode",std::move(field))},{},{},site});
        }
        parts.push_back(literal("}"));
        return call("Ok",join(std::move(parts)));
    };
    def.body={{StmtKind::Return,{},{},{generate()},{},{},site}};
    return def;
}

static bool json_option(const Type& type) {
    return type.is_sum() && type.nominal=="Option";
}

static void check_json_target(const Type& type,const SerializationSchemas& schemas,const Span& at) {
    if (type.is_integer() || type.is_float() || type.is_char() || type.is_text() || type==Type::boolean()) return;
    if (type.is_collection()) return check_json_target(type.elements.front(),schemas,at);
    if (json_option(type)) return check_json_target(type.type_arguments.front(),schemas,at);
    if (type.kind!=TypeKind::Struct)
        fail("E_DERIVE","JSON decoding is not defined for "+type.display(),at);
    auto schema=schemas.find(type.nominal);
    if (schema==schemas.end())
        fail("E_DERIVE","JSON decoding of "+type.display()+" requires @derive(Deserialize)",at);
    for (std::size_t i=0;i<type.elements.size();++i)
        check_json_target(type.elements[i],schemas,schema->second.fields.at(i).span);
}

static Definition json_decoder(const Definition& source,const Type& type,
        const SerializationSchemas& schemas,const Span& at) {
    check_json_target(type,schemas,at);
    auto def=source;
    def.source_extent.reset();
    def.derive_json=Definition::JsonDerivation::None;
    const auto site=source.span;
    Expr doc{ExprKind::Name,{},source.parameters.at(0).name,{},site};
    auto call=[&](std::string name,std::vector<Expr> args,std::vector<Type> types={}) {
        Expr result{ExprKind::Call,std::move(args),std::move(name),{},site};
        result.specialization=std::move(types);
        return result;
    };
    auto propagate=[&](Expr value) {
        return Expr{ExprKind::Propagate,{std::move(value)},{},{},site};
    };
    def.body.clear();
    auto generate=[&]()->Expr {
        if (type.is_text()) return call("read_text_value",{doc});
        if (type.is_char()) return call("read_char_value",{doc});
        if (type==Type::boolean()) return call("read_bool_value",{doc});
        if (type.is_big_integer()) return call("read_int_value",{doc});
        if (type.is_fixed_integer()) return call("read_fixed_value",{doc},{type});
        if (type.is_float()) return call("read_float_value",{doc},{type});
        if (type.is_list()) return call("read_values",{doc},{type.elements.front()});
        if (type.is_array()) {
            Expr count{ExprKind::Literal,{},{},Value::integer(Type::natural(64),llvm::APInt(64,type.extent)),site};
            auto items=propagate(call("read_fixed_items",{doc,std::move(count)},{type.elements.front()}));
            Expr array{ExprKind::ListToArray,{std::move(items)},{},{},site,type};
            return call("Ok",{std::move(array)});
        }
        if (json_option(type)) return call("read_optional",{doc},{type.type_arguments.front()});
        def.body.push_back({StmtKind::Evaluate,{},{},{propagate(call("require_object",{doc}))},{},{},site});
        std::vector<Expr> fields;
        for (std::size_t i=0;i<type.elements.size();++i) {
            const auto& field=type.elements[i];
            const auto& key=schemas.at(type.nominal).fields.at(i).key;
            Expr literal{ExprKind::Literal,{},{},Value::blob(Type::text(),key),site};
            bool optional=json_option(field);
            fields.push_back(propagate(call(optional?"optional_field":"required_field",
                {doc,std::move(literal)},{optional?field.type_arguments.front():field})));
        }
        auto checked=call(type.nominal+".try_create",std::move(fields),type.type_arguments);
        // Resolve the nominal constructor in its declaration scope. A user
        // type named Value would otherwise resolve to std.json.Value.
        checked.span=schemas.at(type.nominal).declaration;
        return call("constructed",{doc,std::move(checked)},{type});
    };
    auto result=generate();
    def.body.push_back({StmtKind::Return,{},{},{std::move(result)},{},{},site});
    return def;
}

void PreparedProgram::request(const Specializations& requests,const Limits& limits) {
    // Effect-bounded interfaces require proof for the concrete method even
    // if the generic body never calls it. Schedule that specialization
    // in the same bounded demand worklist, not recursive compilation.
    auto pending=requests;
    auto effect_proof=[&](const BoundMethod& method,EffectMask upper,const Span& span) {
        record_effect_proof(method,upper,span,effect_requirements,pending,limits);
    };
    while (!pending.empty()) {
        auto item=pending.extract(pending.begin());
        const auto& name=item.key();
        const auto& request=item.mapped();
        if (auto existing=instantiated.find(name);existing!=instantiated.end()) {
            if (existing->second.function!=request.function || existing->second.arguments!=request.arguments)
                fail("E_HIR","inconsistent generic specialization identity",request.span);
            continue;
        }
        if (instantiated.size()>=limits.specializations)
            fail("E_LIMIT","generic function specialization count exceeds implementation budget",request.span);
        auto source=templates.find(request.function);
        if (source==templates.end() || source->second.generic_parameters.size()!=request.arguments.size() ||
            name!=specialization_name(request.function,request.arguments,request.span) || signatures.contains(name))
            fail("E_HIR","invalid generic specialization request",request.span);
        for (const auto& arg:request.arguments) check_type(arg,limits,request.span);
        if (auto rules=generic_effect_requirements.find(request.function);rules!=generic_effect_requirements.end()) {
            for (const auto& rule:rules->second) {
                auto charge=[&](std::size_t nodes) {
                    if (conformance_work>limits.interface_checks || nodes>limits.interface_checks-conformance_work)
                        fail("E_LIMIT","generic implementation effect evidence budget exhausted",request.span);
                    conformance_work+=nodes;
                };
                charge(1);
                for (const auto& pattern:rule.argument_patterns) {
                    std::size_t nodes=0;measure_type(pattern,1,nodes,rule.span);charge(nodes);
                }
                for (const auto& arg:request.arguments) {
                    std::size_t nodes=0;measure_type(arg,1,nodes,request.span);charge(nodes);
                }
                if (rule.argument_patterns.size()!=request.arguments.size()) continue;
                std::vector<std::optional<Type>> inferred(rule.parameters);
                bool matches=true;
                for (std::size_t i=0;i<request.arguments.size() && matches;++i)
                    matches=infer_type(rule.argument_patterns[i],request.arguments[i],inferred);
                if (matches && std::all_of(inferred.begin(),inferred.end(),[](const auto& arg){return arg.has_value();})) {
                    std::vector<Type> arguments;
                    for (auto& arg:inferred) arguments.push_back(std::move(*arg));
                    // A definitely inapplicable conditional impl must not
                    // constrain unrelated calls. Inferred effects in its
                    // prerequisites are still conservatively unknown here.
                    try {
                        for (std::size_t i=0;i<rule.constraints.size();++i)
                            for (const auto& constraint:rule.constraints[i])
                                require_conformance(signatures,arguments[i],instantiate_interface(constraint,arguments,limits,rule.span),
                                    limits,rule.span,conformance_work,[](const auto&,const auto&){});
                    } catch (const Diagnostic& diagnostic) {
                        if (diagnostic.code!="E_INTERFACE") throw;
                        matches=false;
                    }
                }
                if (matches) add_effect_requirement(effect_requirements,name,rule.upper,rule.span,limits);
            }
        }
        for (std::size_t i=0;i<source->second.generic_parameters.size();++i)
            for (const auto& constraint:source->second.generic_parameters[i].constraints)
                require_conformance(signatures,request.arguments[i],instantiate_interface(interface_type(constraint),request.arguments,limits,request.span),limits,request.span,conformance_work,
                    [](const std::string&,const Signature&){},0,effect_proof);
        try {
            auto expansion=InstanceExpansion(request.arguments,limits,specialization_nodes,request.span);
            const auto& pattern=source->second;
            auto def=[&] {
                if (pattern.derive_json==Definition::JsonDerivation::Encode)
                    return expansion.expand(json_encoder(pattern,request.arguments.at(0),serialized_fields,request.span),name);
                // Validate wrappers at the user's call site, before forwarding
                // to encode, deserialize or from_document inside the library.
                if (pattern.derive_json==Definition::JsonDerivation::EncodeRequest)
                    check_json_type(request.arguments.at(0),serialized_fields,request.span);
                if (pattern.derive_json==Definition::JsonDerivation::DecodeRequest)
                    check_json_target(request.arguments.at(0),deserialized_fields,request.span);
                if (pattern.derive_json==Definition::JsonDerivation::Decode)
                    return expansion.expand(json_decoder(pattern,request.arguments.at(0),deserialized_fields,request.span),name);
                return expansion.expand(pattern,name);
            }();
            signatures.emplace(name,signature(def,limits));
            functions.push_back(std::move(def));
            instantiated.emplace(name,request);
        } catch (const Diagnostic& d) {
            auto related=d.related;
            related.push_back({"instantiation of "+name,request.span});
            throw Diagnostic(d.code,d.what(),d.span,std::move(related));
        }
    }
}
std::vector<EffectRequirement> PreparedProgram::take_effect_requirements() {
    std::vector<EffectRequirement> out;
    out.reserve(effect_requirements.size());
    while (!effect_requirements.empty()) {
        auto item=effect_requirements.extract(effect_requirements.begin());
        out.push_back({std::move(item.key().first),item.key().second,std::move(item.mapped())});
    }
    return out;
}
ResolvedFunction resolve_instance(const PreparedProgram& program,std::size_t index,Limits limits) {
    const auto& definition=program.functions.at(index);
    try {
        return resolve_scoped(definition,program.signatures,limits,program.namespaces.get());
    } catch (const NeedResult&) {
        throw;
    } catch (const Diagnostic& d) {
        auto instance=program.instantiated.find(definition.name);
        if (instance==program.instantiated.end()) throw;
        auto related=d.related;
        related.push_back({"instantiation of "+definition.name,instance->second.span});
        throw Diagnostic(d.code,d.what(),d.span,std::move(related));
    }
}
void ResultInference::register_functions() {
    while (registered<program.functions.size()) {
        const auto& def=program.functions[registered];
        if (pending_result(def.result)) pending.emplace(def.name,registered);
        ++registered;
    }
}
ResultInference::ResultInference(PreparedProgram& ready,Limits budget,CachedResult lookup)
    :program(ready),limits(budget),cached(std::move(lookup)) {
    register_functions();
    enabled=!pending.empty() || std::any_of(program.templates.begin(),program.templates.end(),
        [](const auto& item){return pending_result(item.second.result);});
    if (enabled && program.namespaces) for (const auto& [_,members]:program.namespaces->modules)
        for (const auto& [key,symbol]:members) symbols.emplace(symbol.identity,&symbol);
}
// Resolve one lowering root and just the signatures it actually needs.
// Dependencies can be far ahead of their callers in the module worklist.
void ResultInference::prepare(std::size_t index) {
    root_body.reset();
    if (!enabled || deferred.contains(index)) return;
    register_functions();
    const auto& root=program.functions[index];
    if (pending_result(root.result) && !pending.contains(root.name)) return; // already resolved
    std::vector<std::size_t> stack{index};
    std::set<std::size_t> active;
    while (!stack.empty()) {
        auto i=stack.back();
        const auto& def=program.functions[i];
        if (++attempts>limits.specialization_nodes) fail("E_LIMIT","error inference budget exceeded",def.span);
        active.insert(i);
        try {
            const Type* result=cached?cached(def):nullptr;
            std::optional<ResolvedFunction> body;
            if (!result) {
                body=resolve_instance(program,i,limits);
                result=&body->signature.result;
            }
            auto instance=program.instantiated.find(def.name);
            auto* request=instance==program.instantiated.end()?nullptr:&instance->second;
            if (program.exported_inference.contains(request?request->function:def.name)) {
                auto expose=[&](auto&& self,const Type& type)->void {
                    // Private types supplied by the caller are already in its scope.
                    if (request && std::find(request->arguments.begin(),request->arguments.end(),type)!=request->arguments.end()) return;
                    auto found=symbols.find(type.nominal);
                    if (found!=symbols.end() && !found->second->exported)
                        fail("E_VISIBILITY","inferred result exposes nonpublic type '"+type.nominal+"'",def.span,
                            {{"nonpublic declaration",found->second->span}});
                    for (const auto& child:type.elements) self(self,child);
                    for (const auto& arg:type.type_arguments) self(self,arg);
                };
                expose(expose,*result);
            }
            if (pending_result(def.result)) program.signatures.at(def.name).result=*result;
            if (body && i==index) root_body=std::move(body);
            else if (body) {
                // Lower now, but publish the whole bundle (including lifted
                // functions) only at its original position in the module.
                auto& bundle=deferred[i];
                bundle.inputs=emit(*body,bundle.functions);
            }
            pending.erase(def.name);
            // The one-shot compiler has no cache keys to build from source.
            // A deferred bundle owns all information needed at its position.
            if (!cached && i!=index) program.functions[i]=Definition{};
            active.erase(i);
            stack.pop_back();
        } catch (const NeedResult& request) {
            // Appending an instance can relocate definitions. Retain only indices.
            if (request.instance && !program.instantiated.contains(request.name)) {
                program.request({{request.name,*request.instance}},limits);
                register_functions();
            }
            auto dependency=pending.find(request.name);
            if (dependency==pending.end()) fail("E_INFER",request.what(),program.functions[i].span);
            auto next=dependency->second;
            if (active.contains(next))
                fail("E_INFER","cyclic error inference through '"+request.name+"'; specify Result[T, E] on a cycle member",program.functions[i].span,
                    {{"inferred signature",program.functions[next].span}});
            stack.push_back(next);
        }
    }
}
LoweringInputs ResultInference::emit(ResolvedFunction& body,std::vector<Function>& output) {
    lower_bundle(body,output,limits.cleanup_expansion);
    LoweringInputs inputs{std::move(body.specializations),{},{}};
    if (cached) {
        inputs.dependencies=std::move(body.dependencies);
        inputs.name_lookups=std::move(body.name_lookups);
    }
    return inputs;
}
LoweringInputs ResultInference::lower(std::size_t index,std::vector<Function>& output,
                                      std::vector<Local>* bindings) {
    if (auto node=deferred.extract(index);node) {
        auto& bundle=node.mapped();
        for (auto& fn:bundle.functions) output.push_back(std::move(fn));
        return std::move(bundle.inputs);
    }
    if (!root_body) root_body=resolve_instance(program,index,limits);
    if (bindings && root_body->cell_output)
        for (auto id:root_body->cell_output->bindings) bindings->push_back(root_body->locals.at(id));
    auto inputs=emit(*root_body,output);
    root_body.reset();
    return inputs;
}
namespace {
VerifiedModule compile_prepared(PreparedProgram ready,Limits limits,PublicApi* api=nullptr) {
    ResultInference inference(ready,limits);
    Module module;
    module.functions.reserve(ready.functions.size());
    // Demand discovery is a finite worklist, not recursive compilation.
    // Register each instance before resolving its body, so ordinary and
    // mutually recursive calls to the same instance reuse its signature.
    for (std::size_t i=0;i<ready.functions.size();++i) {
        inference.prepare(i);
        auto inputs=inference.lower(i,module.functions);
        ready.functions[i]=Definition{};
        ready.request(inputs.specializations,limits);
        if (api && !api->client_modules.empty()) for (const auto& [key,request]:inputs.specializations) {
            if (!api->items.contains(request.function) || api->items.contains(key)) continue;
            const auto* site=ready.namespaces->file(request.span.file);
            if (!site || !api->client_modules.contains(site->module)) continue;
            api->exercised.insert(request.function);
            api->items.emplace(key,PublicApi::Item{"specialization",ready.signatures.at(key)});
            ++api->instances;
        }
    }
    module.effect_requirements=ready.take_effect_requirements();
    ready=PreparedProgram{};
    return VerifiedModule::verify(std::move(module),limits.mir);
}
}
VerifiedModule compile(const std::vector<Definition>& definitions, Limits limits) {
    if (std::any_of(definitions.begin(),definitions.end(),[](const auto& d){return !d.generic_parameters.empty() || !d.parameter_defaults.empty();})) {
        Program program; program.functions=definitions;
        return compile(program,limits);
    }
    return compile_prepared({definitions,collect_signatures(definitions,limits)},limits);
}
PreparedProgram prepare(const Program& program,Limits limits,std::span<const Parameter> retained) {
    const auto capacity=compiler_stack::type_capacity();
    return compiler_stack::run([&]{
        compiler_stack::TypeScope scope(capacity);
        return TypeResolver(program,limits).run(program,retained);
    });
}
InspectedModule inspect_module(const Program& program,std::string module,Limits limits,std::set<std::string> client_modules) {
    PublicApi api;
    api.module=std::move(module);
    api.client_modules=std::move(client_modules);
    if (program.namespaces) {
        auto root=program.namespaces->modules.find(api.module);
        if (root!=program.namespaces->modules.end())
            for (const auto& [_,symbol]:root->second)
                if (symbol.exported) api.exports.insert(symbol.identity);
    }
    const auto capacity=compiler_stack::type_capacity();
    auto ready=compiler_stack::run([&] {
        compiler_stack::TypeScope scope(capacity);
        auto draft=api;
        auto prepared=TypeResolver(program,limits,&draft).run(program);
        api=std::move(draft);
        return prepared;
    });
    auto verified=compile_prepared(std::move(ready),limits,&api);
    for (const auto& function:verified.get().functions) {
        auto found=api.items.find(function.name);
        if (found==api.items.end()) continue;
        auto& signature=found->second.signature;
        signature.result=function.declared_result();
        signature.effect_upper=function.published_effects();
    }
    return {std::move(api),std::move(verified)};
}
PublicApi public_api(const Program& program,std::string module,Limits limits,std::set<std::string> client_modules) {
    return inspect_module(program,std::move(module),limits,std::move(client_modules)).api;
}
VerifiedModule compile(const Program& program,Limits limits) {
    return compile_prepared(prepare(program,limits),limits);
}
} // namespace lang::hir
