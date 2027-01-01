#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include "compiler_stack.hpp"
#include "binary_bound.hpp"
#include "callback_effects.hpp"
#include "return_inference.hpp"
#include "public_api.hpp"
#include "inferred_errors.hpp"
#include "iteration_site.hpp"
#include "lang/hir.hpp"
#include "lang/json_string.hpp"
#include "lang/interpreter.hpp"
#include "lang/call_trace.hpp"
#include "symbol_display.hpp"
#include "lang/frontend.hpp"
#include "core_iteration.hpp"
#include "method_hints.hpp"
#include "spelling_hint.hpp"
#include "access.hpp"
#include "lang/numeric.hpp"
#include <algorithm>
#include <bit>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <list>
#include <numeric>
#include <set>
#include <unordered_set>
#include <unordered_map>

namespace lang::hir {
bool local_extension_target(const Type& target) {
    return target.is_blob() || target.is_integer() || target.is_float() || target.is_char() ||
           target.kind==TypeKind::Bool || target.kind==TypeKind::Unit;
}
std::optional<ExprKind> binary_blob_method(std::string_view name) {
    if (name=="starts_with") return ExprKind::StartsWith;
    if (name=="ends_with") return ExprKind::EndsWith;
    if (name=="contains") return ExprKind::ContainsText;
    if (name=="strip_prefix") return ExprKind::StripPrefix;
    if (name=="strip_suffix") return ExprKind::StripSuffix;
    if (name=="split_once") return ExprKind::SplitOnce;
    if (name=="rsplit_once") return ExprKind::RSplitOnce;
    if (name=="eq_ignore_ascii_case") return ExprKind::EqIgnoreAsciiCase;
    return {};
}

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
        throw Diagnostic("E_IMPORT","module '"+qualifier->second+"' has no declaration '"+std::string(member)+"'"+exported_hint(member,exports),at);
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
    fail("E_NAME","duplicate binding '"+name+"' in the same scope",at,{{"previous binding",previous,RelatedSpan::Kind::BindingConflict}});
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
        e.label_spans.clear();
        for (auto& param:e.lambda_parameters) param.span={};
        e.callee_begin=e.module_member_begin=e.argument_mode_begin=UINT64_MAX;
        for (auto& step:e.steps) step.span={};
        for (auto& child:e.args) self(self,child);
    };
    strip(strip,result);
    return result;
}
// Returned expression trees must remain safe to copy and destroy on
// the caller stack, even when resolution retries on a larger worker.
std::size_t expression_capacity(const Limits& limits) {
    return limits.nesting==Limits{}.nesting
        ?std::max(limits.nesting,compiler_stack::type_capacity()):limits.nesting;
}
void contract_metadata(const Definition& def,Signature& sig,Limits limits) {
    if (def.preconditions.empty() && def.postconditions.empty()) return;
    if (!def.postconditions.empty()) {
        const auto& origin=def.postconditions.front().span;
        for (const auto& p:def.parameters)
            if (p.name=="result") fail("E_NAME","parameter 'result' conflicts with the ensures result binding",p.span,{{"ensures declared here",origin}});
        for (const auto& p:def.generic_parameters)
            if (p.name=="result") fail("E_NAME","generic parameter 'result' conflicts with the ensures result binding",p.span,{{"ensures declared here",origin}});
    }
    std::size_t nodes=0;
    const auto capacity=expression_capacity(limits);
    auto validate=[&](auto&& self,const Expr& e,std::size_t nesting,bool result_binding)->void {
        if (nesting>capacity || nodes>=limits.specialization_nodes || e.steps.size()>=limits.specialization_nodes-nodes)
            fail("E_LIMIT","contract expression budget exceeded",e.span);
        nodes+=1+e.steps.size();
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
// Infer only a complete body with no other effects. Parameter indices
// survive renaming and are part of the caller's session dependency key.
static std::optional<BoolCopy> bool_copy_effect(const Definition& def) {
    if (def.body.size()!=1 || def.receiver || !def.generic_parameters.empty() ||
        !def.preconditions.empty() || !def.postconditions.empty() || def.result!=Type::unit()) return {};
    const auto& s=def.body.front();
    if (s.kind!=StmtKind::Assign || !s.target_path.empty() || s.expressions.size()!=1 ||
        s.expressions.front().kind!=ExprKind::Name) return {};
    std::optional<std::size_t> dest,source;
    for (std::size_t i=0;i<def.parameters.size();++i) {
        const auto& param=def.parameters[i];
        if (param.type!=Type::boolean()) continue;
        if (param.mode==ParameterMode::Inout && param.name==s.name) dest=i;
        if (param.mode==ParameterMode::Value && param.name==s.expressions.front().name) source=i;
    }
    if (!dest || !source) return {};
    return BoolCopy{*dest,*source};
}

Signature signature(const Definition& def, Limits limits) {
    Signature sig{{}, def.result};
    sig.bool_copy=bool_copy_effect(def);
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
// Interface schemas number Self first. Both inputs remain alive for
// the synchronous substitution, and no borrowed type escapes it.
struct ContractArguments {
    const Type& self;
    const std::vector<Type>& parameters;
    std::size_t size() const { return parameters.size()+1; }
    const Type& operator[](std::size_t index) const { return index?parameters[index-1]:self; }
};
void measure_substitution(const Type& pattern,const auto& arguments,std::size_t depth,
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
// A slot lives only while resolving a call or function reference. Its
// explicit type belongs to the input expression, which outlives inference.
class InferenceSlot {
    std::optional<Type> owned_;
    const Type* explicit_{};
public:
    void bind(const Type& t) { explicit_=&t; }
    void operator=(const Type& t) { owned_=t; explicit_=nullptr; }
    bool has_value() const { return explicit_ || owned_.has_value(); }
    explicit operator bool() const { return has_value(); }
    const Type& operator*() const { return explicit_?*explicit_:*owned_; }
    const Type* operator->() const { return &**this; }
    Type take() { return explicit_?*explicit_:std::move(*owned_); }
};

const Type* substitution_value(const Type& type) { return &type; }
const Type* substitution_value(const InferenceSlot& slot) { return slot?&*slot:nullptr; }

// Read only referenced arguments. A hint owns its replacements before
// checking the next expression can change the inference slots.
Type substitute(const Type& pattern,const auto& arguments,std::size_t depth,std::size_t& nodes,const Span& span,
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
            else if (const auto* replacement=substitution_value(arguments[index])) {
                measure_type(*replacement,level,nodes,span);
                check_substitution_size(nodes,span);
                *target=*replacement;
            } else {
                type_budget(level,nodes,span);
                check_substitution_size(nodes,span);
                *target=Type::generic_parameter(index);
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
        // An unresolved Array dimension is a generic slot in HIR only.
        // Its specialization key uses the canonical shape Array[Unit, N].
        // Consume it here so no length argument reaches the runtime ABI.
        bool dimension=false;
        if (t.is_array() && t.type_arguments.size()==1 && t.type_arguments[0].kind==TypeKind::GenericParam) {
            const auto index=t.type_arguments[0].bits;
            if (index>=arguments.size()) fail("E_HIR","unbound Array dimension",span);
            if (const auto* key=substitution_value(arguments[index]); key && !measured) {
                if (key->is_array() || key->kind==TypeKind::Unit) {
                    // Unit is the representative used for unused templates.
                    target->extent=key->extent;
                    target->nominal.clear();
                    dimension=true;
                }
            }
        }
        if (!dimension) schedule(t.type_arguments,target->type_arguments);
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
Type concrete_type(const Type& pattern,const auto& arguments,Limits limits,const Span& span,bool representative=false) {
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
// Intern fully checked results inside one normalization or substitution pass.
class TypeArgumentPool {
    std::unordered_multimap<std::size_t,TypeArguments> entries_;
public:
    template<class Convert>
    void rewrite(TypeArguments& args,Convert convert) {
        if (args.empty()) return;
        std::vector<Type> result;
        result.reserve(args.size());
        for (const auto& t:args) result.push_back(convert(t));
        std::size_t hash=0;
        for (const auto& t:result) hash=hash*31+std::hash<std::string>{}(t.str());
        auto [first,last]=entries_.equal_range(hash);
        for (auto it=first;it!=last;++it) {
            if (it->second.values()==result) {
                args=it->second;
                return;
            }
        }
        args=std::move(result);
        entries_.emplace(hash,args);
    }
};
Signature substitute_contract(const Signature& schema,const auto& arguments,const Span& span) {
    TypeArgumentPool pool;
    auto result=schema;
    auto replace=[&](const Type& t){std::size_t nodes=0;return substitute(t,arguments,1,nodes,span);};
    result.result=replace(schema.result);
    for (std::size_t i=0;i<schema.parameters.size();++i) result.parameters[i]=replace(schema.parameters[i]);
    auto expression=[&](auto&& self,Expr& e)->void {
        if (e.target) e.target=replace(*e.target);
        for (auto& p:e.lambda_parameters) if (p.annotation) p.annotation=replace(*p.annotation);
        pool.rewrite(e.specialization,replace);
        pool.rewrite(e.owner_specialization,replace);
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
        if (p.array_length) ++sig.length_parameters;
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
// Keep ordinary symbols readable and stable. Beyond the old name budget
// switch representation, preserving the prefix used by the growth proof.
constexpr std::size_t readable_symbol_bytes=65536;
std::string symbol_digest(std::string_view text) {
    llvm::SHA256 hash;
    hash.update(llvm::StringRef(text));
    return llvm::toHex(hash.final());
}
std::string specialization_prefix(const std::string& name) {
    constexpr auto suffix_bytes=std::string_view("::[#]").size()+64; // SHA-256 in hexadecimal
    if (name.size()>readable_symbol_bytes-suffix_bytes) return "<function#"+symbol_digest(name)+">::[";
    return name+"::[";
}
std::string specialization_name(const std::string& name,const std::vector<Type>& arguments) {
    auto result=specialization_prefix(name);
    std::optional<llvm::SHA256> digest;
    auto append=[&](std::string_view text) {
        if (!digest && text.size()>readable_symbol_bytes-result.size()) {
            digest.emplace();
            digest->update(llvm::StringRef(result));
            result=specialization_prefix(name);
        }
        if (digest) digest->update(llvm::StringRef(text));
        else result+=text;
    };
    for (std::size_t i=0;i<arguments.size();++i) {
        if (i) append(", ");
        append(arguments[i].str());
    }
    // '#' cannot begin a source type. The full request remains available
    // for consistency checks even when the linkage name is compact.
    if (digest) result+="#"+llvm::toHex(digest->final());
    result+=']';
    return result;
}
std::string instance_label(const std::string& key) {
    auto compact=key.find("::[#");
    if (compact==std::string::npos) return key;
    return key.substr(0,compact)+"::[…]";
}
// Record only bindings established by actual arguments. Contextual and
// explicit type arguments have no source argument to point back to.
struct ArgumentInference {
    std::vector<const Span*> origins;
    const Expression* current{};
    std::optional<unsigned> conflict{};
};
TypeArguments finish_arguments(const Expr& input,std::vector<InferenceSlot>& slots) {
    if (slots.size()==input.specialization.size()) return input.specialization;
    std::vector<Type> result;
    result.reserve(slots.size());
    for (auto& slot:slots) result.push_back(slot.take());
    return result;
}
// A callback's type parameters and holes in its caller have independent
// indices. Use concrete subtrees as evidence, never bind a caller's hole
// as the type of the referenced function.
template<bool partial_context=false>
bool infer_type(const Type& pattern,const Type& actual,std::vector<InferenceSlot>& inferred,
                ArgumentInference* evidence=nullptr,const Expression* source=nullptr) {
    if constexpr (partial_context)
        if (actual.kind==TypeKind::GenericParam) return true;
    if (pattern.kind==TypeKind::GenericParam) {
        if constexpr (partial_context)
            if (symbolic(actual)) return true;
        if (pattern.bits>=inferred.size()) return false;
        auto& slot=inferred[pattern.bits];
        if (slot) {
            if (*slot==actual) return true;
            if (evidence) evidence->conflict=pattern.bits;
            return false;
        }
        if (evidence && evidence->current) evidence->origins[pattern.bits]=&evidence->current->span;
        slot=actual; return true;
    }
    if (pattern.is_array() && pattern.type_arguments.size()==1 &&
        pattern.type_arguments[0].kind==TypeKind::GenericParam) {
        if (!actual.is_array() || actual.elements.size()!=1 || pattern.elements.size()!=1) return false;
        if (actual.type_arguments.empty()) {
            if (!infer_type<partial_context>(pattern.type_arguments[0],Type::array(Type::unit(),actual.extent),
                                            inferred,evidence)) return false;
        } else if (!partial_context) return false;
        return infer_type<partial_context>(pattern.elements[0],actual.elements[0],inferred,evidence);
    }
    if (pattern.kind!=actual.kind || pattern.bits!=actual.bits || pattern.extent!=actual.extent || pattern.overflow!=actual.overflow ||
        pattern.fields!=actual.fields || pattern.nominal!=actual.nominal || pattern.mutable_fields!=actual.mutable_fields ||
        pattern.variant_fields!=actual.variant_fields || pattern.range!=actual.range || pattern.invariants!=actual.invariants || pattern.elements.size()!=actual.elements.size() ||
        pattern.type_arguments.size()!=actual.type_arguments.size() || pattern.callable_modes!=actual.callable_modes || pattern.callable_effects!=actual.callable_effects) return false;
    // Only literal products have a source expression for each element.
    // Records store types in field order and expressions in source order.
    for (std::size_t i=0;i<pattern.elements.size();++i) {
        const Expression* child=nullptr;
        if (source && source->kind==ExprKind::Tuple && i<source->args.size())
            child=&source->args[i];
        else if (source && actual.kind==TypeKind::Record && source->kind==ExprKind::Construct &&
                 i<source->order.size() && source->order[i]<source->args.size())
            child=&source->args[source->order[i]];
        if (child) evidence->current=child;
        // Keep the mismatching element on failure.
        if (!infer_type<partial_context>(pattern.elements[i],actual.elements[i],inferred,evidence,child)) return false;
        if (child) evidence->current=source;
    }
    for (std::size_t i=0;i<pattern.type_arguments.size();++i)
        if (!infer_type<partial_context>(pattern.type_arguments[i],actual.type_arguments[i],inferred,evidence)) return false;
    return true;
}

// A primitive extension belongs to its declaring module. Keep standalone and
// interactive keys stable when a REPL cell adds its first import.
std::string member_key(const Type& target,const std::string& member,std::string_view module={}) {
    if (!module.empty() && local_extension_target(target))
        return "<method:"+module_identity(module,"@"+target.str())+"."+member+">";
    return "<method:"+target.str()+"."+member+">";
}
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
                                       std::size_t* work=nullptr,std::size_t limit=SIZE_MAX,bool contextual=false,
                                       std::string_view module={}) {
    auto key=receiver?member_key(target,member,module):associated_key(target,member);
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
        std::vector<InferenceSlot> inferred(sig.owner_parameters);
        if (contextual) {
            // The caller only needs a unique schema for backward inference.
            // Concrete dispatch will still check every owner argument.
            if (!infer_type<true>(*sig.owner_target,target,inferred)) continue;
            if (result) return {};
            result=BoundMethod{candidate,&sig,{}};
            continue;
        }
        if (!infer_type(*sig.owner_target,target,inferred)) continue;
        std::vector<Type> args;
        for (auto& arg:inferred) {
            if (!arg) fail("E_HIR","generic method owner parameter was not inferred",span);
            args.push_back(arg.take());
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
    result.length_parameters=0;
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
static std::string_view mode_keyword(ParameterMode mode) {
    switch (mode) {
    case ParameterMode::Inout:return "inout";
    case ParameterMode::Take:return "take";
    case ParameterMode::Share:return "share";
    case ParameterMode::Borrow:return "borrow";
    case ParameterMode::Value:return {};
    }
    return {};
}
// Show the first ownership mismatch only when the parameters line up.
// An empty modes vector represents an ordinary by-value signature.
std::string mode_mismatch(const Signature& expected,const Signature& actual,bool inherited=false) {
    if (expected.parameters.size()!=actual.parameters.size() || expected.names!=actual.names) return {};
    auto describe=[](ParameterMode mode) {
        return mode==ParameterMode::Value?std::string("by value"):"'"+std::string(mode_keyword(mode))+"'";
    };
    for (std::size_t i=0;i<expected.parameters.size();++i) {
        if (expected.mode(i)==actual.mode(i)) continue;
        auto name=i<expected.names.size()?"'"+expected.names[i]+"'":"#"+std::to_string(i+1);
        auto first=describe(expected.mode(i)),second=describe(actual.mode(i));
        if (inherited) return ". Parameter "+name+" has conflicting modes "+first+" and "+second;
        return ". Parameter "+name+" expects "+first+", found "+second;
    }
    return {};
}
// Type and ownership contract equality is separate from effect-bound
// subtyping. Absence on a bodyless interface means no constraint; absence
// on a concrete method requires actual inference before proof publication.
bool method_contract_compatible(Signature actual,Signature expected) {
    if (expected.effect_upper && actual.effect_upper && (*actual.effect_upper&~*expected.effect_upper)) return false;
    actual.effect_upper.reset();expected.effect_upper.reset();
    return actual==expected;
}
using MethodLoader=std::function<void(const Type&,const std::string&)>;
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
        name=specialization_name(method.key,method.owner_arguments);
        if (!demands.contains(name) && demands.size()>=limits.specializations)
            fail("E_LIMIT","effect conformance specializations exceed budget",span);
        auto [it,added]=demands.try_emplace(name,SpecializationRequest{method.key,method.owner_arguments,span});
        if (!added && (it->second.function!=method.key || it->second.arguments.values()!=method.owner_arguments))
            fail("E_HIR","inconsistent specialization identity",span);
    }
    add_effect_requirement(requirements,std::move(name),upper,span,limits);
}
// A proof owns its dependency recorder and effect sink only for one call
// site. Retain canonical identities across branches, but release the storage
// charge for each expanded type pair as soon as it leaves the queue.
struct ProofQueue {
    struct Entry { Type owner,required; std::size_t nodes; };
    std::vector<Entry> pending;
    std::set<std::string> scheduled;
    std::size_t retained{};

    void enqueue(const Type& owner,Type required,const Limits& limits,std::size_t work,const Span& span) {
        auto key=conformance_key(owner,required.str());
        if (scheduled.contains(key)) return;
        if (work>=limits.interface_checks || pending.size()>=limits.interface_checks-work)
            fail("E_LIMIT","interface conformance check budget exceeded",span);
        std::size_t nodes=0;
        measure_type(owner,1,nodes,span);
        measure_type(required,1,nodes,span);
        // Account the retained key in units of Type storage.
        auto identity=1+key.size()/sizeof(Type);
        if (retained>limits.interface_nodes || identity>limits.interface_nodes-retained ||
            nodes>limits.interface_nodes-retained-identity)
            fail("E_LIMIT","interface proof storage exceeds implementation budget",span);
        retained+=identity+nodes;
        scheduled.insert(std::move(key));
        pending.push_back({owner,std::move(required),nodes});
    }
};

// Explicit conformance is verified at declaration time; otherwise infer
// structural conformance from the complete inherited method contract.
// Every fact used by a successful proof is recorded by the caller.
template<class Consult>
void check_conformance_step(const Signatures& signatures,const Type& target,const Type& interface,
                         Limits limits,const Span& span,std::size_t& work,Consult& consult,
                         const EffectProofSink& effect_proof,ProofQueue& queue,const MethodLoader* load) {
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
        ContractArguments arguments{target,interface.type_arguments};
        auto expand=[&](const Type& schema) {
            std::size_t nodes=0; measure_substitution(schema,arguments,1,nodes,span); charge(nodes);
            return concrete_type(schema,arguments,limits,span);
        };
        auto expected=requirement->second;
        expected.constructor=false;
        expected.result=expand(expected.result);
        for (auto& p:expected.parameters) p=expand(p);
        if (load && *load) (*load)(target,method);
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
            !method_contract_compatible(owner_contract(*actual,span),expected)) {
            auto mismatch=actual?mode_mismatch(expected,*actual->signature):std::string{};
            auto reason=mismatch.empty()?"missing or incompatible method '":"incompatible method '";
            fail("E_INTERFACE","type "+target.display()+" does not satisfy '"+interface.display()+"': "+reason+method+"'"+mismatch,span);
        }
        consult(actual->key,*actual->signature);
        if (expected.effect_upper && effect_proof) effect_proof(*actual,*expected.effect_upper,span);
        for (std::size_t i=0;i<actual->signature->constraints.size();++i) {
            if (i>=actual->owner_arguments.size()) fail("E_HIR","invalid generic owner constraint",span);
            for (const auto& constraint:actual->signature->constraints[i]) {
                // Check each method and its effects even when several methods
                // require the same bound on an owner argument.
                queue.enqueue(actual->owner_arguments[i],
                    instantiate_interface(constraint,actual->owner_arguments,limits,span),limits,work,span);
            }
        }
    }
}

template<class Consult>
void require_conformance(const Signatures& signatures,const Type& target,const Type& interface,
                         Limits limits,const Span& span,std::size_t& work,Consult consult,
                         const EffectProofSink& effect_proof={},const MethodLoader* load=nullptr) {
    ProofQueue queue;
    check_conformance_step(signatures,target,interface,limits,span,work,consult,effect_proof,queue,load);
    while (!queue.pending.empty()) {
        auto entry=std::move(queue.pending.back());
        queue.pending.pop_back();
        queue.retained-=entry.nodes;
        check_conformance_step(signatures,entry.owner,entry.required,limits,span,work,consult,effect_proof,queue,load);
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
std::optional<Value> constant_chain(const Node& e,unsigned limit,Evaluate evaluate) {
    if (e.kind==ExprKind::PrefixChain) {
        if (e.args.size()!=1 || e.steps.empty()) return {};
        auto value=evaluate(e.args.front());
        for (const auto& step:e.steps) {
            if (!value) return {};
            if (step.kind==ExprKind::Pos) continue;
            if (step.kind!=ExprKind::Neg && step.kind!=ExprKind::BitNot) return {};
            const Value* args[]={&*value};
            value=numeric::evaluate(step.kind==ExprKind::Neg?Op::Neg:Op::BitNot,value->type,args,step.span,limit);
        }
        return value;
    }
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
        case ExprKind::BitAnd: op=Op::BitAnd;break;
        case ExprKind::BitOr: op=Op::BitOr;break;
        case ExprKind::BitXor: op=Op::BitXor;break;
        case ExprKind::Shl: op=Op::Shl;break;
        case ExprKind::Shr: op=Op::Shr;break;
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
std::optional<Value> range_constant(const Expr& e,unsigned limit,const compiler_stack::Guard& stack,
                                    std::size_t capacity,std::size_t depth) {
    stack.check();
    if (depth>capacity) fail("E_LIMIT","constraint constant expression is too deep",e.span);
    if (e.kind==ExprKind::Chain || e.kind==ExprKind::PrefixChain)
        return constant_chain(e,limit,[&](const Expr& child){return range_constant(child,limit,stack,capacity,depth+1);});
    if (e.kind==ExprKind::Literal && e.literal && e.literal->type.is_integer()) {
        auto result=numeric::convert_exact(*e.literal,Type::big_integer(),e.span);
        if (result.bits.getBitWidth()>limit) fail("E_LIMIT","constraint constant exceeds arbitrary Int bit budget",e.span);
        return result;
    }
    std::optional<Op> op;
    switch (e.kind) {
    case ExprKind::Power: {
        if (e.args.size()!=2) return {};
        auto base=range_constant(e.args[0],limit,stack,capacity,depth+1);
        auto exponent=range_constant(e.args[1],limit,stack,capacity,depth+1);
        if (!base || !exponent) return {};
        return constant_power(*base,*exponent,limit,e.span);
    }
    case ExprKind::Pos:
        if (e.args.size()==1) return range_constant(e.args[0],limit,stack,capacity,depth+1);
        return {};
    case ExprKind::Neg: op=Op::Neg;break;
    case ExprKind::Add: op=Op::Add;break;
    case ExprKind::Sub: op=Op::Sub;break;
    case ExprKind::Mul: op=Op::Mul;break;
    case ExprKind::FloorDiv: op=Op::FloorDiv;break;
    case ExprKind::Mod: op=Op::Mod;break;
    case ExprKind::BitNot: op=Op::BitNot;break;
    case ExprKind::BitAnd: op=Op::BitAnd;break;
    case ExprKind::BitOr: op=Op::BitOr;break;
    case ExprKind::BitXor: op=Op::BitXor;break;
    case ExprKind::Shl: op=Op::Shl;break;
    case ExprKind::Shr: op=Op::Shr;break;
    default:return {};
    }
    if (e.args.size()!=((e.kind==ExprKind::Neg || e.kind==ExprKind::BitNot)?1u:2u)) return {};
    std::vector<Value> values;
    for (const auto& child:e.args) {
        auto v=range_constant(child,limit,stack,capacity,depth+1);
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
    const auto capacity=expression_capacity(limits);
    compiler_stack::Guard stack;
    auto visit=[&](auto&& self,const Expr& expr,std::size_t depth)->void {
        stack.check();
        if (depth>capacity) fail("E_LIMIT","constraint nesting budget exceeded",expr.span);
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
        auto constant=range_constant(expr.args[left?1:0],limits.mir.bigint_bits,stack,capacity,depth+1);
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
    auto operand=[&](const Expr& e,FieldMeasure& measure)->std::optional<std::uint32_t> {
        if (e.kind!=ExprKind::Call) return field(e);
        const auto dot=e.name.rfind('.');
        if (dot==std::string::npos) return {};
        auto method=e.name.substr(dot+1);
        if (method=="byte_length") measure=FieldMeasure::ByteLength;
        else if (method=="scalar_length") measure=FieldMeasure::ScalarLength;
        else return {};
        if (!e.args.empty() || !e.specialization.empty() || !e.owner_specialization.empty())
            fail("E_ARGUMENT",method+" takes no arguments or specialization",e.span);
        auto index=field(Expr{ExprKind::Name,{},e.name.substr(0,dot),{},e.span});
        if (!index || !structure.elements[*index].is_blob() ||
            (measure==FieldMeasure::ScalarLength && !structure.elements[*index].is_text()))
            fail("E_TYPE",method+" in an invariant requires a "+
                 (measure==FieldMeasure::ScalarLength?"Text field":"Text or Bytes field"),e.span);
        return index;
    };
    auto append=[&](FieldInvariant atom,const Span& span) {
        if (result.size()>=UINT32_MAX) fail("E_LIMIT","too many structure invariant atoms",span);
        result.push_back(std::move(atom));
    };
    const auto capacity=expression_capacity(limits);
    compiler_stack::Guard stack;
    auto visit=[&](auto&& self,const Expr& e,std::size_t depth)->void {
        stack.check();
        if (depth>capacity) fail("E_LIMIT","structure invariant nesting exceeds implementation budget",e.span);
        if (e.kind==ExprKind::Chain && !e.steps.empty() && e.steps.front().kind==ExprKind::And) {
            for (const auto& term:e.args) self(self,term,depth+1);
            return;
        }
        if (e.kind==ExprKind::And && e.args.size()==2) {self(self,e.args[0],depth+1);self(self,e.args[1],depth+1);return;}
        if (e.kind==ExprKind::Literal && e.literal && e.literal->type==Type::boolean()) {
            if (e.literal->bits.isZero()) fail("E_INVARIANT","structure invariant is always false",e.span);
            return;
        }
        // A direct field.method() is parsed as a qualified call. Only this
        // intrinsic predicate is permitted here, never a user-defined method.
        const bool negate=e.kind==ExprKind::Not && e.args.size()==1;
        const auto& predicate=negate?e.args.front():e;
        constexpr std::string_view suffix=".is_empty";
        if (predicate.kind==ExprKind::Call && predicate.name.ends_with(suffix)) {
            if (!predicate.args.empty() || !predicate.specialization.empty() || !predicate.owner_specialization.empty())
                fail("E_ARGUMENT","is_empty takes no arguments or specialization",predicate.span);
            auto name=predicate.name.substr(0,predicate.name.size()-suffix.size());
            auto index=field(Expr{ExprKind::Name,{},std::move(name),{},predicate.span});
            if (!index || !structure.elements[*index].is_blob())
                fail("E_TYPE","is_empty in an invariant requires a Text or Bytes field",predicate.span);
            append({*index,{},{},negate?Relation::NonEmpty:Relation::Empty},predicate.span);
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
            fail("E_UNSUPPORTED","invariants support conjunctions of integer or Bool relations and Text or Bytes length and emptiness checks",e.span);
        auto lhs=FieldMeasure::Value,rhs_measure=FieldMeasure::Value;
        const auto a=operand(e.args[0],lhs),b=operand(e.args[1],rhs_measure);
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
        if (!a) std::swap(lhs,rhs_measure);
        const auto size=Type::natural(64);
        const auto& type=lhs==FieldMeasure::Value?structure.elements[left]:size;
        if (!type.is_integer() && type!=Type::boolean())
            fail("E_UNSUPPORTED","invariant relation currently requires an integer or Bool field",e.span);
        if (type==Type::boolean() && *relation!=Relation::Equal && *relation!=Relation::NotEqual)
            fail("E_TYPE","Bool fields support only equality relations",e.span);
        if (a && b) {
            const auto& other=rhs_measure==FieldMeasure::Value?structure.elements[*b]:size;
            if (other!=type) fail("E_TYPE","invariant operands must have the same type, found "+
                                 type.display()+" and "+other.display(),e.span);
            append({left,*b,{},*relation,lhs,rhs_measure},e.span);return;
        }
        const auto& rhs=e.args[a?1:0];
        if (type==Type::boolean()) {
            if (rhs.kind!=ExprKind::Literal || !rhs.literal || rhs.literal->type!=type)
                fail("E_TYPE","Bool invariant relation requires a Bool constant",rhs.span);
            append({left,{},rhs.literal->bits,*relation},e.span);return;
        }
        auto constant=range_constant(rhs,limits.mir.bigint_bits,stack,capacity,depth+1);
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
        auto bits=numeric::convert_exact(*constant,type,rhs.span).bits;
        if (lhs!=FieldMeasure::Value && ((*relation==Relation::Less && bits.isZero()) ||
                                           (*relation==Relation::Greater && bits.isAllOnes())))
            fail("E_INVARIANT","structure invariant is impossible for a length",e.span);
        append({left,{},std::move(bits),*relation,lhs},e.span);
    };
    for (const auto& clause:clauses) visit(visit,clause.condition,1);
    return result;
}
// Source identifiers cannot spell this key. Each initializer is a function
// in the declaration's lexical scope, including the owner's type parameters.
std::string initializer_key(const std::string& owner,const std::string& field) {
    return "<default:"+owner+"."+field+">";
}

// Keep body-sensitive packing metadata separate from the callable
// signature. Ordinary constructor calls only depend on the latter.
std::string packed_default_key(const std::string& helper) {
    return "<packed:"+helper+">";
}
void register_packed_default(Signatures& signatures,const Definition& def) {
    if (!def.name.starts_with("<default:") || def.body.size()!=1 ||
        def.body[0].kind!=StmtKind::Return || def.body[0].expressions.size()!=1 ||
        !def.preconditions.empty() || !def.postconditions.empty()) return;
    const auto& value=def.body[0].expressions[0];
    if (!value.args.empty()) return;
    Signature hint{{},Type::unit()};
    if (value.kind==ExprKind::Literal && value.literal && def.parameters.empty()) {
        hint.result=value.literal->type;
        hint.constant=value.literal;
    } else if (value.kind!=ExprKind::Name || def.parameters.size()!=1 ||
               value.name!=def.parameters.front().name || def.parameters.front().mode!=ParameterMode::Borrow)
        return;
    signatures.emplace(packed_default_key(def.name),std::move(hint));
}

std::string parameter_key(const std::string& owner,std::size_t index) {
    return "<parameter:"+std::to_string(index)+":"+owner+">";
}
// A declared struct's public fields are checked once at its definition.
// Its representation may include module-only types. Type arguments still
// appear in the caller's signature even if used only for hidden storage.
template<class Visit>
void exposed_children(const Type& type,bool declared,Visit visit) {
    if (type.kind!=TypeKind::Struct || !declared)
        for (const auto& child:type.elements) visit(child);
    for (const auto& arg:type.type_arguments) visit(arg);
}

std::string module_field_key(const std::string& owner,const std::string& field) {
    return "<module-field:"+owner+"."+field+">";
}

bool array_formula(std::string_view name) {return name.starts_with("<Array length ");}
std::string constant_label(const Constant& decl) {
    return array_formula(decl.name)?"Array length":"constant '"+display_symbol(decl.name)+"'";
}
std::string constant_key(const std::string& name) {return "<const:"+name+">";}
// Dependencies reached inside a function are only known after ordinary
// lexical resolution (a local binding may shadow a module constant).
struct RequiredDeclaration { std::string key; Span site; };
struct ConstantCalls {
    Signatures& signatures;
    const std::map<std::string,Constant>& constants;
    std::function<void(const std::string&,const Span&)> request;
    std::deque<Definition> functions;
    std::vector<const Definition*> pending;
    struct DefaultBody { Definition definition; bool normalized; };
    std::map<std::string,DefaultBody> defaults;
    PreparedProgram program;
    PreparedProgram* ready;
    const std::map<std::string,const Definition*>& bodies;
    std::map<std::string,Definition> early_methods;
    MethodLoader prepare_method;
    std::function<void(const std::string&,const Type*,const Span&)> prepare_variant;
    std::set<std::string> scheduled;
    std::vector<std::string> schemas;
    // Temporarily lend the constant environment to the same specialization
    // worklist used for runtime code. Restore it even on a dependency retry.
    ConstantCalls(Signatures& values,const std::map<std::string,Constant>& declarations,
                  PreparedProgram* prepared,const std::map<std::string,const Definition*>& definitions)
        :signatures(values),constants(declarations),ready(prepared),bodies(definitions) {
        program.signatures.swap(signatures);
        if (ready) exchange_templates();
    }
    void exchange_templates() {
        program.templates.swap(ready->templates);
        program.generic_effect_requirements.swap(ready->generic_effect_requirements);
        program.serialized_fields.swap(ready->serialized_fields);
        program.deserialized_fields.swap(ready->deserialized_fields);
    }
    // Include concrete bodies only when referenced. A module can contain
    // unrelated effectful functions or functions reading this very constant.
    void enqueue(Definition&& definition) {
        functions.push_back(std::move(definition));
        pending.push_back(&functions.back());
    }
    void include(const std::string& name) {
        if (ready) {
            auto f=bodies.find(name);
            if (f!=bodies.end() && scheduled.insert(name).second) pending.push_back(f->second);
        } else if (auto f=early_methods.find(name);f!=early_methods.end() && scheduled.insert(name).second)
            pending.push_back(&f->second);
    }
    void include(const Function& function) {
        if (!ready && early_methods.empty()) return;
        for (const auto& block:function.blocks) for (const auto& inst:block.instructions) {
            if (!inst.callee.empty()) include(inst.callee);
            for (const auto& name:inst.task_callees) include(name);
        }
        for (const auto& call:function.contract_effect_calls) include(call.function);
        for (const auto& ref:function.reference_effects) include(ref.function);
    }
    bool next(std::size_t index) {
        // An interface can promise effects on a method even if the body
        // does not invoke it. Verify the concrete method before folding.
        if (index==pending.size())
            for (const auto& [key,span]:program.effect_requirements) include(key.first);
        return index<pending.size();
    }
    ConstantCalls(const ConstantCalls&)=delete;
    ~ConstantCalls() {
        for (const auto& name:schemas) program.signatures.erase(name);
        if (ready) exchange_templates();
        for (const auto& f:functions) program.signatures.erase(f.name);
        for (const auto& [name,_]:program.templates) program.signatures.erase(name);
        program.signatures.swap(signatures);
    }
    void specialize(const Specializations& requests,const Limits& limits) {
        if (requests.empty()) return;
        program.request(requests,limits);
        for (auto& f:program.functions) enqueue(std::move(f));
        program.functions.clear();
    }
};
std::uint32_t checked_extent(const Value& value,const std::string& operation,const Span& at) {
    if (!value.type.is_integer())
        fail("E_TYPE",operation+" length must be a known compile-time integer",at);
    if (value.type.is_signed() && value.bits.isNegative())
        fail("E_ARGUMENT",operation+" length must be nonnegative",at);
    auto extent=value.bits.getLimitedValue();
    if (extent>UINT32_MAX)
        fail("E_LIMIT",operation+" length exceeds UInt32 representation",at);
    return static_cast<std::uint32_t>(extent);
}
class TypeResolver {
    TypeArgumentPool explicit_arguments_;
    std::map<std::string,const Definition*> constant_functions_;
    bool preparing_constant_=false;
    // Index spellings before types are complete. An empty alias denotes
    // ambiguity, which an expected enum type can resolve at the call site.
    struct VariantRef { std::string owner; std::uint32_t index; };
    std::map<std::string,std::optional<VariantRef>> variants_;
    std::set<std::string> variant_names_;
    PreparedProgram* prepared_constants_=nullptr;
    std::map<std::string,Constant> constants_;
    Signatures constant_values_;
    // ConstantCalls temporarily owns the signatures during initializer
    // evaluation, including early normalization of methods it calls.
    const Signatures* active_values_=nullptr;
    const TypeResolver* extent_owner_=nullptr;
    std::string extent_key(const Type& raw,const Span& at) const {
        auto key=constant_key(namespaces_ && !array_formula(raw.nominal)?
            namespaces_->lookup(raw.nominal,at):raw.nominal);
        if (!(extent_owner_?extent_owner_:this)->constants_.contains(key))
            fail("E_NAME","expected a constant for Array length, found '"+raw.nominal+"'",at);
        return key;
    }
    std::uint32_t named_extent(const Type& raw,const Span& at) {
        auto key=extent_key(raw,at);
        const auto& values=active_values_?*active_values_:constant_values_;
        if (!values.contains(key)) {
            if (preparing_constant_) throw RequiredDeclaration{key,at};
            resolve_declaration(key,at);
        }
        const auto& declarations=(extent_owner_?extent_owner_:this)->constants_;
        return checked_extent(*values.at(key).constant,"Array",
                              array_formula(raw.nominal)?declarations.at(key).span:at);
    }
    const Program& source_program_;
    void finish_constant(Constant& decl);
    // An empty entry denotes multiple direct readers. Never guess from a
    // similar name or a shared return type.
    std::map<std::string,std::string> field_readers_;
    void note_field_reader(const Type& target,const Definition& method) {
        if (!method.explicitly_public || !method.receiver || target.kind!=TypeKind::Struct ||
            method.parameters.size()!=1 || method.parameters.front().mode!=ParameterMode::Borrow ||
            !method.preconditions.empty() || method.owner_parameters!=method.generic_parameters.size() ||
            method.owner_parameters!=target.type_arguments.size() ||
            method.body.size()!=1 || method.body.front().kind!=StmtKind::Return ||
            method.body.front().expressions.size()!=1) return;
        // A family-wide suggestion must work for every specialization.
        for (std::size_t i=0;i<method.owner_parameters;++i)
            if (target.type_arguments[i].kind!=TypeKind::GenericParam || target.type_arguments[i].bits!=i ||
                !method.generic_parameters[i].constraints.empty()) return;
        const auto& value=method.body.front().expressions.front();
        if (value.kind!=ExprKind::Field || value.args.size()!=1 || value.args[0].kind!=ExprKind::Name ||
            value.args[0].name!=method.parameters.front().name) return;
        auto [entry,unique]=field_readers_.emplace(module_field_key(target.nominal,value.name),method.name);
        if (!unique) entry->second.clear();
    }
    compiler_stack::Guard stack_;
    // Keep only direct edges between declarations. Materializing a closure
    // for every alias would make a long chain of scalar aliases quadratic.
    struct TypeSource {
        std::size_t width{};
        std::vector<const TypeSource*> dependencies;
    };
    std::map<std::string,TypeSource> type_sources_; // stable addresses
    struct Expansion {
        std::size_t nodes{},direct{};
        std::vector<const TypeSource*> dependencies{};
        std::size_t scanned{},indirect{};
        std::set<const TypeSource*> counted{};

        void include(Expansion& args,const TypeSource& source) {
            direct+=args.direct;
            if (dependencies.empty()) dependencies=std::move(args.dependencies);
            else dependencies.insert(dependencies.end(),args.dependencies.begin(),args.dependencies.end());
            dependencies.push_back(&source);
        }
        void check(const Span& span) {
            constexpr std::size_t small_tree=4096, amplification=64;
            auto excessive=[&] {
                const auto source=direct+indirect;
                return nodes>source && (nodes-source>Limits{}.specialization_nodes ||
                    (nodes>small_tree && (nodes-1)/amplification>=source));
            };
            // Only walk dependencies when the explicit syntax alone cannot
            // explain the tree. Credit each declaration once, even in diamonds.
            if (!excessive()) return;
            std::vector<const TypeSource*> pending;
            while (scanned<dependencies.size() && excessive()) {
                pending.push_back(dependencies[scanned++]);
                while (!pending.empty()) {
                    auto source=pending.back();
                    pending.pop_back();
                    if (!counted.insert(source).second) continue;
                    indirect+=source->width;
                    pending.insert(pending.end(),source->dependencies.begin(),source->dependencies.end());
                }
            }
            if (excessive()) fail("E_LIMIT","excessive by-value type expansion",span);
        }
    };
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
    // Unchanged inheritance shares the immutable method schema. Each
    // interface owns its effect promise, including intersections at joins.
    struct Contract {
        std::shared_ptr<const Signature> schema;
        Span span;
        std::optional<EffectMask> upper;
        const InterfaceRef* via{}; // direct parent in the current declaration
        Signature signature() const {
            auto result=*schema;
            result.effect_upper=upper;
            return result;
        }
    };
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
        auto found=symbols_.find(type.nominal);
        if (found!=symbols_.end() && !found->second->exported)
            fail("E_VISIBILITY","public declaration exposes nonpublic type '"+type.nominal+"'",at,
                 {{"nonpublic declaration",found->second->span}});
        exposed_children(type,found!=symbols_.end(),[&](const Type& child){exposed_type(child,at);});
    }
    void exposed_signature(const Definition& def) const {
        exposed_type(def.result,def.span);
        for (const auto& parameter:def.parameters) exposed_type(parameter.type,parameter.span);
        for (const auto& generic:def.generic_parameters)
            for (const auto& constraint:generic.constraints) exposed_type(interface_type(constraint),constraint.span);
    }
    std::size_t interface_nodes_{};
    const Type* self_{};
    // Transparent aliases of an already checked concrete declaration share
    // its immutable shape. The table owns the shapes for this resolver only.
    std::map<std::string,std::shared_ptr<const Type>> resolved_;
    std::size_t type_arity(const std::string& name,const Type& shape) const {
        if (auto alias=aliases_.find(name);alias!=aliases_.end())
            return alias->second->generic_parameters.size();
        return shape.type_arguments.size();
    }
    using Parameters=std::map<std::string,unsigned>;
    // Contract expressions see the fields of the current structure (or
    // contextual value) before module names. Qualified imports retain the
    // same visibility rules as in ordinary expressions.
    template<class Node,class Use>
    void contract_names(Node& root,const StructureDefinition* owner,Use use) const {
        if (constants_.empty()) return;
        std::vector<Node*> todo{&root};
        while (!todo.empty()) {
            auto& e=*todo.back();
            todo.pop_back();
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Field) {
                if (!e.specialization.empty() || !e.owner_specialization.empty()) continue;
                auto path=e.name;
                if (e.kind==ExprKind::Field) {
                    if (e.args.size()!=1 || e.args[0].kind!=ExprKind::Name || !e.args[0].specialization.empty()) continue;
                    path=e.args[0].name+"."+path;
                } else if (owner?std::ranges::any_of(owner->fields,[&](const auto& f){return f.name==path;}):path=="value")
                    continue;
                auto key=constant_key(namespaces_?namespaces_->lookup(path,e.span):path);
                if (constants_.contains(key)) use(e,key);
                continue;
            }
            for (auto& child:e.args) todo.push_back(&child);
        }
    }
    void bind_contract(Expr& root,const StructureDefinition* owner) const {
        contract_names(root,owner,[&](Expr& e,const std::string& key) {
            const auto& value=*constant_values_.at(key).constant;
            if (!value.type.is_integer() && value.type!=Type::boolean())
                fail("E_TYPE","contract constant must be an integer or Bool, found "+value.type.display(),e.span);
            e=Expr{ExprKind::Literal,{},{},value,e.span};
        });
    }
    struct DeclarationVisit { std::string name; const Span* at; bool finish; };
    bool constant_callable(const std::string& name) const {
        return name=="array.fill" || constant_functions_.contains(name) || declarations_.contains(name) ||
            (aliases_.contains(name) && aliases_.at(name)->distinct);
    }
    void constant_dependencies(Constant& constant,std::vector<DeclarationVisit>& pending,auto& references) {
        const auto& origin=constant.span;
        if (constant.annotation) references(*constant.annotation,origin);
        // Block-local patterns and bindings shadow constants. Discover
        // dependencies through ordinary lexical resolution in that case.
        if (constant.block) return;
        std::vector<Expr*> expressions{&constant.initializer};
        while (!expressions.empty()) {
            auto& e=*expressions.back();
            expressions.pop_back();
            if (e.target) references(*e.target,e.span);
            // Lambda parameters, like pattern captures, create a lexical scope.
            if (e.kind==ExprKind::Lambda) continue;
            if (e.kind==ExprKind::MemberCall || e.kind==ExprKind::Call) {
                const auto name=e.kind==ExprKind::Call && namespaces_?namespaces_->lookup(e.name,e.module_member_span()):e.name;
                const auto dot=name.find('.');
                const auto root=name.substr(0,dot);
                const auto receiver=constant_key(root);
                if (e.kind==ExprKind::MemberCall || constant_callable(name) || variant_names_.contains(name) ||
                    (dot!=std::string::npos && (constants_.contains(receiver) || declarations_.contains(root) || aliases_.contains(root) || enums_.contains(root) ||
                     root=="Int" || root=="Bool" || root=="Unit"))) {
                    if (e.kind==ExprKind::Call && constants_.contains(receiver))
                        pending.push_back({receiver,&e.span,false});
                    for (const auto& t:e.specialization) references(t,e.span);
                    for (const auto& t:e.owner_specialization) references(t,e.span);
                    for (const auto& p:e.lambda_parameters) if (p.annotation) references(*p.annotation,p.span);
                    for (auto& arg:e.args) expressions.push_back(&arg);
                    continue;
                }
            }
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Field) {
                const bool function=e.kind==ExprKind::Name && constant_functions_.contains(
                    namespaces_?namespaces_->lookup(e.name,e.span):e.name);
                if (function || (variant_names_.contains(e.name) &&
                    (e.kind==ExprKind::Field || !constants_.contains(constant_key(e.name))))) {
                    for (const auto& t:e.specialization) references(t,e.span);
                    continue;
                }
            }
            if (!e.specialization.empty() || !e.owner_specialization.empty())
                fail("E_CONST","constants cannot be specialized",e.span);
            if (e.kind==ExprKind::Call)
                fail("E_CONST","expected a constant expression or a call to a pure function",e.span);
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Field) {
                auto path=e.name;
                if (e.kind==ExprKind::Field) {
                    if (e.args.size()!=1) fail("E_CONST","expected a field receiver",e.span);
                    if (e.args[0].kind!=ExprKind::Name || !e.args[0].specialization.empty()) {
                        expressions.push_back(&e.args[0]);
                        continue;
                    }
                    path=e.args[0].name+"."+path;
                }
                auto name=namespaces_?namespaces_->lookup(path,e.span):path;
                // In module.Enum.Variant(payload) the parser passes
                // module.Enum as the receiver of a member call.
                if (enums_.contains(name) || constant_functions_.contains(name)) continue;
                auto key=constant_key(name);
                if (!constants_.contains(key) && e.kind==ExprKind::Field) {
                    expressions.push_back(&e.args[0]);
                    continue;
                }
                if (!constants_.contains(key)) fail("E_CONST","expected a constant, found '"+path+"'",e.span);
                pending.push_back({std::move(key),&e.span,false});
                continue;
            }
            switch (e.kind) {
            // Visit the source and stage just like a nested call. The
            // pipeline marker is a placeholder, never a dependency on "it".
            case ExprKind::Pipe: case ExprKind::PipeInput:
            case ExprKind::Tuple: case ExprKind::Record: case ExprKind::Array: case ExprKind::List:
            case ExprKind::MemberCall: case ExprKind::Project: case ExprKind::Slice:
            case ExprKind::Literal: case ExprKind::FloatLiteral: case ExprKind::Chain: case ExprKind::PrefixChain:
            case ExprKind::Add: case ExprKind::Sub: case ExprKind::Mul: case ExprKind::Power:
            case ExprKind::FloatDiv: case ExprKind::FloorDiv: case ExprKind::Mod:
            case ExprKind::BitAnd: case ExprKind::BitOr: case ExprKind::BitXor:
            case ExprKind::Shl: case ExprKind::Shr: case ExprKind::BitNot:
            case ExprKind::Equal: case ExprKind::NotEqual: case ExprKind::Less:
            case ExprKind::LessEqual: case ExprKind::Greater: case ExprKind::GreaterEqual:
            case ExprKind::Not: case ExprKind::And: case ExprKind::Or:
            case ExprKind::Neg: case ExprKind::Pos: case ExprKind::Cast: case ExprKind::TextJoin:
                break;
            case ExprKind::Propagate:
                fail("E_CONST","'?' cannot return from a constant initializer; handle the value with match or keep the Option or Result",e.span);
            default: fail("E_CONST","expected a constant expression or a call to a pure function",e.span);
            }
            for (auto& arg:e.args) expressions.push_back(&arg);
        }
    }
    // One iterative dependency walk covers types, constants, and edges
    // between them (constant annotations, casts, invariants and where).
    void resolve_declaration(const std::string& root,const Span& site) {
        if (resolved_.contains(root) || constant_values_.contains(root)) return;
        std::vector<DeclarationVisit> pending{{root,&site,false}};
        std::deque<Span> deferred_sites;
        std::map<std::string,std::size_t> active;
        struct ActiveDeclaration { std::string key; const Span* origin; const Span* use; };
        std::vector<ActiveDeclaration> path;
        std::vector<const Type*> todo;
        while (!pending.empty()) {
            auto visit=std::move(pending.back());
            pending.pop_back();
            const auto& name=visit.name;
            if (resolved_.contains(name) || constant_values_.contains(name)) continue;
            const StructureDefinition* decl=nullptr;
            const EnumDefinition* enumeration=nullptr;
            const AliasDefinition* alias=nullptr;
            Constant* constant=nullptr;
            if (auto i=declarations_.find(name);i!=declarations_.end()) decl=i->second;
            else if (auto i=enums_.find(name);i!=enums_.end()) enumeration=i->second;
            else if (auto i=aliases_.find(name);i!=aliases_.end()) alias=i->second;
            else if (auto i=constants_.find(name);i!=constants_.end()) constant=&i->second;
            else fail("E_NAME","unknown type '"+name+"'",*visit.at);
            const auto& origin=constant?constant->span:decl?decl->span:enumeration?enumeration->span:alias->span;
            const auto* generics=constant?nullptr:decl?&decl->generic_parameters:
                enumeration?&enumeration->generic_parameters:&alias->generic_parameters;
            if (visit.finish) {
                if (constant) {
                    try {
                        preparing_constant_=true;
                        finish_constant(*constant);
                        preparing_constant_=false;
                    } catch (RequiredDeclaration& needed) {
                        preparing_constant_=false;
                        deferred_sites.push_back(std::move(needed.site));
                        pending.push_back(std::move(visit));
                        pending.push_back({std::move(needed.key),&deferred_sites.back(),false});
                        continue;
                    } catch (const Diagnostic& failure) {
                        preparing_constant_=false;
                        if (path.size()==1) throw;
                        auto related=failure.related;
                        // These are static dependencies, not suspended calls.
                        // Preserve the outermost use even on very long paths.
                        for (std::size_t i=path.size()-1;i;i--) {
                            const bool skip=path.size()-i==detail::CallTrace::limit && i>1;
                            if (skip) i=1;
                            const auto& key=path[i-1].key;
                            auto parent=constants_.find(key);
                            auto description=parent==constants_.end()?"type '"+display_symbol(key)+"'":
                                constant_label(parent->second);
                            related.push_back({"required by "+description+(skip?" (intermediate dependencies omitted)":""),
                                               *path[i].use,RelatedSpan::Kind::ConstantDependency});
                        }
                        throw Diagnostic(failure.code,failure.what(),failure.span,std::move(related));
                    }
                } else finish_nominal(name,origin,*generics,decl,enumeration,alias);
                active.erase(name);
                path.pop_back();
                continue;
            }
            if (auto [cycle,added]=active.emplace(name,path.size());!added) {
                std::vector<RelatedSpan> sites;
                bool has_constant=false;
                for (auto i=cycle->second;i<path.size();++i) {
                    const auto& [key,at,use]=path[i];
                    auto entry=constants_.find(key);
                    if (entry!=constants_.end()) {
                        has_constant=true;
                        sites.push_back({array_formula(entry->second.name)?"Array length computed here":
                            "constant '"+entry->second.name+"' declared here",*at});
                    } else sites.push_back({"type '"+key+"' declared here",*at});
                }
                if (constant && array_formula(constant->name))
                    fail("E_CONST_CYCLE","cyclic dependency in Array length",*visit.at,std::move(sites));
                if (has_constant) fail("E_CONST_CYCLE","cyclic constant initializer involving '"+
                    (constant?constant->name:name)+"'",*visit.at,std::move(sites));
                fail("E_TYPE","recursive by-value nominal type '"+name+"' has no finite representation",*visit.at,
                     {{"type declared here",origin}});
            }
            path.push_back({name,&origin,visit.at});
            pending.push_back({name,visit.at,true});
            std::set<std::string_view> parameters;
            if (generics) for (const auto& param:*generics) parameters.insert(param.name);
            auto references=[&](const Type& raw,const Span& at) {
                todo.push_back(&raw);
                while (!todo.empty()) {
                    auto& t=*todo.back();
                    todo.pop_back();
                    if (t.is_array() && !t.nominal.empty())
                        pending.push_back({extent_key(t,at),&at,false});
                    if (t.kind==TypeKind::Named) {
                        if (parameters.contains(t.nominal) || t.nominal.empty()) continue;
                        auto identity=namespaces_?namespaces_->lookup(t.nominal,at):t.nominal;
                        if (!resolved_.contains(identity)) pending.push_back({std::move(identity),&at,false});
                    }
                    for (const auto& child:t.elements) todo.push_back(&child);
                    for (const auto& arg:t.type_arguments) todo.push_back(&arg);
                }
            };
            if (constant) {
                constant_dependencies(*constant,pending,references);
                continue;
            }
            auto dependency=[&](const Expr& e,const std::string& key){pending.push_back({key,&e.span,false});};
            if (alias && alias->constraint) contract_names(*alias->constraint,nullptr,dependency);
            if (decl) for (const auto& clause:decl->invariants) contract_names(clause.condition,decl,dependency);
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
        if (alias && !alias->distinct && !alias->constraint && generics.empty()) {
            const auto& raw=alias->underlying;
            if (raw.kind==TypeKind::Named && !raw.nominal.empty() && raw==Type::named(raw.nominal)) {
                auto target=namespaces_?namespaces_->lookup(raw.nominal,origin):raw.nominal;
                auto it=resolved_.find(target);
                if (it!=resolved_.end() && !type_arity(target,*it->second)) {
                    if (exported(name)) exposed_type(*it->second,origin);
                    resolved_.emplace(name,it->second);
                    type_sources_[name]={2,{&type_sources_.at(target)}};
                    return;
                }
            }
        }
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
                    auto constraint=*definition.constraint;
                    bind_contract(constraint,nullptr);
                    bounds=interval(base,constraint,limits_,definition.constraint_span);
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
            auto clauses=decl->invariants;
            for (auto& clause:clauses) bind_contract(clause.condition,decl);
            shape.invariants=field_invariants(shape,clauses,limits_);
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
        if (exported(name)) {
            if (decl) {
                for (std::size_t i=0;i<decl->fields.size();++i)
                    if (!decl->fields[i].module_only) exposed_type(shape.elements[i],decl->fields[i].span);
            } else exposed_type(shape,origin);
        }
        // Validate even unused templates using a finite representative
        // substitution; actual specializations are individually checked.
        if (generics.empty()) check_type(shape,limits_,origin);
        else (void)concrete_type(shape,std::vector<Type>(generics.size(),Type::unit()),limits_,origin,true);
        type_sources_[name]={expansion.direct,std::move(expansion.dependencies)};
        resolved_.emplace(name,std::make_shared<const Type>(std::move(shape)));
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
            if (params.contains("<length:"+raw.nominal+">"))
                fail("E_TYPE","Array length '"+raw.nominal+"' cannot be used as a type",span);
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
            if (found==resolved_.end() && preparing_constant_ &&
                (declarations_.contains(identity) || aliases_.contains(identity) || enums_.contains(identity)))
                throw RequiredDeclaration{identity,span};
            if (found==resolved_.end()) fail("E_NAME","unknown type '"+identity+"'",span);
            const auto& shape=*found->second;
            const auto arity=type_arity(identity,shape);
            if (args.size()!=arity)
                fail("E_TYPE","type "+raw.nominal+" expects "+std::to_string(arity)+" generic arguments",span);
            expansion.include(arguments,type_sources_[identity]);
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
        if (raw.is_array() && !raw.nominal.empty()) {
            if (auto slot=params.find("<length:"+raw.nominal+">");slot!=params.end()) {
                out.type_arguments.push_back(Type::generic_parameter(slot->second));
            } else {
                out.extent=named_extent(raw,span);
                out.nominal.clear();
            }
        }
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
    // Only whole explicit argument lists start with a fresh Expansion for
    // each type. Never memoize a subtree of a larger expansion: that would
    // lose its contribution to the parent's amplification check.
    struct ArgumentResolution { TypeArguments key,checked; };
    using ArgumentIndex=std::unordered_multimap<std::size_t,ArgumentResolution>;
    using ArgumentScopes=std::map<Parameters,ArgumentIndex>;
    ArgumentScopes global_arguments_,method_arguments_;
    // Canonicalize only the spelling of named references. Look up every
    // occurrence in its own file (including the REPL cell's import prefix).
    // Keep the remaining syntax intact, including phantom type arguments.
    std::optional<std::size_t> argument_key(TypeArguments& key,const Span& at,const Parameters& params) {
        std::size_t hash=key.size();
        struct Visit { const Type* type; std::size_t depth; };
        llvm::SmallVector<Visit,16> pending;
        llvm::SmallVector<std::string,4> names;
        for (const auto& t:key) pending.push_back({&t,1});
        while (!pending.empty()) {
            auto [node,depth]=pending.pop_back_val();
            if (depth>Limits{}.nesting && depth>compiler_stack::type_capacity()) return {};
            const auto& t=*node;
            hash=hash*31+static_cast<unsigned>(t.kind);
            hash=hash*31+t.bits;
            hash=hash*31+t.extent;
            // A length spelling may refer to different constants in different files.
            if (t.is_array() && !t.nominal.empty()) return {};
            if (namespaces_ && t.kind==TypeKind::Named) {
                if (t.nominal.empty()) return {};
                const bool local=(self_ && t.nominal=="Self") || params.contains(t.nominal);
                auto& name=names.emplace_back(local?t.nominal:namespaces_->lookup(t.nominal,at));
                // An imported declaration may have the same identity as a
                // local parameter. Distinguish the two even in synthetic HIR.
                name.insert(0,1,local?'P':'D');
                hash=hash*31+std::hash<std::string>{}(name);
            } else hash=hash*31+std::hash<std::string>{}(t.nominal);
            for (const auto& name:t.fields) hash=hash*31+std::hash<std::string>{}(name);
            for (const auto& child:t.elements) pending.push_back({&child,depth+1});
            for (const auto& child:t.type_arguments) pending.push_back({&child,depth+1});
        }
        if (!names.empty()) {
            auto canonical=key.values();
            llvm::SmallVector<Type*,16> nodes;
            for (auto& t:canonical) nodes.push_back(&t);
            auto next=names.begin();
            while (!nodes.empty()) {
                auto* t=nodes.pop_back_val();
                if (t->kind==TypeKind::Named) t->nominal=std::move(*next++);
                for (auto& child:t->elements) nodes.push_back(&child);
                for (auto& child:t->type_arguments) nodes.push_back(&child);
            }
            key=std::move(canonical);
        }
        return hash;
    }
    void resolve_arguments(TypeArguments& args,const Span& at,const Parameters& params) {
        if (args.empty()) return;
        auto resolve=[&](const Type& arg){ return type(arg,at,params); };
        if (preparing_constant_) {
            explicit_arguments_.rewrite(args,resolve);
            return;
        }
        auto key=args;
        std::optional<std::size_t> hash;
        try {
            hash=argument_key(key,at,params);
        } catch (const Diagnostic&) {
            // A later import error must not mask an earlier invalid type.
            // Let normal resolution diagnose the first error in source order.
        }
        if (!hash) {
            explicit_arguments_.rewrite(args,resolve);
            return;
        }
        auto& scopes=self_?method_arguments_:global_arguments_;
        auto& index=scopes[params];
        auto [first,last]=index.equal_range(*hash);
        for (auto it=first;it!=last;++it) {
            if (it->second.key==key) {
                args=it->second.checked;
                return;
            }
        }
        explicit_arguments_.rewrite(args,resolve);
        index.emplace(*hash,ArgumentResolution{std::move(key),args});
    }
    const std::size_t expression_capacity_=expression_capacity(limits_);
    void expression(Expr& e,std::size_t nesting,const Parameters& params) {
        stack_.check();
        if (nesting>expression_capacity_) fail("E_LIMIT","HIR nesting budget exceeded",e.span);
        if (e.target) e.target=type(*e.target,e.span,params);
        // Carry the owner through the same bounded substitution as casts.
        // T is a type parameter, not a module or a concrete constructor.
        else if (e.kind==ExprKind::Call && !params.empty() && !e.args.empty() &&
                 e.args.front().argument_mode==ParameterMode::Take) {
            auto dot=e.name.find('.');
            if (dot!=std::string::npos && dot==e.name.rfind('.')) {
                auto root=e.name.substr(0,dot);
                if (params.contains(root)) {
                    if (!e.owner_specialization.empty())
                        fail("E_TYPE","a type parameter is not a type constructor",e.span);
                    e.target=type(Type::named(root,{}),e.span,params);
                }
            }
        }
        for (auto& p:e.lambda_parameters) if (p.annotation) p.annotation=type(*p.annotation,p.span,params);
        // BinaryHeader field widths become literals after constant resolution.
        // No temporary array is materialized to query its length.
        if (e.kind==ExprKind::ArrayLength && e.target && e.args.empty()) {
            if (!e.target->is_array()) fail("E_HIR","expected fixed array field",e.span);
            auto count=Value::integer(Type::natural(64),llvm::APInt(64,e.target->extent));
            e=Expr{ExprKind::Literal,{},{},std::move(count),e.span};
        }
        resolve_arguments(e.specialization,e.span,params);
        resolve_arguments(e.owner_specialization,e.span,params);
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
            for (const auto& p:e.lambda_parameters) if (p.annotation) charge(*p.annotation);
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
        stack_.check();
        active_interfaces_.push_back(ref.name);
        if (decl.methods.empty()) fail("E_INTERFACE","interface requires at least one method signature",decl.span);
        InterfaceShape result;
        auto merge=[&](const std::string& name,Contract contract) {
            interface_tick(contract.span);
            auto [entry,added]=result.methods.try_emplace(name,std::move(contract));
            if (added) return true;
            auto& prior=entry->second;
            if (prior.schema!=contract.schema && *prior.schema!=*contract.schema) {
                auto message="conflicting inherited contracts for method '"+name+"'"+
                    mode_mismatch(*prior.schema,*contract.schema,true);
                if (prior.span==contract.span && prior.via && contract.via)
                    fail("E_INTERFACE",message,contract.via->span,
                         {{"other inheritance path",prior.via->span},{"shared method declared here",contract.span}});
                fail("E_INTERFACE",message,contract.span,{{"other contract",prior.span}});
            }
            if (contract.upper)
                prior.upper=prior.upper?static_cast<EffectMask>(*prior.upper&*contract.upper):*contract.upper;
            return false;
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
        auto ancestor=[&](Type ref,const Span& span)->const Type& {
            interface_tick(span);
            auto key=ref.str();
            if (auto old=result.ancestors.find(key);old!=result.ancestors.end()) return old->second;
            // Account type arguments before retaining inherited identities.
            Signature shape{{},ref};
            interface_charge(shape,span);
            return result.ancestors.emplace(std::move(key),std::move(ref)).first->second;
        };
        // At most one entry per retained method in this child. Argument
        // vectors live in the stable ancestor map. Self is always slot 0.
        struct Instantiation {
            const std::vector<Type>* arguments;
            std::shared_ptr<const Signature> schema;
        };
        std::unordered_map<const Signature*,Instantiation> instantiated;
        for (const auto& raw_parent:decl.parents) {
            auto parent=normalize_ref(raw_parent,params);
            auto ref=interface_type(parent);
            if (exported(decl.name)) exposed_type(ref,parent.span);
            auto [old,added]=parents.emplace(ref.str(),parent.span);
            if (!added) fail("E_INTERFACE","duplicate parent interface '"+ref.display()+"'",parent.span,{{"first parent",old->second}});
            const auto& shape=interface_shape(parent);
            std::vector<Type> substitutions{Type::generic_parameter(0)};
            substitutions.insert(substitutions.end(),parent.arguments.begin(),parent.arguments.end());
            const auto& arguments=ancestor(std::move(ref),parent.span).type_arguments;
            for (const auto& [key,base]:shape.ancestors) {
                (void)key;
                std::size_t nodes=0;
                ancestor(substitute(base,substitutions,1,nodes,parent.span),parent.span);
            }
            bool identity=true;
            for (std::size_t i=0;i<substitutions.size();++i)
                if (substitutions[i]!=Type::generic_parameter(i)) { identity=false; break; }
            for (const auto& [name,contract]:shape.methods) {
                if (identity) {
                    if (merge(name,{contract.schema,contract.span,contract.upper,&raw_parent})) {
                        // Only the entry is new. The parent owns the schema.
                        if (interface_nodes_>=limits_.interface_nodes)
                            fail("E_LIMIT","interface contract storage/expansion exceeds implementation budget",contract.span);
                        ++interface_nodes_;
                    }
                    continue;
                }
                if (auto old=instantiated.find(contract.schema.get());
                    old!=instantiated.end() && *old->second.arguments==parent.arguments) {
                    merge(name,{old->second.schema,contract.span,contract.upper,&raw_parent});
                    continue;
                }
                // Preflight even a temporary substitution. Keep its charge
                // only when this interface actually retains the result.
                const auto before=interface_nodes_;
                interface_charge(*contract.schema,contract.span,&substitutions);
                auto schema=std::make_shared<const Signature>(
                    substitute_contract(*contract.schema,substitutions,contract.span));
                if (!merge(name,{schema,contract.span,contract.upper,&raw_parent})) interface_nodes_=before;
                else if (arguments==parent.arguments)
                    instantiated.emplace(contract.schema.get(),Instantiation{&arguments,std::move(schema)});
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
            const auto before=interface_nodes_;
            interface_charge(sig,method.span);
            if (!merge(method.name,{std::make_shared<const Signature>(std::move(sig)),method.span,method.effect_upper}))
                interface_nodes_=before;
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
            const auto key=generic.array_length?"<length:"+generic.name+">":generic.name;
            params.emplace(key,static_cast<unsigned>(params.size()));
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
                 MethodFamilies& families,std::set<std::string>& exported_inference,
                 const Type* needed=nullptr,std::string_view member={}) {
        struct Member { Type target; Span span; };
        std::map<std::string,std::vector<Member>> members;
        std::map<std::string,Span> impls;
        std::vector<const MethodGroup*> groups;
        for (const auto& group:core_iteration_program().method_groups) groups.push_back(&group);
        for (const auto& group:core_methods_program().method_groups) groups.push_back(&group);
        for (const auto& group:program.method_groups) groups.push_back(&group);
        for (const auto* group_ptr:groups) {
            const auto& group=*group_ptr;
            if (needed) {
                if (std::ranges::none_of(group.methods,[&](const auto& m){return m.name==member;})) continue;
                if (group.target.kind==TypeKind::Named) {
                    auto name=namespaces_?namespaces_->lookup(group.target.nominal,group.span):group.target.nominal;
                    if (name!=needed->nominal && (!aliases_.contains(name) || aliases_.at(name)->distinct)) continue;
                }
            }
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
            if (needed && (nominal_family(target)?target.nominal!=needed->nominal:target!=*needed)) continue;
            std::string_view extension_module;
            if (namespaces_) if (const auto* scope=namespaces_->file(group.span.file)) {
                if (local_extension_target(target) && !group.interface) extension_module=scope->module;
                else {
                    auto prefix=scope->module.empty()?std::string{}:module_identity(scope->module,"");
                    if (!nominal_family(target) || !target.nominal.starts_with(prefix) ||
                        target.nominal.find("::",prefix.size())!=std::string::npos)
                        fail("E_MODULE","method groups in a module must target a nominal type declared in that module",group.span);
                }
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
            method_arguments_.clear(); // Self now denotes this implementation's target.
            self_=&target;
            auto owner_generics=group.generic_parameters;
            for (auto& generic:owner_generics)
                for (auto& constraint:generic.constraints) constraint=normalize_ref(constraint,parameters);
            const InterfaceShape* contract=nullptr;
            std::vector<Type> contract_arguments;
            if (group.interface) {
                auto ref=normalize_ref(*group.interface,parameters);
                // An early contract may be the first reference to this
                // interface. Its Self is abstract, independent of the impl.
                self_=nullptr;
                contract=&interface_shape(ref);
                self_=&target;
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
                if (needed && method.name!=member) continue;
                if (method.entry_attribute || method.implicit_script) fail("E_ENTRY","entry cannot decorate a method",method.entry_attribute.value_or(method.span));
                const auto name=method.name;
                auto family=nominal_family(target)?family_method_key(target,name):member_key(target,name,extension_module);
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
                    if (required.upper) {
                        auto bound=*required.upper;
                        if (method.effect_upper && (*method.effect_upper&~bound))
                            fail("E_INTERFACE","method '"+name+"' declares a broader effect bound than its interface",method.effect_span,
                                {{"required method",required.span}});
                        if (!method.effect_upper) {method.effect_upper=bound;method.effect_span=required.span;}
                    }
                }
                method.receiver=receiver(method);
                if (!extension_module.empty() && (!method.receiver || method.explicitly_public))
                    fail("E_MODULE","a local "+target.display()+" extension requires a non-public receiver method",method.span);
                if (method.receiver && target.is_fixed_number() && (name=="to_le_bytes" || name=="to_be_bytes"))
                    fail("E_INTERFACE","core numeric byte conversion cannot be overridden",method.span);
                if (method.receiver && target.is_integer() && name=="try_as")
                    fail("E_INTERFACE","integer try_as is a core exact-conversion method and cannot be overridden",method.span);
                if (method.receiver && target.is_blob() &&
                    (name=="byte_length" || name=="join" || name=="get" || name=="try_slice" ||
                     (target.is_text() && (name=="scalar_length" || name=="ascii_lower" || name=="eq_ignore_ascii_case" || name=="trim_byte_range" || name=="next_field_byte_range" || name=="prev_field_byte_range" || name=="encode_utf8" || name=="parse_int" || name=="parse_float")) ||
                     (!target.is_text() && (name=="decode_utf8" || name=="count_byte" || name=="find" || name=="find_any" || name=="skip_any" || name=="to_array" || name=="read_le" || name=="read_be" || name=="read_le_at" || name=="read_be_at"))))
                    fail("E_INTERFACE","core Text/Bytes operation cannot be overridden",method.span);
                if (method.receiver && target.is_shared() && name=="get")
                    fail("E_INTERFACE","core Shared.get cannot be overridden",method.span);
                if (method.receiver && target.is_collection() && (name=="get" || name=="length" || name=="try_slice" || (target.is_list() && (name=="append" || name=="insert" || name=="remove_at" || name=="to_array")) ||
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
                    const auto& schema=required.schema->result;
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
                note_field_reader(target,method);
                method.name=method.receiver?member_key(target,name,extension_module):associated_key(target,name);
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
    void method_metadata(Signatures& signatures,MethodFamilies& families) {
        for (auto& [key,members]:families) {
            std::sort(members.begin(),members.end());
            signatures.emplace(key,Signature{{},Type::unit(),std::move(members),true});
        }
        for (const auto& [name,shape]:interface_shapes_) {
            if (signatures.contains(interface_key(name))) continue;
            Signature declaration{{},Type::unit(),{},true};
            declaration.type_parameters=names(interfaces_.at(name)->generic_parameters);
            for (const auto& [member,contract]:shape.methods) {
                declaration.names.push_back(member);
                interface_charge(*contract.schema,contract.span);
                auto metadata=contract.signature();
                metadata.constructor=true; // contract metadata is not callable
                signatures.emplace(contract_key(name,member),std::move(metadata));
            }
            signatures.emplace(interface_key(name),std::move(declaration));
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
                interface_charge(*contract.schema,contract.span,&substitutions);
                auto expected=substitute_contract(*contract.schema,substitutions,contract.span);
                expected.effect_upper=contract.upper;
                auto actual=find_method(signatures,impl.target,name,impl.span,[](const auto&,const auto&){},expected.receiver,&proof_work,limits_.interface_checks);
                if (!actual)
                    fail("E_INTERFACE","implementation of '"+interface_type(impl.interface).display()+"' for "+impl.target.display()+" is missing method '"+name+"'",impl.span,{{"required method",contract.span}});
                if (actual->signature->type_parameters.size()!=actual->owner_arguments.size() ||
                    !method_contract_compatible(owner_contract(*actual,contract.span),expected))
                    fail("E_INTERFACE","method '"+name+"' does not match interface '"+interface_type(impl.interface).display()+"' for "+impl.target.display()+
                         mode_mismatch(expected,*actual->signature),impl.span,{{"required method",contract.span}});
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
                            require_conformance(signatures,target,required,limits_,impl.span,proof_work,[](const auto&,const auto&){},effect_proof);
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
            {"IntegerParseError",{{"InvalidSyntax",{},core},{"OutOfRange",{},core},{"TooLong",{},core}},core,{}},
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
    explicit TypeResolver(const Program& program,Limits limits,PublicApi* api=nullptr):source_program_(program),api_(api),limits_(limits),namespaces_(program.namespaces.get()) {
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
            if (current==resolved_.end() || current->second->type_arguments.size()!=type.type_arguments.size() ||
                concrete_type(*current->second,type.type_arguments,limits_,binding.span)!=type)
                fail("E_REPL_RELOAD","incompatible type '"+type.nominal+"' in retained binding '"+binding.name+
                     "'; restore its definition or use :drop "+binding.name+" before :reload",binding.span);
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
        for (const auto& decl:program.constants) if (api.exports.contains(decl.name)) {
            auto& item=api.items[decl.name];
            item.kind="constant";
            item.signature=ready.signatures.at(constant_key(decl.name));
        }
        auto nominal_item=[&](const auto& declaration,std::string kind)->PublicApi::Item& {
            auto& item=api.items[declaration.name];
            item.kind=std::move(kind);
            item.signature.result=*resolved_.at(declaration.name);
            item.signature.type_parameters=names(declaration.generic_parameters);
            return item;
        };
        for (const auto& decl:program.structures) if (api.exports.contains(decl.name)) {
            auto& item=nominal_item(decl,"struct");
            if (decl.noncopyable) item.attributes.push_back("noncopyable");
            if (decl.resource) item.attributes.push_back("resource");
            item.attributes.insert(item.attributes.end(),decl.binary_layout.begin(),decl.binary_layout.end());
            if (decl.serialize) item.attributes.push_back("serialize");
            if (decl.deserialize) item.attributes.push_back(decl.strict_deserialize?"strict_deserialize":"deserialize");
            for (const auto& field:decl.fields) {
                if (field.module_only) item.module_fields.insert(field.name);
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
                api.items[decl.name+"."+name]={"requirement",contract.signature()};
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
            if (depth>expression_capacity_) fail("E_LIMIT","default expression nesting budget exceeded",e.span);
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
                for (const auto& p:e.lambda_parameters) shadowed.push_back(p.name);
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
    // Retain a single owner schema for checked construction. Do not
    // eagerly expand Result[Owner, ConstructionError] for unused types.
    void constructors(Signatures& signatures,const auto& decl,const Type& t,std::vector<std::string> labels) {
        auto owner=decl.name;
        Signature normal{t.elements,t,std::move(labels),true};
        if (!decl.generic_parameters.empty()) {
            owner="<type:"+decl.name+">";
            signatures.emplace(owner,Signature{{},t,{},true,{}, {},names(decl.generic_parameters)});
            normal=Signature{{},Type::unit(),{},true,{},owner};
        }
        Signature checked{{},Type::unit(),{},true,{},owner};
        checked.fallible_constructor=true;
        if (!signatures.emplace(decl.name+".try_create",std::move(checked)).second)
            fail("E_NAME","try_create conflicts with a declaration",decl.span);
        if (!signatures.emplace(decl.name,std::move(normal)).second)
            fail("E_NAME","constructor name conflicts with a function '"+decl.name+"'",decl.span);
    }
    void structure_schema(Signatures& signatures,const StructureDefinition* decl,const Type& type) {
        const auto& name=decl->name;
        constructors(signatures,*decl,type,type.fields);
        if (decl->noncopyable || decl->resource) {
            Signature marker;
            marker.constructor=true;
            marker.resource_marker=decl->resource;
            signatures.emplace(noncopyable_key(name),std::move(marker));
        }
        for (const auto& field:decl->fields) if (field.module_only) {
            Signature restriction;
            restriction.constructor=true;
            restriction.contract_domain=decl->span.file;
            auto key=module_field_key(name,field.name);
            if (auto reader=field_readers_.find(key);reader!=field_readers_.end())
                restriction.field_reader=reader->second;
            signatures.emplace(std::move(key),std::move(restriction));
        }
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
                if (!preparing_constant_ && api_ && (api_->exports.contains(f.name) || api_->items.contains(f.name)))
                    api_->items[f.name].defaults.emplace(param.name,contract_identity(expr));
                helpers.push_back(make_default(parameter_key(f.name,i),f.parameters,i,expr,f.generic_parameters,"parameter",indices));
            }
            f.parameter_defaults.clear();
        }
        functions.insert(functions.end(),std::make_move_iterator(helpers.begin()),std::make_move_iterator(helpers.end()));
    }
    void enum_schema(Signatures& signatures,const std::string& name) const {
        signatures.emplace("<enum:"+name+">",Signature{{},*resolved_.at(name),{},true,{}, {},
                           names(enums_.at(name)->generic_parameters)});
    }
    static Signature variant_signature(const VariantRef& ref) {
        return Signature{{},Type::unit(),{},true,ref.index,"<enum:"+ref.owner+">"};
    }
    void index_variants() {
        for (const auto& [name,decl]:enums_) {
            for (std::size_t i=0;i<decl->variants.size();++i) {
                const auto& member=decl->variants[i].name;
                VariantRef ref{name,static_cast<std::uint32_t>(i)};
                variants_.emplace(name+"."+member,ref);
                variant_names_.insert(member);
                // Keep common error tags qualified by default.
                if (name=="ConversionError" || name=="ConstructionError" || name=="EncodingError" || name=="SequenceError" || name=="ConsoleError" || name=="FileError" || name=="ProcessError" || name=="ProcessStatus" || name=="ProcessPipelineError" || name=="IntegerParseError" || name=="FloatParseError") continue;
                const auto* scope=namespaces_?namespaces_->file(decl->span.file):nullptr;
                auto alias=scope && !scope->module.empty()?variant_alias(scope->module,member):member;
                auto [entry,added]=variants_.emplace(std::move(alias),ref);
                if (!added) entry->second.reset();
            }
        }
    }
    PreparedProgram run(const Program& program,std::span<const Parameter> retained={},ReplTypes* repl=nullptr) {
        index_variants();
        for (const auto& decl:program.constants) {
            if (decl.name.empty() || decl.name=="_" || declarations_.contains(decl.name) || aliases_.contains(decl.name) ||
                enums_.contains(decl.name) || interfaces_.contains(decl.name))
                fail("E_NAME","constant conflicts with another declaration '"+decl.name+"'",decl.span);
            auto [prior,added]=constants_.emplace(constant_key(decl.name),decl);
            if (!added) fail("E_NAME","duplicate constant '"+decl.name+"'",decl.span,
                             {{"previous declaration",prior->second.span}});
        }
        for (const auto& decl:program.array_lengths)
            if (!constants_.emplace(constant_key(decl.name),decl).second)
                fail("E_HIR","duplicate array length expression",decl.span);
        if (!constants_.empty()) for (const auto& f:program.functions)
            constant_functions_.emplace(f.name,&f);
        for (const auto& [name,decl]:declarations_) resolve_declaration(name,decl->span);
        for (const auto& [name,decl]:enums_) resolve_declaration(name,decl->span);
        for (const auto& [name,decl]:aliases_) resolve_declaration(name,decl->span);
        if (repl) for (const auto& decl:program.aliases)
            if (!decl.distinct)
                repl->aliases.emplace(decl.name,resolved_.at(decl.name));
        for (const auto& binding:retained) check_retained(binding,binding.type);
        PreparedProgram out;
        out.namespaces=program.namespaces;
        for (const auto& [name,decl]:interfaces_) (void)interface_shape({name,decl->span});
        // Retain the checked shape, including substituted parent arguments
        // and the intersection of inherited effects. Never retain parent pointers.
        if (repl) for (const auto& decl:program.interfaces) {
            auto& members=repl->interfaces[decl.name];
            for (const auto& [name,contract]:interface_shapes_.at(decl.name).methods)
                members.emplace(name,ReplTypes::Requirement{contract.schema,contract.upper,contract.span});
        }
        auto normalized=program.functions;
        std::map<std::string,std::map<std::string,std::uint64_t>> selector_maxima;
        for (const auto& decl:program.structures) {
            for (const auto& selector:decl.binary_selectors) {
                const auto* field=&resolved_.at(decl.name)->elements.at(selector.root);
                std::string_view path=selector.path;
                for (auto dot=path.find('.');dot!=path.npos;dot=path.find('.')) {
                    path.remove_prefix(dot+1);
                    const auto member=path.substr(0,path.find('.'));
                    if (field->kind!=TypeKind::Struct)
                        fail("E_DERIVE","expected mandatory structure in '"+selector.path+"'",selector.span);
                    const auto found=std::find(field->fields.begin(),field->fields.end(),member);
                    if (found==field->fields.end())
                        fail("E_DERIVE","unknown field '"+std::string(member)+"' in '"+selector.path+"'",selector.span);
                    field=&field->elements.at(found-field->fields.begin());
                }
                if (field->kind!=TypeKind::Unsigned || field->bits>64 || field->overflow!=OverflowPolicy::Checked)
                    fail("E_DERIVE","expected mandatory UInt field at '"+selector.path+"'",selector.span);
                if (field->bits && selector.path.find('.')!=std::string::npos)
                    selector_maxima[decl.name].emplace(selector.path,UINT64_MAX>>(64-field->bits));
                if (selector.expected && field->bits<64 && *selector.expected>=(std::uint64_t{1}<<field->bits))
                    fail("E_DERIVE","selector value does not fit '"+selector.path+"'",selector.span);
            }
            std::map<std::string_view,std::size_t> indices;
            for (std::size_t i=0;i<decl.fields.size();++i) indices.emplace(decl.fields[i].name,i);
            for (std::size_t i=0;i<decl.fields.size();++i) {
                const auto& field=decl.fields[i];
                if (!decl.binary_layout.empty()) {
                    auto require_header=[&](const Type& nested,bool sized) {
                        auto child=declarations_.find(nested.nominal);
                        if (nested.kind!=TypeKind::Struct || child==declarations_.end() || child->second->binary_layout.empty())
                            fail("E_DERIVE","nested field requires a BinaryHeader structure",field.span);
                        if (!sized && child->second->binary_rest)
                            fail("E_DERIVE","a structure ending in @rest needs its own @length",field.span);
                    };
                    const auto& type=resolved_.at(decl.name)->elements.at(i);
                    if (std::find(decl.binary_switches.begin(),decl.binary_switches.end(),i)!=decl.binary_switches.end()) {
                        const auto& variants=enums_.at(type.nominal)->variants;
                        for (std::size_t j=0;j<variants.size();++j) {
                            const auto& fields=variants[j].fields;
                            if (!fields.empty() && fields.front().type.kind==TypeKind::Named)
                                require_header(type.elements.at(j).elements.at(0),true);
                        }
                    } else {
                        const bool optional=field.type.kind==TypeKind::Named && field.type.nominal=="Option";
                        const auto& raw=optional?field.type.type_arguments.at(0):
                            field.type.is_list()?field.type.elements.front():field.type;
                        if (raw.kind==TypeKind::Named && raw.type_arguments.empty())
                            require_header(optional?type.type_arguments.at(0):type.is_list()?type.elements.front():type,
                                std::find(decl.binary_sized_children.begin(),decl.binary_sized_children.end(),i)!=decl.binary_sized_children.end());
                    }
                }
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
        // A module may import a nested codec or a constant used as an array
        // extent. Derive defaults from the canonical types after resolution.
        std::map<std::string,std::optional<HeaderBound>> header_bounds;
        auto measure=[&](auto& self,const Type& type) -> std::optional<HeaderBound> {
            stack_.check();
            const auto it=declarations_.find(type.nominal);
            if (it==declarations_.end() || !it->second->header_layout) return {};
            auto [entry,fresh]=header_bounds.try_emplace(type.nominal);
            if (!fresh) return entry->second; // also stops a recursive path
            const auto& layout=*it->second->header_layout;
            return entry->second=binary_header_bound(*it->second,layout.fields,layout.signature,
                resolved_.at(type.nominal).get(),std::move(selector_maxima[type.nominal]),
                [&](const Type& child){ return self(self,child); });
        };
        for (auto& f:normalized) {
            normalize(f);
            if (f.infer_header_limits) {
                if (const auto bound=measure(measure,f.result.type_arguments.at(0))) {
                    // Preserve the parsed forms of ~0 and the decimal size so
                    // check-api treats equivalent array extents identically.
                    auto literal=[&](std::uint64_t n) {
                        auto value=numeric::parse_integer(std::to_string(n),limits_.mir.bigint_bits,f.span);
                        return Expr{ExprKind::Literal,{},{},std::move(value),f.span};
                    };
                    f.parameter_defaults.emplace(0,Expr{ExprKind::BitNot,{literal(0)},{},{},f.span});
                    f.parameter_defaults.emplace(1,literal(bound->bytes));
                }
            }
            if (exported(f.name) && pending_result(f.result)) out.exported_inference.insert(f.name);
            if (exported(f.name)) exposed_signature(f);
        }
        std::vector<Impl> implementations;
        MethodFamilies families;
        methods(program,normalized,implementations,families,out.exported_inference);
        parameter_initializers(normalized);
        out.signatures=collect_signatures(normalized,limits_);
        method_metadata(out.signatures,families);
        Specializations effect_demands;
        verify_implementations(implementations,out.signatures,out.effect_requirements,effect_demands,out.generic_effect_requirements);
        for (auto& f:normalized) {
            if (f.generic_parameters.empty()) out.functions.push_back(std::move(f));
            else { auto name=f.name; out.templates.emplace(std::move(name),std::move(f)); }
        }
        for (const auto& [name,decl]:declarations_) {
            const auto& type=*resolved_.at(name);
            structure_schema(out.signatures,decl,type);
            auto register_schema=[&](SerializationSchemas& schemas) {
                auto& schema=schemas[name];
                schema.declaration=decl->span;
                for (const auto& field:decl->fields)
                    schema.fields.push_back({field.wire_name.value_or(field.name),field.span});
            };
            if (decl->deserialize) {
                register_schema(out.deserialized_fields);
                out.deserialized_fields.at(name).strict=decl->strict_deserialize;
            }
            if (decl->serialize) register_schema(out.serialized_fields);
        }
        constructors(out.signatures,exit_status_,*resolved_.at(exit_status_.name),{"value"});
        for (const auto& decl:program.aliases) if (decl.distinct)
            constructors(out.signatures,decl,*resolved_.at(decl.name),{"value"});
        for (const auto& [name,decl]:enums_) enum_schema(out.signatures,name);
        for (const auto& [key,ref]:variants_) if (ref) {
            if (!out.signatures.emplace(key,variant_signature(*ref)).second && key.starts_with(ref->owner+"."))
                fail("E_NAME","duplicate constructor '"+key+"'",enums_.at(ref->owner)->span);
        }
        for (const auto& decl:program.constants) if (out.signatures.contains(decl.name))
            fail("E_NAME","constant conflicts with another declaration '"+decl.name+"'",decl.span);
        if (!constants_.empty()) {
            // Type contracts already forced any constants they need. The
            // remaining initializers can use the complete method table.
            constant_functions_.clear();
            for (const auto& f:out.functions) constant_functions_.emplace(f.name,&f);
            for (const auto& [name,f]:out.templates) constant_functions_.emplace(name,&f);
            prepared_constants_=&out;
            out.signatures.merge(constant_values_);
            constant_values_.swap(out.signatures);
            for (const auto& decl:program.constants) resolve_declaration(constant_key(decl.name),decl.span);
            constant_values_.swap(out.signatures);
            // Only concrete numeric extents survive normalization.
            for (const auto& decl:program.array_lengths) out.signatures.erase(constant_key(decl.name));
            prepared_constants_=nullptr;
        }
        out.request(effect_demands,limits_);
        if (api_) capture_api(program,out);
        return out;
    }
};
// Bound the aggregate expanded size of discovered instances.
// Each type is independently bounded by the ordinary finite-shape limit.
class InstanceExpansion {
    TypeArgumentPool explicit_arguments_;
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
        charge(1);charge(e.lambda_parameters.size());charge(e.steps.size());
        if (e.target) measure(*e.target,e.span);
        for (const auto& p:e.lambda_parameters) if (p.annotation) measure(*p.annotation,p.span);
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
    Type expanded(const Type& raw,const Span& span,bool allow_input=false) {
        auto t=concrete_type(raw,arguments_,limits_,span);
        if (contains_input_loan(t) && !(allow_input && scoped_input(t)))
            fail("E_ACCESS","a scoped input can only specialize a direct inout parameter",span,
                 {{"specialization requested here",request_}});
        return t;
    }
    void type(Type& t,const Span& span,bool allow_input=false) { t=expanded(t,span,allow_input); }
    void expression(Expr& e) {
        if (e.target) type(*e.target,e.span);
        for (auto& p:e.lambda_parameters) if (p.annotation) type(*p.annotation,p.span);
        // Explicit forwarding of S to another Input-constrained function
        // is checked against that callee's parameter modes during resolution.
        explicit_arguments_.rewrite(e.specialization,[&](const Type& arg){
            return expanded(arg,e.span,e.kind==ExprKind::Call || e.kind==ExprKind::MemberCall);
        });
        explicit_arguments_.rewrite(e.owner_specialization,[&](const Type& arg){ return expanded(arg,e.span); });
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
        for (std::size_t i=0;i<source.generic_parameters.size();++i) {
            const auto& param=source.generic_parameters[i];
            if (!param.array_length) continue;
            const auto& key=arguments_.at(i);
            if (!key.is_array() || key.sequence_element()!=Type::unit())
                fail("E_INFER","expected an inferred Array length for '"+param.name+"'",request_);
            result.length_values.emplace(param.name,key.extent);
        }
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

std::vector<RelatedSpan> inferred_from(const Span* origin,const Span& at) {
    if (!origin || origin->file.empty() || *origin==at) return {};
    return {{"expected type inferred from this value",*origin}};
}
bool is_option(const Type& type) {
    return type.is_sum() && type.nominal=="Option" && type.type_arguments.size()==1;
}
static std::string cell_result_message(const Type& type) {
    std::string message="cannot retain a Result-bearing binding across cells. ";
    // Only suggest a one-step operation if its outputs no longer contain
    // outstanding Results. In particular partition keeps both payload types.
    auto simple=[](const Type& t) {
        return t.is_result() && !t.type_arguments[0].contains_result() && !t.type_arguments[1].contains_result();
    };
    if (simple(type))
        return message+"Use '?' to unwrap Ok and stop this cell on Err, or handle both cases with match";
    if (is_option(type) && simple(type.type_arguments[0]))
        return message+"Use '.transpose()?' to keep None or Some(value) and stop this cell on Err";
    if (type.is_collection() && simple(type.elements.front()))
        return message+"Use 'from std import result', then '|> result.partition' in the same expression "
                       "to keep values and errors separately";
    return message+"Handle nested Results in a local block or function before saving the value";
}
bool transposed_types(const Type& option,const Type& result) {
    if (!is_option(option) || !result.is_result()) return false;
    const auto& inner=option.type_arguments[0];
    const auto& success=result.type_arguments[0];
    return inner.is_result() && is_option(success) &&
           inner.type_arguments[0]==success.type_arguments[0] &&
           inner.type_arguments[1]==result.type_arguments[1];
}
std::string type_mismatch_hint(const Type& actual,const Type& wanted) {
    // A generic callback's result or input may still be a type variable
    // when its ownership contract rejects a concrete function.
    if (actual.is_callable() && wanted.is_callable() &&
        std::equal(actual.elements.begin(),actual.elements.end(),wanted.elements.begin(),wanted.elements.end(),
            [](const Type& a,const Type& w){return w.kind==TypeKind::GenericParam || a==w;})) {
        auto access=[](ParameterMode mode) {
            switch (mode) {
            case ParameterMode::Value:return "passing by value";
            case ParameterMode::Borrow:return "read-only access ('borrow')";
            case ParameterMode::Inout:return "exclusive mutable access ('inout')";
            case ParameterMode::Take:return "ownership transfer ('take')";
            case ParameterMode::Share:return "shared access ('share')";
            }
            llvm_unreachable("unknown parameter mode");
        };
        for (std::size_t i=0;i<actual.parameter_count();++i) {
            auto required=wanted.parameter_mode(i),provided=actual.parameter_mode(i);
            if (required!=provided)
                return ". Callback parameter "+std::to_string(i+1)+" expects "+access(required)+
                    ", found "+access(provided);
        }
    }
    if (transposed_types(actual,wanted) || transposed_types(wanted,actual))
        return ". Use .transpose() to keep both absence and errors";
    return {};
}
void expect(const Type& actual,const Type& wanted,const Span& span,const Span* origin=nullptr) {
    if (actual!=wanted)
        fail("E_TYPE","expected "+wanted.display()+", found "+actual.display()+type_mismatch_hint(actual,wanted),span,inferred_from(origin,span));
}
std::string display_pattern(const Type& hint,const Signature* signature,const Span& at) {
    if (!signature || !symbolic(hint)) return hint.display();
    // Keep unresolved names local to diagnostics, outside type identity.
    std::vector<Type> names;
    for (const auto& name:signature->type_parameters) names.push_back(Type::named(name));
    std::size_t nodes=0;
    return substitute(hint,names,1,nodes,at).display();
}
// Reconstruct the two requirements only on a failed reference. Prefer
// public type arguments over the duplicated storage fields of a nominal
// type. The caller's unresolved variables are never concrete evidence.
[[noreturn]] void reference_mismatch(const Expr& input,const Signature& sig,const Type& expected,
                                    std::size_t failed,const ArgumentInference& evidence,std::vector<RelatedSpan> related) {
    auto parameter=[&](std::size_t i) {
        if (i==sig.parameters.size()) return std::string("result");
        return i<sig.names.size() && !sig.names[i].empty()
            ? "parameter '"+sig.names[i]+"'" : "parameter "+std::to_string(i+1);
    };
    const auto name="function '"+input.name+"'";
    if (evidence.conflict) {
        const auto slot=*evidence.conflict;
        const Type* first=nullptr;
        std::string origin;
        if (slot<input.specialization.size()) {
            first=&input.specialization[slot];
            origin="the explicit type argument";
        }
        std::vector<std::string> steps;
        auto path=[&] {
            std::string result;
            for (auto i=steps.rbegin();i!=steps.rend();++i) {
                if (!result.empty()) result+=" of ";
                result+=*i;
            }
            return result;
        };
        auto visit=[&](auto& self,const Type& pattern,const Type& context)->void {
            if (context.kind==TypeKind::GenericParam) return;
            if (pattern.kind==TypeKind::GenericParam) {
                if (pattern.bits!=slot || symbolic(context)) return;
                if (!first) {first=&context;origin=path();}
                else if (*first!=context)
                    fail("E_TYPE",name+" needs one type for '"+sig.type_parameters.at(slot)+
                        "', but "+origin+" requires "+first->display()+" and "+path()+" requires "+context.display(),input.span,std::move(related));
                return;
            }
            if (pattern.kind!=context.kind || pattern.nominal!=context.nominal) return;
            const bool nominal=!pattern.type_arguments.empty();
            const auto& parts=nominal?pattern.type_arguments:pattern.elements;
            const auto& actual=nominal?context.type_arguments:context.elements;
            if (parts.size()!=actual.size()) return;
            for (std::size_t i=0;i<parts.size();++i) {
                if (nominal) steps.push_back("type argument "+std::to_string(i+1));
                else if (pattern.is_tuple()) steps.push_back("tuple item "+std::to_string(i+1));
                else if (pattern.kind==TypeKind::Record && i<pattern.fields.size())
                    steps.push_back("field '"+pattern.fields[i]+"'");
                else if (pattern.is_callable())
                    steps.push_back(i==pattern.parameter_count()?"result":"input "+std::to_string(i+1));
                else steps.push_back("element");
                self(self,parts[i],actual[i]);
                steps.pop_back();
            }
        };
        for (std::size_t i=0;i<=failed;++i) {
            steps.assign(1,parameter(i));
            const auto& pattern=i==sig.parameters.size()?sig.result:sig.parameters[i];
            visit(visit,pattern,expected.elements[i]);
        }
    }
    const auto& pattern=failed==sig.parameters.size()?sig.result:sig.parameters[failed];
    const auto& wanted=expected.elements[failed];
    std::string message=name+" has an incompatible "+parameter(failed);
    if (!symbolic(wanted)) {
        message+=", expected "+wanted.display();
        if (!pending_result(pattern)) message+=", found "+display_pattern(pattern,&sig,input.span);
    }
    fail("E_TYPE",std::move(message),input.span);
}
[[noreturn]] void argument_mismatch(const Expression& actual,const Type& hint,std::size_t position,
                                    const Signature* signature=nullptr,const ArgumentInference* evidence=nullptr,
                                    std::vector<RelatedSpan> related={}) {
    auto label=signature && position<signature->names.size() && !signature->names[position].empty()
        ? "'"+signature->names[position]+"'" : std::to_string(position+1);
    const auto expected=display_pattern(hint,signature,actual.span);
    const auto& site=evidence?evidence->current->span:actual.span;
    if (signature && evidence && evidence->conflict) {
        auto slot=*evidence->conflict;
        auto origin=evidence->origins[slot];
        if (origin && *origin!=site)
            related.push_back({"inferred '"+signature->type_parameters[slot]+"' from this argument",*origin});
    }
    fail("E_TYPE","argument "+label+" expected "+expected+", found "+actual.type.display()+
         type_mismatch_hint(actual.type,hint),site,std::move(related));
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
    if (e.kind==ExprKind::Chain || e.kind==ExprKind::PrefixChain)
        return constant_chain(e,limit,[&](const Expression& child){return constant_index(child,limit);});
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
struct PatternRow {
    std::vector<const TypedPattern*> cells;
    // Index in the original matrix of unguarded cases or alternatives.
    // Specialization may replace every cell, including the first one.
    std::size_t origin{};
};
using PatternMatrix=std::vector<PatternRow>;
using PatternTypes=std::vector<const Type*>;
// Successful specialization leaves fields followed by the other columns.
// Keep them in reverse order so restoring a constructor consumes only its
// own fields. A fresh leaf replaces any speculative integer default row.
class CoverageExample {
    static constexpr std::size_t display_limit=160;
    std::vector<std::string> row_;
    bool printable_=false;
public:
    static bool fits(std::size_t width) { return width<=display_limit; }
    void begin(std::size_t width) {
        row_.clear();
        printable_=fits(width);
        if (printable_) row_.resize(width,"_");
    }
    void omit() { printable_=false; }
    void push(std::string text) {
        if (text.empty() || text.size()>display_limit || row_.size()>=display_limit) omit();
        if (printable_) row_.push_back(std::move(text));
    }
    void group(std::string_view name,std::size_t width,const Type* product=nullptr,bool sequence=false) {
        if (!printable_ || name.size()>display_limit || width>row_.size()) return omit();
        std::string text(name);
        if (!width && !sequence && !product) return push(std::move(text));
        text+=sequence?'[':'(';
        for (std::size_t i=0;i<width;++i) {
            if (i) text+=", ";
            if (product && product->kind==TypeKind::Record) {
                if (product->fields[i].size()>display_limit) return omit();
                text+=product->fields[i]+" = ";
            }
            text+=row_.back();
            row_.pop_back();
            if (text.size()>display_limit) return omit();
        }
        if (product && product->is_tuple() && width==1) text+=',';
        text+=sequence?']':')';
        push(std::move(text));
    }
    void sequence(std::size_t width,std::optional<std::size_t> gap) {
        if (!printable_ || width>row_.size()) return omit();
        // The middle of a large Array was compressed during specialization.
        // Restore a rest pattern between the observed prefix and suffix.
        if (gap) {
            row_.insert(row_.end()-*gap,"*_");
            ++width;
        }
        group("",width,nullptr,true);
    }
    void result_array(std::size_t extent,std::size_t columns,
                      const std::vector<std::optional<std::size_t>>& payloads) {
        if (!printable_ || !fits(extent) || row_.size()!=columns) return omit();
        // Witness columns are stored in reverse order. Restore the array
        // positions and their known outer tags before printing a pattern.
        auto cells=std::move(row_);
        row_.clear();
        for (auto i=extent;i>0;--i) {
            const auto pos=i-1;
            if (pos>=payloads.size()) push(std::move(cells[columns-1-(pos-payloads.size())]));
            else {
                const auto column=payloads[pos];
                push(column?std::move(cells[columns-1-*column]):"_");
                group("Ok",1);
            }
        }
        sequence(extent,std::nullopt);
    }
    void remaining(const Type& type,const PatternMatrix& matrix) {
        if (!printable_) return;
        // A wildcard could include explicitly tested literals. Choose a
        // short unused literal without enumerating the subject's domain.
        if (type.is_blob()) {
            std::set<std::string_view> seen;
            for (const auto& row:matrix) {
                auto* p=row.cells.front();
                if (p && p->kind==PatternKind::Literal) seen.insert(p->literal->data);
            }
            std::string value;
            for (std::size_t i=0;seen.contains(value);++i) value=std::to_string(i);
            return push(Value::blob(type,std::move(value)).str());
        }
        if (type.is_char()) {
            std::set<std::uint32_t> seen;
            for (const auto& row:matrix) {
                auto* p=row.cells.front();
                if (p && p->kind==PatternKind::Literal) seen.insert(p->literal->bits.getZExtValue());
            }
            for (char c='a';c<='z';++c)
                if (!seen.contains(c)) return push(Value::character(c).str());
            return omit();
        }
        std::set<std::int64_t> seen;
        for (const auto& row:matrix) {
            auto* p=row.cells.front();
            if (!p || p->kind!=PatternKind::Literal) continue;
            if (!type.is_integer()) return omit();
            const auto& bits=p->literal->bits;
            if (type.is_signed()) {
                if (bits.isSignedIntN(32)) seen.insert(bits.getSExtValue());
            } else if (bits.isIntN(32)) seen.insert(bits.getZExtValue());
        }
        if (!type.is_integer()) return push("_");
        std::int64_t value=0;
        while (seen.contains(value)) ++value;
        if (type.is_fixed_integer() && type.bits<=32 && value>=(std::int64_t{1}<<(type.bits-type.is_signed()))) {
            if (!type.is_signed()) return omit();
            value=-1;
            while (seen.contains(value)) --value;
            if (value<-(std::int64_t{1}<<(type.bits-1))) return omit();
        }
        push(std::to_string(value));
    }
    std::string pattern() const {
        return printable_ && row_.size()==1 && row_.back()!="_" ? row_.back() : std::string{};
    }
};

class Coverage {
    CoverageExample* example_{};
    std::vector<std::size_t> covering_;
    std::size_t budget_{200000};
    compiler_stack::Guard stack_;
    Span span_;
    void tick() { if (!budget_--) fail("E_LIMIT","pattern coverage analysis budget exhausted",span_); }
    static bool unrestricted(const TypedPattern& p) {
        return p.kind==PatternKind::Wildcard || p.kind==PatternKind::Capture;
    }
    // A common set of finite literal fields partitions a product into
    // disjoint slices. All other fields must be unrestricted. The order
    // in the source is independent of the declaration order.
    static bool complete_product(const std::vector<TypedPattern>& choices) {
        if (!std::has_single_bit(choices.size())) return false;
        std::vector<std::uint32_t> projection,fields;
        for (const auto& choice:choices) {
            if (choice.kind!=PatternKind::Product) return false;
            fields.clear();
            auto remaining=static_cast<unsigned>(std::countr_zero(choices.size()));
            for (std::size_t i=0;i<choice.children.size();++i) {
                const auto& cell=choice.children[i];
                if (unrestricted(cell)) continue;
                if (cell.kind!=PatternKind::Literal ||
                    (cell.type.kind!=TypeKind::Bool && !cell.type.is_fixed_integer()) ||
                    cell.type.bits>remaining) return false;
                remaining-=cell.type.bits;
                fields.push_back(choice.indices[i]);
            }
            if (remaining) return false;
            std::sort(fields.begin(),fields.end());
            if (projection.empty()) projection=fields;
            else if (projection!=fields) return false;
        }
        return true;
    }
    static bool any(const TypedPattern* p) {
        if (!p || unrestricted(*p)) return true;
        if (p->kind!=PatternKind::Alternative) return false;
        if (p->exhaustive_choices || p->discard_all_tags) return true;
        // typed_pattern has already rejected unreachable alternatives.
        // Thus a list of literals has no duplicates, as does a list of
        // tags whose payload fields are all unconstrained. Count only
        // these complete heads; two partial arms can share the same tag.
        const auto& choices=p->children;
        if (unrestricted(choices.back())) return true;
        const auto& type=p->type;
        if (type.is_product()) return complete_product(choices);
        if (type.is_sum() && choices.size()==type.elements.size()) {
            return std::all_of(choices.begin(),choices.end(),[](const TypedPattern& child) {
                return child.kind==PatternKind::Constructor &&
                       std::all_of(child.children.begin(),child.children.end(),unrestricted);
            });
        }
        if (type.kind!=TypeKind::Bool && !type.is_fixed_integer()) return false;
        return type.bits<64 && choices.size()==(std::uint64_t{1}<<type.bits) &&
            std::all_of(choices.begin(),choices.end(),[](const TypedPattern& child) {
                return child.kind==PatternKind::Literal;
            });
    }
    // Each Coverage instance sees one append-only matrix of unguarded
    // top-level rows. Literal values have already been converted to the
    // subject type. Compare the same bits and bytes as Value::operator==.
    std::size_t indexed_{};
    struct LiteralOrder {
        bool operator()(const Value* a,const Value* b) const {
            auto width=a->bits.getBitWidth(),other=b->bits.getBitWidth();
            if (width!=other) return width<other;
            if (a->bits!=b->bits) return a->bits.ult(b->bits);
            return a->data.bytes()<b->data.bytes();
        }
    };
    // A row with no literal at this path must participate in every
    // group. Store runs of indexed positions so sparse paths don't need
    // a separate copy of every wildcard, alternative and omitted field.
    struct LiteralGroups {
        using Positions=std::vector<std::size_t>;
        std::map<const Value*,Positions,LiteralOrder> groups;
        std::vector<std::pair<std::size_t,std::size_t>> runs;
        std::size_t count{};
        void add(std::size_t index,const Value* value) {
            auto& positions=groups[value];
            if (positions.empty() || positions.back()!=index) positions.push_back(index);
            // Multiple literals in one alternative group still index one row.
            if (!runs.empty() && runs.back().second==index+1) return;
            if (runs.empty() || runs.back().second!=index) runs.emplace_back(index,index+1);
            else ++runs.back().second;
            ++count;
        }
        bool allows(std::size_t index,const Positions& hits) const {
            auto it=std::upper_bound(runs.begin(),runs.end(),index,
                [](std::size_t i,const auto& run){ return i<run.second; });
            return it==runs.end() || index<it->first || std::binary_search(hits.begin(),hits.end(),index);
        }
        PatternMatrix select(const PatternMatrix& rows,const Positions& hits) const {
            PatternMatrix result;
            result.reserve(rows.size()-count+hits.size());
            auto hit=hits.begin();
            std::size_t start=0;
            for (auto [first,last]:runs) {
                for (;start<first;++start) result.push_back(rows[start]);
                while (hit!=hits.end() && *hit<last) result.push_back(rows[*hit++]);
                start=last;
            }
            for (;start<rows.size();++start) result.push_back(rows[start]);
            return result;
        }
    };
    // A list suffix is relative to the end. Keep it separate from
    // positions counted from the front, even if they coincide at one length.
    using FieldPath=std::vector<std::pair<bool,std::size_t>>;
    std::map<FieldPath,LiteralGroups> fields_;
    // Field numbers are canonical even for reordered or partial named
    // patterns. Different parent variants are already disjoint, so sharing
    // their field numbers can only retain extra rows. A disjunction
    // constrains only paths present in every child. These sets prove
    // disjointness only; useful() checks correlations on the original rows.
    using FieldValues=std::map<FieldPath,std::set<const Value*,LiteralOrder>>;
    static FieldValues field_literals(const TypedPattern& root) {
        struct Frame {
            const TypedPattern* node;
            std::size_t next{};
            FieldValues common{};
        };
        FieldPath path;
        std::vector<Frame> stack{{&root}};
        std::vector<FieldValues> scopes(1);
        while (!stack.empty()) {
            auto& [p,i,common]=stack.back();
            if (p->kind==PatternKind::Alternative) {
                if (i) {
                    auto part=std::move(scopes.back());
                    scopes.pop_back();
                    if (i==1) common=std::move(part);
                    else for (auto it=common.begin();it!=common.end();) {
                        auto found=part.find(it->first);
                        if (found==part.end()) it=common.erase(it);
                        else {
                            it->second.merge(found->second);
                            ++it;
                        }
                    }
                }
                if (i<p->children.size() && (!i || !common.empty())) {
                    scopes.emplace_back();
                    stack.push_back({&p->children[i++]});
                    continue;
                }
                scopes.back().merge(common);
            } else if ((p->kind==PatternKind::Product || p->kind==PatternKind::Constructor ||
                        p->kind==PatternKind::Sequence) && i<p->children.size()) {
                if (p->kind==PatternKind::Sequence) {
                    const bool suffix=p->gap && i>=*p->gap;
                    path.emplace_back(suffix,suffix?p->children.size()-i:i);
                } else path.emplace_back(false,p->indices[i]);
                stack.push_back({&p->children[i++]});
                continue;
            } else if (p->kind==PatternKind::Literal &&
                       (p->type.is_integer() || p->type.is_char() || p->type.is_blob()))
                scopes.back()[path].insert(&*p->literal);
            stack.pop_back();
            if (!stack.empty() && stack.back().node->kind!=PatternKind::Alternative) path.pop_back();
        }
        return std::move(scopes.front());
    }
    std::optional<PatternMatrix> matching_fields(const PatternMatrix& rows,const TypedPattern& pattern) {
        for (;indexed_<rows.size();++indexed_) {
            const auto* prior=rows[indexed_].cells.front();
            if (pattern.type.is_list()) lengths_.add(indexed_,prior);
            for (const auto& [path,values]:field_literals(*prior)) {
                auto& group=fields_[path];
                for (auto* value:values) group.add(indexed_,value);
            }
        }
        struct Filter {
            const LiteralGroups& group;
            const LiteralGroups::Positions& hits;
            std::size_t excluded() const { return group.count-hits.size(); }
        };
        std::vector<Filter> filters;
        const LiteralGroups::Positions empty;
        std::deque<LiteralGroups::Positions> unions;
        for (const auto& [path,values]:field_literals(pattern)) {
            auto pos=fields_.find(path);
            if (pos==fields_.end()) continue;
            const auto& group=pos->second;
            const auto* matched=&empty;
            LiteralGroups::Positions* combined=nullptr;
            for (auto* value:values) {
                auto found=group.groups.find(value);
                if (found==group.groups.end()) continue;
                if (matched==&empty) matched=&found->second;
                else {
                    if (!combined) combined=&unions.emplace_back(*matched);
                    combined->insert(combined->end(),found->second.begin(),found->second.end());
                }
            }
            if (combined) {
                std::sort(combined->begin(),combined->end());
                combined->erase(std::unique(combined->begin(),combined->end()),combined->end());
                matched=combined;
            }
            if (matched->size()!=group.count) filters.push_back({group,*matched});
        }
        const bool exact=pattern.type.is_list() && pattern.kind==PatternKind::Sequence && !pattern.gap;
        if (filters.empty()) {
            if (!exact) return {};
            PatternMatrix possible;
            lengths_.each(rows,pattern.children.size(),[&](const PatternRow& row) {
                possible.push_back(row);
            });
            return possible;
        }
        // Materialize the smallest set, then intersect in source order.
        // At the root each origin is the index in the unguarded matrix.
        auto best=std::max_element(filters.begin(),filters.end(),
            [](const Filter& a,const Filter& b){ return a.excluded()<b.excluded(); });
        auto selected=best->group.select(rows,best->hits);
        for (const auto& filter:filters) {
            if (selected.empty()) break;
            if (&filter==&*best) continue;
            std::erase_if(selected,[&](const PatternRow& row) {
                return !filter.group.allows(row.origin,filter.hits);
            });
        }
        if (exact) std::erase_if(selected,[&](const PatternRow& row) {
            const auto* p=row.cells.front();
            return p->kind==PatternKind::Sequence && !accepts_length(*p,pattern.children.size());
        });
        return selected;
    }
    std::map<const Value*,std::size_t,LiteralOrder> literals_;
    std::optional<std::size_t> fallback_;
    bool literal_useful(const PatternMatrix& rows,const TypedPattern* candidate,const Type& type) {
        std::vector<const TypedPattern*> pending;
        auto visit=[&](const TypedPattern* p,auto leaf) {
            pending.push_back(p);
            while (!pending.empty()) {
                auto* cell=pending.back();
                pending.pop_back();
                if (cell && cell->kind==PatternKind::Alternative) {
                    for (const auto& child:cell->children) pending.push_back(&child);
                } else if (leaf(cell)) return true;
            }
            return false;
        };
        for (;indexed_<rows.size();++indexed_) {
            const auto& row=rows[indexed_];
            visit(row.cells.front(),[&](const TypedPattern* p) {
                if (any(p)) fallback_=row.origin;
                else if (p->kind==PatternKind::Literal) literals_.try_emplace(&*p->literal,row.origin);
                // A runtime value test never proves static coverage.
                return false;
            });
        }
        if (fallback_) {
            covering_.push_back(*fallback_);
            return false;
        }
        const bool full=type.is_fixed_integer() && type.bits<64 &&
                        literals_.size()==(std::uint64_t{1}<<type.bits);
        // Keep the existing choice of example for a missing scalar.
        if (example_) return !full && useful(rows,{{candidate}},{&type});
        return visit(candidate,[&](const TypedPattern* p) {
            if (p && p->kind==PatternKind::Literal) {
                auto found=literals_.find(&*p->literal);
                if (found==literals_.end()) return true;
                covering_.push_back(found->second);
                return false;
            }
            if (!full) return true;
            for (const auto& entry:literals_) covering_.push_back(entry.second);
            return false;
        });
    }
    void expand(PatternMatrix& out,PatternRow row) {
        tick();
        if (!row.cells.empty() && !any(row.cells[0]) && row.cells[0]->kind==PatternKind::Alternative) {
            auto* alt=row.cells[0];
            for (const auto& child:alt->children) { row.cells[0]=&child; expand(out,row); }
        } else out.push_back(std::move(row));
    }
    // Decide only complete containment or disjointness. Partial overlaps,
    // nested alternatives still use ordinary specialization.
    enum class Relation { Covers, Disjoint, Unknown };
    using PatternPair=std::pair<const TypedPattern*,const TypedPattern*>;
    static bool accepts_length(const TypedPattern& p,std::size_t n) {
        return p.gap?n>=p.children.size():n==p.children.size();
    }
    // Index unguarded rows that constrain a prefix of binary sum tags
    // and accept every suffix. Each terminal covers the entire remaining
    // product. The same tree answers reachability and individual Err probes.
    struct TagPrefix {
        std::size_t next[2]{}; // zero denotes a missing edge
        std::optional<std::size_t> origin;
    };
    std::vector<TagPrefix> prefixes_;
    std::size_t prefix_rows_{};
    bool prefix_partial_{};
    std::optional<bool> prefix_useful(const PatternMatrix& rows,const TypedPattern* candidate,
                                      std::size_t extent) {
        if (rows.empty()) return {};
        if (prefixes_.empty()) prefixes_.emplace_back();
        // A payload constraint cannot be represented by the outer tag.
        auto whole_tag=[](const TypedPattern& p) {
            return p.kind==PatternKind::Constructor &&
                std::all_of(p.children.begin(),p.children.end(),unrestricted);
        };
        for (;prefix_rows_<rows.size();++prefix_rows_) {
            const auto& row=rows[prefix_rows_];
            const auto* p=row.cells.front();
            std::size_t index=0;
            if (!any(p)) {
                // Even a subset of rows can prove full coverage. A gap
                // in such a tree, however, requires the general algorithm.
                if (p->kind!=PatternKind::Sequence || p->children.size()>budget_) {
                    prefix_partial_=true;
                    continue;
                }
                std::size_t length=0;
                while (length<p->children.size() &&
                       (!p->gap || length<*p->gap || p->children.size()==extent) &&
                       whole_tag(p->children[length])) ++length;
                if (!std::all_of(p->children.begin()+length,p->children.end(),
                                 [](const TypedPattern& child){ return any(&child); })) {
                    prefix_partial_=true;
                    continue;
                }
                for (std::size_t i=0;i<length;++i) {
                    const auto tag=*p->children[i].variant;
                    if (!prefixes_[index].next[tag]) {
                        prefixes_[index].next[tag]=prefixes_.size();
                        prefixes_.emplace_back();
                    }
                    index=prefixes_[index].next[tag];
                }
                budget_-=p->children.size();
            }
            prefixes_[index].origin=row.origin;
        }
        // A query may constrain either end. Look up its cells lazily so
        // a sparse probe at the front never expands a large trailing gap.
        if (any(candidate)) candidate=nullptr;
        if (candidate && candidate->kind!=PatternKind::Sequence) return {};
        std::vector<std::pair<std::size_t,std::size_t>> pending{{0,0}};
        while (!pending.empty()) {
            tick();
            auto [index,depth]=pending.back();
            pending.pop_back();
            const auto& node=prefixes_[index];
            if (node.origin) {
                if (!example_) covering_.push_back(*node.origin);
                continue;
            }
            const TypedPattern* cell=nullptr;
            if (candidate) {
                const auto gap=extent-candidate->children.size();
                if (!candidate->gap || depth<*candidate->gap) cell=&candidate->children[depth];
                else if (depth>=*candidate->gap+gap) cell=&candidate->children[depth-gap];
            }
            const bool free=any(cell);
            if (!free && !whole_tag(*cell)) return {};
            for (std::size_t tag=0;tag<2;++tag) {
                if (!free && *cell->variant!=tag) continue;
                if (!node.next[tag]) {
                    if (prefix_partial_) return {};
                    return true;
                }
                pending.emplace_back(node.next[tag],depth+1);
            }
        }
        return false;
    }
    // Earlier unguarded rows only accumulate. Once the entire Err
    // branch following k successes is covered, all remaining inputs have
    // at least k+1 successes. Never advance on a partial payload test.
    std::size_t ok_node_{},ok_depth_{};
    std::size_t proven_ok_prefix() {
        if (prefixes_.empty()) return 0;
        for (;;) {
            tick();
            const auto& node=prefixes_[ok_node_];
            if (!node.next[1] || !prefixes_[node.next[1]].origin) return ok_depth_;
            // A later row may add the missing Ok edge. Keep this cursor
            // until there is an actual child to continue from.
            if (!node.next[0]) return ok_depth_+1;
            ok_node_=node.next[0];
            ++ok_depth_;
        }
    }

    // Outside the proven Ok prefix its terminal rows cover everything.
    // Inside it only the tags are known. Keep constrained payloads in the
    // same row as the suffix, or e.g. (true, Err(true)) and (false, Err(false))
    // could incorrectly discharge (true, Err(false)).
    std::optional<bool> result_array_useful(const PatternMatrix& rows,const TypedPattern* candidate,
                                            const Type& type) {
        const auto count=proven_ok_prefix();
        if (!count) return {};
        if (rows.size()>budget_ || type.extent>(budget_-rows.size())/(rows.size()-count+1))
            return {};
        std::vector<bool> proof(rows.size()),explicit_ok(count);
        for (std::size_t i=0,index=0;i<count;++i) {
            const auto& node=prefixes_[index];
            proof[*prefixes_[node.next[1]].origin]=true;
            index=node.next[0];
        }
        const auto& element=type.elements.front();
        PatternTypes columns(type.extent-count,&element);
        // Add one shared column per tested Ok payload. An earlier row
        // that did not mention this position gets a wildcard there.
        std::vector<std::optional<std::size_t>> payloads(count);
        auto project=[&](const TypedPattern* p,PatternRow& row,bool query) {
            row.cells.resize(columns.size());
            if (any(p)) return true;
            if (p->kind!=PatternKind::Sequence) return false;
            for (std::size_t i=0;i<p->children.size();++i) {
                const auto& child=p->children[i];
                const auto pos=p->gap && i>=*p->gap?type.extent-p->children.size()+i:i;
                if (pos>=count) row.cells[pos-count]=&child;
                else if (!any(&child)) {
                    if (child.variant!=0) return false;
                    if (query) explicit_ok[pos]=true;
                    if (child.children.empty() || any(&child.children.front())) continue;
                    auto& column=payloads[pos];
                    if (!column) {
                        column=columns.size();
                        columns.push_back(&element.type_arguments.front());
                        row.cells.push_back(nullptr);
                    }
                    row.cells[*column]=&child.children.front();
                }
            }
            return true;
        };
        PatternRow query;
        if (!project(candidate,query,true)) return {};
        PatternMatrix projected;
        for (const auto& row:rows) {
            if (proof[row.origin]) continue;
            projected.push_back({{},row.origin});
            if (!project(row.cells.front(),projected.back(),false)) return {};
        }
        query.cells.resize(columns.size());
        for (auto& row:projected) row.cells.resize(columns.size());
        budget_-=rows.size()+type.extent*(projected.size()+1);
        if (useful(projected,query,columns)) {
            if (example_) example_->result_array(type.extent,columns.size(),payloads);
            return true;
        }
        // An explicitly matched Ok is already disjoint from the Err row
        // at that position, so it needs no citation in E_PATTERN.
        for (std::size_t i=0,index=0;i<count;++i) {
            const auto& node=prefixes_[index];
            if (!explicit_ok[i]) covering_.push_back(*prefixes_[node.next[1]].origin);
            index=node.next[0];
        }
        return false;
    }

    // Keep exact lengths separate from rows that may match several
    // lengths. Merge by local position so diagnostic origins keep their
    // source order even when exact and variable rows are interleaved.
    struct LengthIndex {
        std::map<std::size_t,std::vector<std::size_t>> exact;
        std::vector<std::size_t> other;

        void add(std::size_t index,const TypedPattern* p) {
            if (p && p->kind==PatternKind::Sequence && !p->gap)
                exact[p->children.size()].push_back(index);
            else other.push_back(index);
        }
        template<class Visit>
        void each(const PatternMatrix& rows,std::size_t n,Visit visit) const {
            auto next=other.begin();
            auto variable=[&](std::size_t end) {
                while (next!=other.end() && *next<end) {
                    const auto& row=rows[*next++];
                    auto* p=row.cells.front();
                    if (!p || p->kind!=PatternKind::Sequence || accepts_length(*p,n)) visit(row);
                }
            };
            if (auto found=exact.find(n);found!=exact.end()) {
                for (auto index:found->second) {
                    variable(index);
                    visit(rows[index]);
                }
            }
            variable(rows.size());
        }
    };
    LengthIndex lengths_;
    // Return the length relation and enqueue the element comparisons
    // needed to prove it. Never materialize the unobserved middle.
    static Relation align_sequences(const TypedPattern& a,const TypedPattern& b,
                                    std::vector<PatternPair>& pending) {
        const auto na=a.children.size(),nb=b.children.size();
        if (!a.type.is_array() && a.gap && b.gap) {
            // At variable lengths only positions anchored to the same
            // end always coincide. An opposite-end constraint may meet
            // this one at a short length but cannot prove disjointness.
            for (std::size_t i=0;i<na;++i) {
                if (any(&a.children[i])) continue;
                const TypedPattern* cell=nullptr;
                if (i<*a.gap) {
                    if (i<*b.gap) cell=&b.children[i];
                } else if (na-i<=nb-*b.gap) cell=&b.children[nb-(na-i)];
                pending.emplace_back(&a.children[i],cell);
            }
            return na<=nb?Relation::Covers:Relation::Unknown;
        }
        // A fixed array or an exact pattern leaves at most one common
        // length. At that length even opposite ends can be compared.
        const auto n=a.type.is_array()?a.type.extent:!a.gap?na:nb;
        if (!accepts_length(a,n) || !accepts_length(b,n)) return Relation::Disjoint;
        for (std::size_t i=0;i<na;++i) {
            if (any(&a.children[i])) continue;
            const auto pos=a.gap && i>=*a.gap?n-(na-i):i;
            const TypedPattern* cell=nullptr;
            if (!b.gap || pos<*b.gap) cell=&b.children[pos];
            else if (n-pos<=nb-*b.gap) cell=&b.children[nb-(n-pos)];
            pending.emplace_back(&a.children[i],cell);
        }
        return !a.type.is_array() && b.gap?Relation::Unknown:Relation::Covers;
    }
    Relation compare_cells(const TypedPattern* prior,const TypedPattern* wanted,
                           std::vector<PatternPair>& pending) {
        // An unknown field does not prevent a sibling from proving that
        // the two products are disjoint. Check every remaining pair.
        auto relation=Relation::Covers;
        pending.clear();
        pending.emplace_back(prior,wanted);
        while (!pending.empty()) {
            auto [a,b]=pending.back();
            pending.pop_back();
            if (any(a)) continue;
            if (any(b) || a->kind!=b->kind) {
                relation=Relation::Unknown;
                continue;
            }
            if (a->kind==PatternKind::Literal) {
                if (*a->literal!=*b->literal) return Relation::Disjoint;
                continue;
            }
            if (a->kind==PatternKind::Sequence) {
                const auto aligned=align_sequences(*a,*b,pending);
                if (aligned==Relation::Disjoint) return aligned;
                if (aligned==Relation::Unknown) relation=aligned;
                continue;
            }
            if (a->kind!=PatternKind::Constructor && a->kind!=PatternKind::Product) {
                relation=Relation::Unknown;
                continue;
            }
            if (a->variant!=b->variant) return Relation::Disjoint;
            if (a->indices==b->indices) {
                for (std::size_t i=0;i<a->children.size();++i)
                    pending.emplace_back(&a->children[i],&b->children[i]);
                continue;
            }
            // Named fields can be reordered or omitted via a rest pattern.
            // Only fields constrained by the prior row need comparison.
            std::map<std::uint32_t,const TypedPattern*> fields;
            for (std::size_t i=0;i<b->children.size();++i)
                fields.emplace(b->indices[i],&b->children[i]);
            for (std::size_t i=0;i<a->children.size();++i) {
                auto it=fields.find(a->indices[i]);
                pending.emplace_back(&a->children[i],it==fields.end()?nullptr:it->second);
            }
        }
        return relation;
    }
    // Drop a deterministic prefix in one pass over indices. Copying the
    // tail at every column keeps quadratically many pointers alive.
    std::optional<bool> flat_prefix(const PatternMatrix& source,const PatternRow& candidate,
                                    const PatternTypes& types) {
        const bool compact=CoverageExample::fits(types.size());
        if (compact && (types.size()==1 || !any(source.front().cells.front()))) return {};
        std::vector<const PatternRow*> rows,next;
        std::vector<PatternPair> pending;
        for (const auto& row:source) rows.push_back(&row);
        std::size_t offset=0;
        for (;offset<types.size();++offset) {
            auto* p=candidate.cells[offset];
            const auto& type=*types[offset];
            const TypedPattern* seen=nullptr;
            bool branch=false;
            next.clear();
            for (auto* row:rows) {
                auto* cell=row->cells[offset];
                if (any(cell)) {
                    next.push_back(row);
                    continue;
                }
                // For short examples consume only columns that every
                // previous row ignores. A wildcard then describes the
                // entire missing slice without choosing an arbitrary head.
                if (compact) {
                    branch=true;
                    break;
                }
                // If just one Bool value or one of several tags occurs,
                // another head tests exactly the wildcard rows. If these
                // cover the tail, they also cover the mentioned head.
                if (any(p)) {
                    if (type.kind==TypeKind::Bool && cell->kind==PatternKind::Literal &&
                        (!seen || *seen->literal==*cell->literal)) {
                        seen=cell;
                        continue;
                    }
                    if (type.is_sum() && type.elements.size()>1 && cell->kind==PatternKind::Constructor &&
                        (!seen || seen->variant==cell->variant)) {
                        seen=cell;
                        continue;
                    }
                    branch=true;
                    break;
                }
                auto relation=compare_cells(cell,p,pending);
                if (relation==Relation::Unknown) {
                    branch=true;
                    break;
                }
                if (relation==Relation::Covers) next.push_back(row);
            }
            if (branch) break;
            if (next.empty()) return true;
            rows.swap(next);
        }
        if (!offset) return {};
        if (offset==types.size()) {
            if (!example_) covering_.push_back(rows.front()->origin);
            return false;
        }
        auto tail=[offset](const PatternRow& row) {
            return PatternRow{{row.cells.begin()+offset,row.cells.end()},row.origin};
        };
        PatternMatrix matrix;
        for (auto* row:rows) matrix.push_back(tail(*row));
        if (!useful(matrix,tail(candidate),{types.begin()+offset,types.end()})) return false;
        if (example_ && compact)
            for (std::size_t i=0;i<offset;++i) example_->push("_");
        return true;
    }
    struct Head {
        enum Kind { Product, Variant, Literal, Default } kind;
        std::uint32_t tag{};
        const Value* literal{};
        const std::vector<Type>* fields{};
    };
    std::optional<PatternRow> specialize(const PatternRow& row,const Head& head) {
        tick();
        auto* p=row.cells[0];
        const auto n=head.fields?head.fields->size():0;
        PatternRow result{std::vector<const TypedPattern*>(n),row.origin};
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
                for (std::size_t i=0;i<p->children.size();++i) result.cells[p->indices[i]]=&p->children[i];
            }
        }
        result.cells.insert(result.cells.end(),row.cells.begin()+1,row.cells.end());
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
        if (!useful(specialized,*selected,columns)) return false;
        if (example_) {
            const auto& type=*types.front();
            switch (head.kind) {
            case Head::Variant: {
                const auto& name=type.fields[head.tag];
                if (inferred_errors(type) || (head.fields->empty() && (name.empty() || name.front()<'A' || name.front()>'Z')))
                    example_->omit();
                else example_->group(name,head.fields->size());
                break;
            }
            case Head::Product:
                if (type.is_tuple() || type.kind==TypeKind::Record)
                    example_->group(type.is_tuple()?"":"record",head.fields->size(),&type);
                else example_->omit(); // a struct may have inaccessible fields
                break;
            case Head::Literal:
                example_->push(head.literal->str());
                break;
            case Head::Default:
                example_->remaining(type,matrix);
                break;
            }
        }
        return true;
    }
    // Within this column two literals have identical remaining checks
    // when they select the same rows before expansion. Wildcard rows are
    // shared by every group. Use local positions rather than arm origins:
    // different choices of one earlier arm can have different tails.
    bool literal_branches(const PatternMatrix& matrix,const PatternRow& candidate,
                          const PatternTypes& types,const std::vector<std::size_t>& parents,
                          const TypedPattern* alternatives=nullptr) {
        LiteralGroups literals;
        for (std::size_t i=0;i<matrix.size();++i) {
            auto* cell=matrix[i].cells.front();
            if (cell && cell->kind==PatternKind::Literal) literals.add(i,&*cell->literal);
        }
        std::set<LiteralGroups::Positions> checked;
        auto visit=[&](const PatternRow& row,const Value* literal) {
            const auto& hits=literals.groups[literal];
            // Without expansion each nonempty group has distinct rows.
            // Several absent literals can still share the empty group.
            if (hits.empty() || !parents.empty()) {
                LiteralGroups::Positions signature;
                for (auto index:hits) signature.push_back(parents[index]);
                if (!checked.insert(std::move(signature)).second) return false;
            }
            auto group=literals.select(matrix,hits);
            return head_useful(group,row,types,{Head::Literal,0,literal});
        };
        if (alternatives) {
            auto row=candidate;
            for (const auto& choice:alternatives->children) {
                row.cells.front()=&choice;
                if (visit(row,&*choice.literal)) return true;
            }
            return false;
        }
        if (literals.groups.size()<(std::uint64_t{1}<<types.front()->bits)) return true;
        // Preserve the choice of the first printable missing example.
        std::map<std::string,const Value*> ordered;
        for (const auto& entry:literals.groups) ordered.emplace(entry.first->str(),entry.first);
        for (const auto& entry:ordered) if (visit(candidate,entry.second)) return true;
        return false;
    }
    // An alternative containing constructors may also have equivalent
    // tails. Drop its head only if each earlier pattern covers this whole
    // choice or is disjoint. A partial overlap needs payload specialization.
    bool composite_branches(const PatternMatrix& source,const PatternMatrix& matrix,
                            const PatternRow& candidate,const PatternTypes& types,
                            const std::vector<std::size_t>& parents) {
        std::set<std::vector<std::size_t>> checked;
        std::vector<PatternPair> pending;
        PatternTypes remaining(types.begin()+1,types.end());
        PatternRow tail{{candidate.cells.begin()+1,candidate.cells.end()},candidate.origin};
        for (const auto& choice:candidate.cells.front()->children) {
            std::vector<std::size_t> matches;
            bool partial=false;
            for (std::size_t i=0;i<matrix.size();) {
                // All expansions of a single cell have the same tail.
                // One covering choice suffices even if another overlaps
                // only partially (for example a suffix and a prefix).
                const auto first=i;
                const auto index=parents.empty()?i:parents[i];
                auto relation=Relation::Disjoint;
                do {
                    if (relation!=Relation::Covers) {
                        tick();
                        auto part=compare_cells(matrix[i].cells.front(),&choice,pending);
                        if (part!=Relation::Disjoint) relation=part;
                    }
                    ++i;
                } while (!parents.empty() && i<matrix.size() && parents[i]==index);
                // Several choices of the same original row can cover
                // this head jointly. Test their union in isolation, then
                // discard its evidence: only a complete tail proves that
                // this row contributes to an unreachable case.
                if (relation==Relation::Unknown && i-first>1 && types.size()>1) {
                    const auto before=covering_.size();
                    if (!useful({{{source[index].cells.front()},source[index].origin}},
                                {{&choice}},{types.front()}))
                        relation=Relation::Covers;
                    covering_.resize(before);
                }
                if (relation==Relation::Unknown) {
                    partial=true;
                    break;
                }
                if (relation==Relation::Covers) matches.push_back(index);
            }
            if (partial) {
                auto row=candidate;
                row.cells.front()=&choice;
                if (useful(matrix,row,types)) return true;
                continue;
            }
            if (!checked.insert(matches).second) continue;
            PatternMatrix rows;
            for (auto index:matches) {
                const auto& row=source[index];
                rows.push_back({{row.cells.begin()+1,row.cells.end()},row.origin});
            }
            if (useful(rows,tail,remaining)) return true;
        }
        return false;
    }
    bool sequence_useful(const PatternMatrix& matrix,const PatternRow& candidate,const PatternTypes& types) {
        // Once the widest prefix and suffix no longer overlap, all greater
        // lengths have the same constraints, except for exact-length rows.
        std::size_t prefix=0,suffix=0,after_exact=0,latest_gap=0;
        auto inspect=[&](const TypedPattern* p) {
            if (!p || p->kind!=PatternKind::Sequence) return;
            if (p->gap) {
                latest_gap=std::max(latest_gap,p->children.size());
                prefix=std::max(prefix,*p->gap);
                suffix=std::max(suffix,p->children.size()-*p->gap);
            } else after_exact=std::max(after_exact,p->children.size()+1);
        };
        inspect(candidate.cells.front());
        for (const auto& row:matrix) inspect(row.cells.front());
        const auto& type=*types.front();
        auto first=std::size_t{0},last=std::max(prefix+suffix,after_exact);
        if (type.is_array()) first=last=type.extent;
        else if (!any(candidate.cells.front())) {
            first=candidate.cells.front()->children.size();
            if (!candidate.cells.front()->gap) last=first;
        }
        LengthIndex lengths;
        if (first<last && after_exact)
            for (std::size_t i=0;i<matrix.size();++i) lengths.add(i,matrix[i].cells.front());
        for (auto n=first;n<=last;++n) {
            // Once all gap rows apply, the separated ends at the final
            // length represent the whole remaining interval. Copy both
            // ends of any shorter list into those independent columns
            // (duplicating overlapping cells). A covering gap row still
            // matches the original list. Exact rows can only add coverage.
            // Keep checking short lengths first for diagnostic examples.
            const bool show_length=example_ && !type.is_array() && CoverageExample::fits(n);
            if (n<last && n>=latest_gap && !show_length) n=last;
            // A long exact row should not force us to materialize its
            // entire length after it has expired.
            auto width=n>=after_exact && !show_length?std::min(n,prefix+suffix):n;
            std::size_t active_prefix=0,active_suffix=0;
            bool exact=false;
            auto applies=[&](const PatternRow& row) {
                tick();
                const auto* p=row.cells.front();
                return any(p) || (p->kind==PatternKind::Sequence && accepts_length(*p,n));
            };
            if (!applies(candidate)) continue;
            const PatternRow* covered=nullptr;
            std::vector<const PatternRow*> active;
            auto include=[&](const PatternRow& row) {
                if (covered || !applies(row)) return;
                const auto* p=row.cells.front();
                // A length-only row can discharge the whole projection,
                // but only if it places no conditions on sibling columns.
                if (std::all_of(row.cells.begin()+1,row.cells.end(),any) &&
                    (any(p) || std::all_of(p->children.begin(),p->children.end(),
                        [](const TypedPattern& child){ return any(&child); })))
                    covered=&row;
                else active.push_back(&row);
            };
            if (lengths.exact.empty()) {
                for (const auto& row:matrix) include(row);
            } else lengths.each(matrix,n,include);
            if (covered) {
                if (!example_) covering_.push_back(covered->origin);
                const auto* p=covered->cells.front();
                if (any(p) || p->gap) return false;
                continue;
            }
            if (active.empty() && !example_) return true;
            auto project=[&](const PatternRow& row) {
                const auto* p=row.cells.front();
                if (!any(p)) {
                    if (!p->gap) exact=true;
                    else {
                        active_prefix=std::max(active_prefix,*p->gap);
                        active_suffix=std::max(active_suffix,p->children.size()-*p->gap);
                    }
                }
                if (width>budget_) fail("E_LIMIT","sequence coverage budget exhausted",span_);
                budget_-=width;
                PatternRow result{std::vector<const TypedPattern*>(width),row.origin};
                if (!any(p)) for (std::size_t i=0;i<p->children.size();++i) {
                    auto index=p->gap && i>=*p->gap?width-(p->children.size()-i):i;
                    result.cells[index]=&p->children[i];
                }
                result.cells.insert(result.cells.end(),row.cells.begin()+1,row.cells.end());
                return result;
            };
            auto selected=project(candidate);
            PatternMatrix rows;
            for (auto* row:active) rows.push_back(project(*row));
            PatternTypes columns(width,&type.elements.front());
            columns.insert(columns.end(),types.begin()+1,types.end());
            if (useful(rows,selected,columns)) {
                if (example_) {
                    // A rest marker in a List would include shorter lengths
                    // where exact rows or overlapping ends can cover it.
                    if (width<n && !type.is_array()) example_->omit();
                    else example_->sequence(width,width==n?std::nullopt:std::optional(prefix));
                }
                return true;
            }
            // The rows that just proved coverage work at every greater
            // length if none expires and their ends no longer overlap.
            // Inactive longer patterns can only add coverage.
            if (!exact && active_prefix+active_suffix<=n) break;
        }
        return false;
    }
    // Keep sibling constraints in the candidate while probing one path.
    // Loop fallbacks must cover every Result. Inside an explicit arm a
    // wildcard may discard a payload if earlier arms excluded every Err.
    bool result_path(const PatternMatrix& rows,const Type& type,const ViewBounds* view,
                     TypedPattern& root,TypedPattern& start,bool errors_only,std::size_t known_ok=0) {
        auto visit=[&](auto&& self,TypedPattern& node) -> bool {
            stack_.check();
            tick();
            const auto& current=node.type;
            // A fixed array has one possible error path per position.
            // Grow a prefix ending at the probed element; the gap leaves
            // all later elements unconstrained without expanding the array.
            // With no earlier rows the first position already suffices.
            // A borrowed view can be empty despite a nonempty backing array.
            if (errors_only && current.is_array() && (!rows.empty() || !view)) {
                node.kind=PatternKind::Sequence;
                const auto& element=current.elements.front();
                for (std::uint32_t i=0;i<current.extent;++i) {
                    node.children.push_back({PatternKind::Wildcard,element,{},{},{},{},{},{},span_});
                    node.gap=node.children.size();
                    if (&node==&root && i<known_ok) continue;
                    if (self(self,node.children.back())) return true;
                    node.children.back()={PatternKind::Wildcard,element,{},{},{},{},{},{},span_};
                }
                return false;
            }
            if ((!errors_only && current.is_result()) || (!current.is_product() && !current.is_sum()))
                return subject_useful(rows,&root,type,view);
            auto fields=[&](const Type& payload) {
                for (std::uint32_t i=0;i<payload.elements.size();++i) {
                    const auto& field=payload.elements[i];
                    if (!field.contains_result()) continue;
                    node.indices.push_back(i);
                    node.children.push_back({PatternKind::Wildcard,field,{},{},{},{},{},{},span_});
                    if (self(self,node.children.back())) return true;
                    node.children.pop_back();
                    node.indices.pop_back();
                }
                return false;
            };
            if (current.is_product()) {
                node.kind=PatternKind::Product;
                return fields(current);
            }
            node.kind=PatternKind::Constructor;
            // A whole-subject fallback handles Err when prior arms have
            // already covered every Ok. The error payload can itself contain
            // another Result, so still probe the fields of the remaining tag.
            bool handles_error=false;
            if (&node==&root && current.is_result()) {
                node.variant=0;
                handles_error=!subject_useful(rows,&root,type,view);
            }
            for (std::uint32_t tag=0;tag<current.elements.size();++tag) {
                node.variant=tag;
                if (current.is_result() && current.fields[tag]=="Err" && !handles_error) {
                    if (subject_useful(rows,&root,type,view)) return true;
                } else if (fields(current.elements[tag])) return true;
            }
            return false;
        };
        return visit(visit,start);
    }
    // On success result_path leaves the selected probe in place. Its
    // last child is the field (or array prefix end) under investigation.
    // Describe only structural fields, never a nominal type's internals.
    static std::string result_detail(const PatternMatrix& rows,const Type& type,const ViewBounds* view,
                                     const TypedPattern& root,const TypedPattern& probe) {
        std::string path="value";
        auto* node=&probe;
        while (!node->children.empty()) {
            const auto& t=node->type;
            if (t.is_array()) path+="["+std::to_string(node->children.size()-1)+"]";
            else if (t.is_tuple()) path+="["+std::to_string(node->indices.back())+"]";
            else if (t.kind==TypeKind::Record) path+="."+t.fields[node->indices.back()];
            else if (t.is_result() || is_option(t)) path+="."+t.fields[*node->variant];
            else return {};
            if (!CoverageExample::fits(path.size())) return {};
            node=&node->children.back();
        }
        // A collection probe tests reachability, not the contents of
        // individual elements. In particular [] is not evidence of loss.
        if (node->type.is_collection()) return " Check elements of "+path+".";
        if (!node->type.is_result()) return {};
        if (node->variant && node!=&probe) path+="."+node->type.fields[*node->variant];
        std::string detail=path=="value"?"":" Check "+path+".";
        // Optional explanation has its own budget. A complex witness
        // must never replace a known E_MUST_USE with a coverage limit.
        try {
            Coverage replay(probe.span);
            replay.budget_=8192;
            CoverageExample example;
            if (replay.subject_useful(rows,&root,type,view,nullptr,&example)) {
                auto pattern=example.pattern();
                if (!pattern.empty()) detail+=" Possible input pattern: "+pattern+".";
            }
        } catch (const Diagnostic& d) {
            if (d.code!="E_LIMIT") throw;
        }
        return detail;
    }
    void check_array_gap(const PatternMatrix& rows,const Type& type,const ViewBounds* view,
                         TypedPattern& root,TypedPattern& node,const Span& at,std::size_t known_ok) {
        const auto first=*node.gap;
        const auto width=node.type.extent-node.children.size();
        if (first+width<=known_ok) return;
        const auto& element=node.type.elements.front();
        // Advance the prefix one slot at a time. The suffix stays anchored
        // at the far end, even when the last probe makes the gap empty.
        for (std::size_t i=first;i<first+width;++i) {
            node.children.insert(node.children.begin()+i,
                TypedPattern{PatternKind::Wildcard,element,{},{},{},{},{},{},at});
            node.gap=i+1;
            if (i<known_ok) continue;
            auto& probe=node.children[i];
            if (result_path(rows,type,view,root,probe,true)) {
                auto where=width==1?" at index "+std::to_string(first):
                    " at indices "+std::to_string(first)+" through "+std::to_string(first+width-1);
                if (width>1) where+=". Check index "+std::to_string(i);
                fail("E_MUST_USE","'*_' may skip Result elements"+where+"."+
                     result_detail(rows,type,view,root,probe)+
                     " Handle errors at this position in earlier cases or process each element in a loop",at);
            }
            probe={PatternKind::Wildcard,element,{},{},{},{},{},{},at};
        }
        // No synthetic element reads in lowering or subsequent rows.
        node.children.erase(node.children.begin()+first,node.children.begin()+first+width);
        node.gap=first;
    }
public:
    explicit Coverage(Span span):span_(std::move(span)) {}
    // A loop may skip only values with no Result obligations. Probe each
    // path to a Result independently with unrestricted siblings, e.g.
    // (_, Some(_)) for enumerate(Option[Result[T,E]]). No cross product
    // of sibling tags is needed. Collections stay opaque and conservative.
    void check_loop_result(const PatternMatrix& rows,const Type& type,const ViewBounds* view) {
        TypedPattern root{PatternKind::Wildcard,type,{},{},{},{},{},{},span_};
        if (result_path(rows,type,view,root,root,false))
            fail("E_MUST_USE","loop pattern may discard a Result on mismatch."+
                 result_detail(rows,type,view,root,root)+" Handle the result before filtering with a loop pattern",span_);
    }
    template<class ReportField>
    void check_discards(const PatternMatrix& rows,const Type& type,const ViewBounds* view,
                        TypedPattern& root,const MatchPattern& source,ReportField report_field) {
        if (!type.contains_result()) return;
        if (view && type.is_array() && !view->extents.empty() &&
            std::all_of(view->extents.begin(),view->extents.end(),[](auto n){return n==0;})) return;
        // A known Ok still carries obligations when its payload contains
        // another Result. This summary applies only to the whole subject.
        const auto known_ok=!view && type.is_array() && type.elements.front().is_result() &&
            !type.elements.front().type_arguments.front().contains_result()?proven_ok_prefix():0;
        auto handled=[](const TypedPattern& p) {
            return p.variant && !p.type.elements[*p.variant].contains_result();
        };
        auto visit=[&](auto&& self,TypedPattern& node,const MatchPattern& syntax) -> void {
            stack_.check();
            tick();
            if (handled(node)) return;
            if (node.kind==PatternKind::Wildcard && node.type.contains_result()) {
                if (&node==&root && known_ok && known_ok==type.extent) return;
                auto original=std::move(node);
                node=TypedPattern{PatternKind::Wildcard,original.type,{},{},{},{},{},{},original.span};
                if (result_path(rows,type,view,root,node,true,known_ok)) {
                    auto detail=result_detail(rows,type,view,root,node);
                    if (original.type.is_collection())
                        fail("E_MUST_USE","'_' may discard Result elements."+detail+
                             " Bind the collection and handle its elements or explicitly ignore it",original.span);
                    fail("E_MUST_USE","'_' may discard an unhandled Result."+detail+
                         (original.type.is_result() && node.children.empty()?" Match Ok and Err or bind the value and handle it explicitly":
                          " Bind the value and handle the nested Result explicitly"),original.span);
                }
                node=std::move(original);
            } else if (node.kind==PatternKind::Alternative) {
                if (std::all_of(node.children.begin(),node.children.end(),handled)) return;
                // A different choice must not make an excluded error look
                // reachable. Probe only the branch containing the wildcard.
                auto choices=std::move(node);
                for (std::size_t i=0;i<choices.children.size();++i) {
                    node=std::move(choices.children[i]);
                    self(self,node,syntax.children.at(i));
                    choices.children[i]=std::move(node);
                }
                node=std::move(choices);
            } else {
                if (!node.explicit_results_handled) for (std::size_t i=0;i<node.children.size();++i) {
                    if (&node==&root && known_ok && node.children[i].kind==PatternKind::Wildcard) {
                        auto position=node.gap && i>=*node.gap?type.extent-(node.children.size()-i):i;
                        if (position<known_ok) continue;
                    }
                    self(self,node.children[i],syntax.children.at(i));
                }
                if (node.gap && node.type.is_array() && syntax.name.empty() &&
                    (!view || &node!=&root) && node.type.contains_result() && node.children.size()<node.type.extent)
                    check_array_gap(rows,type,view,root,node,syntax.rest_span.value_or(syntax.span),
                                    &node==&root?known_ok:0);
                if (!syntax.rest) return;
                // Probe one omitted field at a time exactly like an explicit
                // wildcard. Keep sibling constraints, but never project the
                // omitted field in the lowered program.
                const auto& fields=node.variant?node.type.elements.at(*node.variant).elements:node.type.elements;
                std::vector<bool> used(fields.size());
                for (auto i:node.indices) used.at(i)=true;
                for (std::size_t i=0;i<fields.size();++i) {
                    if (used[i] || !fields[i].contains_result()) continue;
                    const auto& at=syntax.rest_span?*syntax.rest_span:syntax.span;
                    node.indices.push_back(static_cast<std::uint32_t>(i));
                    node.children.push_back({PatternKind::Wildcard,fields[i],{},{},{},{},{},{},at});
                    if (result_path(rows,type,view,root,node.children.back(),true))
                        report_field(node,i,at);
                    node.children.pop_back();
                    node.indices.pop_back();
                }
            }
        };
        visit(visit,root,source);
    }
    void require_reachable(const PatternMatrix& rows,const TypedPattern& pattern,const Type& type,
                           const ViewBounds* view,bool alternative=false) {
        if (subject_useful(rows,&pattern,type,view)) return;
        // A single arm can cover many subtrees or sequence lengths. Show
        // it once, in source order, regardless of traversal order.
        std::sort(covering_.begin(),covering_.end());
        covering_.erase(std::unique(covering_.begin(),covering_.end()),covering_.end());
        std::string message=alternative?"unreachable alternative pattern":"unreachable case";
        std::string noun=alternative?"alternative":"case";
        if (covering_.size()>1)
            message+=". "+std::to_string(covering_.size())+" earlier "+noun+"s together cover this pattern";
        std::vector<RelatedSpan> related;
        for (auto index:covering_) {
            auto label=covering_.size()==1?"this earlier "+noun+" covers the entire pattern":"covering "+noun;
            related.push_back({std::move(label),rows[index].cells.front()->span,RelatedSpan::Kind::PatternCoverage});
        }
        fail("E_PATTERN",std::move(message),pattern.span,std::move(related));
    }
    bool subject_useful(const PatternMatrix& rows,const TypedPattern* pattern,const Type& type,
                        const ViewBounds* view,std::optional<std::uint32_t>* uncovered=nullptr,
                        CoverageExample* example=nullptr) {
        example_=example;
        covering_.clear();
        if (type.is_integer() || type.is_char() || type.is_blob())
            return literal_useful(rows,pattern,type);
        if (!view && type.is_array() && type.elements.front().is_sum() &&
            type.elements.front().elements.size()==2) {
            auto result=prefix_useful(rows,pattern,type.extent);
            if (result && (!*result || !example)) return *result;
            covering_.clear();
            if (type.elements.front().is_result()) {
                if (auto projected=result_array_useful(rows,pattern,type)) return *projected;
            }
        }
        if (pattern && !rows.empty() && (!view || !type.is_array()) &&
            (type.is_product() || type.is_sum() || type.is_collection())) {
            if (auto filtered=matching_fields(rows,*pattern))
                return useful(*filtered,{{pattern}},{&type},uncovered);
        }
        if (!view || !type.is_array()) return useful(rows,{{pattern}},{&type},uncovered);
        auto logical=type;
        for (auto extent:view->extents) {
            logical.extent=extent;
            if (useful(rows,{{pattern}},{&logical})) return true;
        }
        return false;
    }
    bool useful(const PatternMatrix& source,const PatternRow& candidate,const PatternTypes& types,
                std::optional<std::uint32_t>* uncovered=nullptr) {
        // Only the final top-level query requests a witness. Recursive
        // payload checks must never replace it with an inner variant.
        tick();
        stack_.check();
        // An empty matrix proves usefulness immediately. When explaining
        // a constrained candidate, retain its remaining constructors too.
        const bool constrained=example_ && !std::all_of(candidate.cells.begin(),candidate.cells.end(),any);
        if (constrained && !CoverageExample::fits(types.size()))
            fail("E_LIMIT","pattern example too wide",span_);
        if (source.empty() && !constrained) {
            if (example_) example_->begin(types.size());
            // All cases may have guards, so no row guarantees coverage.
            if (uncovered && !types.empty() && types[0]->is_sum() && !types[0]->fields.empty()) *uncovered=0;
            return true;
        }
        // An empty row also covers the whole remaining product.
        for (const auto& row:source) if (std::all_of(row.cells.begin(),row.cells.end(),any)) {
            if (!example_) covering_.push_back(row.origin);
            return false;
        }
        if (source.empty() && any(candidate.cells.front())) {
            PatternRow tail{{candidate.cells.begin()+1,candidate.cells.end()}};
            if (!useful(source,tail,{types.begin()+1,types.end()})) return false;
            example_->push("_");
            return true;
        }
        if (!constrained) {
            if (auto result=flat_prefix(source,candidate,types)) {
                if (*result && example_ && !CoverageExample::fits(types.size())) example_->omit();
                return *result;
            }
        }
        auto* p=candidate.cells[0];
        const auto& type=*types[0];
        const bool alternative=p && p->kind==PatternKind::Alternative && !any(p);
        // A borrowed range can have a different extent from its backing
        // array. Keep those queries on the logical-length path.
        const bool composite=alternative && !example_ && (type.is_sum() || type.is_product() ||
            (type.is_collection() && types.size()>1));
        const bool choices=alternative &&
            (type.is_integer() || type.is_char() || type.is_blob()) &&
            std::all_of(p->children.begin(),p->children.end(),[](const TypedPattern& child) {
                return child.kind==PatternKind::Literal;
            });
        PatternMatrix matrix;
        const bool track_parents=composite || choices || (type.is_fixed_integer() && any(p));
        std::vector<std::size_t> parents;
        for (std::size_t i=0;i<source.size();++i) {
            expand(matrix,source[i]);
            if (track_parents) parents.resize(matrix.size(),i);
        }
        if (matrix.size()==source.size()) parents.clear();
        if (choices) return literal_branches(matrix,candidate,types,parents,p);
        if (composite) return composite_branches(source,matrix,candidate,types,parents);
        if (p && p->kind==PatternKind::Value) {
            auto possible=candidate; possible.cells[0]=nullptr;
            return useful(matrix,possible,types);
        }
        if (alternative) {
            auto row=candidate;
            for (const auto& child:p->children) { row.cells[0]=&child; if (useful(matrix,row,types)) return true; }
            return false;
        }
        if (type.is_collection()) return sequence_useful(matrix,candidate,types);
        if (!any(p)) {
            if (p->kind==PatternKind::Literal) return head_useful(matrix,candidate,types,{Head::Literal,0,&*p->literal});
            if (p->kind==PatternKind::Constructor) return head_useful(matrix,candidate,types,
                {Head::Variant,*p->variant,nullptr,&type.elements[*p->variant].elements});
            return head_useful(matrix,candidate,types,{Head::Product,0,nullptr,&type.elements});
        }
        if (type.is_sum()) {
            for (std::uint32_t i=0;i<type.elements.size();++i)
                if (head_useful(matrix,candidate,types,{Head::Variant,i,nullptr,&type.elements[i].elements})) {
                    if (uncovered) *uncovered=i;
                    return true;
                }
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
        const auto before_default=covering_.size();
        if (!head_useful(matrix,candidate,types,{Head::Default})) return false;
        if (!type.is_fixed_integer() || type.bits>=63) return true;
        if (matrix.size()<(std::uint64_t{1}<<type.bits)) return true;
        // Never reuse a proof from the speculative default branch.
        covering_.resize(before_default);
        return literal_branches(matrix,candidate,types,parents);
    }
};

class Resolver {
    compiler_stack::Guard stack_;
    std::optional<RelatedSpan> return_gap_;
    static std::string uncovered_case(const Type& type,std::optional<std::uint32_t> index,
                                      const CoverageExample& example) {
        if (index && inferred_errors(type))
            return "match does not cover every error of type "+type.type_arguments.at(*index).display();
        auto pattern=example.pattern();
        if (index) {
            const auto& variant=type.fields.at(*index);
            auto text="match may miss values of variant '"+variant+"'";
            if (!pattern.empty() && pattern!=variant && pattern!=variant+"(_)")
                text+=" (example pattern: "+pattern+")";
            return text;
        }
        return pattern.empty()?std::string{}:"match does not guarantee coverage of pattern "+pattern;
    }
    ConstantCalls* constant_calls_{};
    bool constant_initializer_=false;
    Limits limits_;
    const Signatures& signatures_;
    const SourceNamespaces* namespaces_;
    ResolvedFunction output_;
    Signatures& dependencies_;
    NameLookups& name_lookups_;
    std::unordered_map<std::string, std::vector<LocalId>> bindings_;
    // A named generic function has no runtime environment. Bind its resolved
    // identity once, but specialize independently at each use. The LocalId
    // participates in lexical shadowing only, never in value reads or captures.
    struct GenericAlias {
        std::string target;
        TypeArguments prefix;
        Span declaration;
        std::string spelling;
        TypeArguments arguments(const Expr& use) const {
            if (prefix.empty()) return use.specialization;
            if (use.specialization.empty()) return prefix;
            auto types=prefix.values();
            const auto& rest=use.specialization.values();
            types.insert(types.end(),rest.begin(),rest.end());
            return TypeArguments(std::move(types));
        }
    };
    std::map<LocalId,GenericAlias> aliases_;
    std::map<LocalId,numeric::BitBound> bit_bounds_;
    std::optional<numeric::BitBound> bit_bound(Expression& source) const {
        if (source.kind==ExprKind::Name && source.local) {
            auto found=bit_bounds_.find(*source.local);
            if (found!=bit_bounds_.end()) return found->second;
        }
        const bool chain=source.kind==ExprKind::Chain;
        auto last=chain?source.steps.back().kind:source.kind;
        if (last==ExprKind::Shr) {
            const auto& count=source.args.back();
            if (count.kind==ExprKind::Literal && count.literal)
                return numeric::shift_bound(source.type,*count.literal);
        }
        if (source.type.kind==TypeKind::Unsigned) {
            auto operand=[&](Expression& e) {
                if (e.kind==ExprKind::Literal && e.literal)
                    return numeric::BitBound{e.literal->bits.getActiveBits(),false};
                return bit_bound(e).value_or(numeric::BitBound{e.type.bits,false});
            };
            if (last==ExprKind::Cast && source.args[0].type.kind==TypeKind::Unsigned &&
                source.args[0].type.bits<=source.type.bits)
                return operand(source.args[0]);
            if (last==ExprKind::BitOr) {
                auto bound=operand(source.args.front());
                for (std::size_t i=1;i<source.args.size();++i)
                    bound=bound.joined(operand(source.args[i]));
                return bound;
            }
            if (last==ExprKind::Shl) {
                auto bound=operand(source.args.front());
                for (std::size_t i=1;i<source.args.size();++i) {
                    auto& count=source.args[i];
                    if (count.kind!=ExprKind::Literal || !count.literal) return std::nullopt;
                    if (chain && source.steps[i-1].kind==ExprKind::Shr) {
                        auto right=numeric::shift_bound(source.type,*count.literal);
                        if (!right) return std::nullopt;
                        bound=*right;
                    } else {
                        auto left=numeric::left_count(source.type,*count.literal);
                        if (!left) return std::nullopt;
                        bound=bound.shifted_left(*left,source.type.bits);
                    }
                }
                return bound;
            }
        }
        auto mask=[](const Expression& e) -> std::optional<numeric::BitBound> {
            if (e.kind==ExprKind::Literal && e.literal) return numeric::mask_bound(*e.literal);
            return std::nullopt;
        };
        if (source.kind==ExprKind::BitAnd) {
            auto left=mask(source.args[0]),right=mask(source.args[1]);
            // Emit the pure mask in the AND's block even if the other operand branches.
            if (left && (!right || *left<*right)) {
                std::swap(source.args[0],source.args[1]);
                return left;
            }
            return right;
        }
        if (source.kind==ExprKind::Chain && source.steps.back().kind==ExprKind::BitAnd)
            return mask(source.args.back());
        return std::nullopt;
    }
    const GenericAlias* generic_alias(const std::string& name) const {
        if (aliases_.empty()) return nullptr;
        auto binding=bindings_.find(name);
        if (binding==bindings_.end()) return nullptr;
        auto alias=aliases_.find(binding->second.back());
        return alias==aliases_.end()?nullptr:&alias->second;
    }
    // Only a failed comparison with a slot fixed by this binding is
    // evidence. A shape mismatch or a type added at the call site is not.
    std::vector<RelatedSpan> binding_origin(const Expr& input,const Signature& sig,
                                            const std::string& target,const ArgumentInference& evidence) const {
        if (!evidence.conflict || input.specialization.empty()) return {};
        const auto* alias=generic_alias(input.name);
        auto slot=*evidence.conflict;
        if (!alias || alias->target!=target || slot>=alias->prefix.size()) return {};
        return {{"binding '"+input.name+"' fixes '"+sig.type_parameters.at(slot)+
                 "' to "+alias->prefix[slot].display(),alias->declaration}};
    }
    void bind_alias(const std::string& name,GenericAlias alias) {
        auto id=bind(name,Type::unit(),false,alias.declaration);
        aliases_.emplace(id,std::move(alias));
    }
    bool generic_binding(const Stmt& statement) {
        const auto& value=statement.expressions.front();
        if (value.argument_mode!=ParameterMode::Value || !value.owner_specialization.empty() ||
            value.literal || value.target || value.slice_mask || value.joins.checked ||
            !value.labels.empty() || !value.label_spans.empty() || !value.lambda_parameters.empty() ||
            !value.steps.empty()) return false;
        std::string target,spelling=value.name;
        TypeArguments prefix=value.specialization;
        if (value.kind==ExprKind::Name && value.args.empty()) {
            if (auto prior=generic_alias(value.name)) {
                target=prior->target;
                spelling=prior->spelling;
                prefix=prior->arguments(value);
            } else {
                if (bindings_.contains(value.name)) return false;
                target=visible_name(value.name,value.span);
            }
        } else if (value.kind==ExprKind::Field) {
            auto path=namespace_path(value);
            if (!path) return false;
            spelling=path->name;
            target=visible_name(spelling,*path->first_member);
            if (target==spelling) return false;
        } else return false;
        auto found=signatures_.find(target);
        if (found==signatures_.end()) return false;
        const auto& sig=found->second;
        if (sig.constructor || sig.receiver || sig.owner_parameters || sig.missing ||
            sig.result.returns_reader() || prefix.size()>=sig.type_parameters.size()) return false;
        for (const auto& type:prefix.values()) check_type(type,limits_,value.span);
        consult(found->first,sig,false);
        if (output_.cell_output && scopes_.size()==1)
            output_.cell_output->aliases.push_back({statement.name,found->first,spelling,prefix,statement.span,sig.type_parameters});
        bind_alias(statement.name,{found->first,std::move(prefix),statement.span,std::move(spelling)});
        return true;
    }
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
    std::optional<bool> loop_has_break_; // disengaged outside a loop
    std::size_t defer_depth_{};
    // Failed inference probes still observe inputs that may change the next
    // resolution. Roll back their products, including specialization requests.
    std::vector<std::string> speculative_specializations_;
    std::size_t speculative_{};
    std::size_t requested_nodes_{};
    ArgumentMemo* argument_memo_{};
    const detail::CallbackBounds* callback_bounds_{};
    std::map<std::string,std::uint32_t> length_values_;
    ArgumentFacts* shared_facts(const TypeArguments& args) {
        if (!argument_memo_ || args.empty()) return nullptr;
        auto owner=args.storage();
        if (owner.use_count()<2) return nullptr;
        return &(*argument_memo_)[owner];
    }
    std::size_t conformance_work_{};
    class Attempt {
        Resolver& owner_;
        std::size_t start_,locals_,references_,nested_,nested_count_,origins_;
        bool had_lambda_exit_,done_{};
    public:
        explicit Attempt(Resolver& owner):owner_(owner),start_(owner.speculative_specializations_.size()),locals_(owner.output_.locals.size()),
            references_(owner.output_.reference_effects.size()),nested_(owner.output_.nested.size()),
            nested_count_(owner.output_.nested_count),origins_(owner.origin_nodes_.size()),
            had_lambda_exit_(owner.lambda_exit_.has_value()) { ++owner_.speculative_; }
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
            owner_.bit_bounds_.erase(owner_.bit_bounds_.lower_bound(locals_),owner_.bit_bounds_.end());
            owner_.aliases_.erase(owner_.aliases_.lower_bound(locals_),owner_.aliases_.end());
            owner_.output_.locals.erase(owner_.output_.locals.begin()+locals_,owner_.output_.locals.end());
            owner_.origin_nodes_.resize(origins_);
            if (!had_lambda_exit_) owner_.lambda_exit_.reset();
            if (owner_.local_origins_.size()>locals_) owner_.local_origins_.resize(locals_);
            owner_.output_.reference_effects.resize(references_);
            owner_.output_.nested.resize(nested_);owner_.output_.nested_count=nested_count_;
            --owner_.speculative_;
        }
    };
public:
    Resolver(const Definition& def,const Signatures& signatures,Limits limits,const SourceNamespaces* namespaces=nullptr,
             Resolver* parent=nullptr,ArgumentMemo* memo=nullptr,const detail::CallbackBounds* bounds=nullptr)
        : limits_(limits), signatures_(signatures),namespaces_(namespaces),
          output_{def.name, signature(def, limits), {}, {}, {}, def.span},
          dependencies_(parent?parent->dependencies_:output_.dependencies),
          name_lookups_(parent?parent->name_lookups_:output_.name_lookups) {
        argument_memo_=parent?parent->argument_memo_:memo;
        callback_bounds_=parent?parent->callback_bounds_:bounds;
        length_values_=parent?parent->length_values_:def.length_values;
        output_.effect_span=def.effect_span;
        output_.entry_attribute=def.entry_attribute;
        output_.implicit_script=def.implicit_script;
        output_.imported_entry=def.imported_entry;
        if (def.cell_mutability) output_.cell_output.emplace();
        for (std::size_t i=0;i<def.parameters.size();++i) {
            const auto& p=def.parameters[i];
            const auto name=is_byte_range(p.type)?"<range:"+p.name+">":p.name;
            auto id=bind(name,p.type,def.cell_mutability?def.cell_mutability->at(i):p.mode==ParameterMode::Inout,p.span);
            if (p.type.is_reader()) {
                if (p.mode!=ParameterMode::Inout) fail("E_ACCESS","a Reader parameter requires inout",p.span);
                readers_.emplace(id,ReaderBinding{!p.type.type_arguments[0].is_text()?ExprKind::FilesChunks:ExprKind::FilesTextChunks,false});
            }
        }
        // Preserve the parameter prefix. Only the bounded owner is visible to source code.
        for (LocalId i=0;i<def.parameters.size();++i) {
            const auto& p=def.parameters[i];
            if (!is_byte_range(p.type)) continue;
            if (p.mode!=ParameterMode::Borrow || p.type!=byte_range_type())
                fail("E_ACCESS","expected a borrowed byte range parameter",p.span);
            auto owner=bind(p.name,Type::bytes(),false,p.span);
            auto first=bind("<begin:"+p.name+">",Type::natural(64),false,p.span);
            auto count=bind("<length:"+p.name+">",Type::natural(64),false,p.span);
            output_.locals[owner].view=ViewBounds{first,count};
            output_.range_parameters.emplace_back(i,owner);
        }
        for (const auto& alias:def.cell_aliases) {
            if (!def.cell_mutability) fail("E_HIR","generic cell binding outside REPL",def.span);
            auto found=signatures_.find(alias.target);
            if (found==signatures_.end() || found->second.constructor || found->second.receiver ||
                found->second.owner_parameters || found->second.result.returns_reader() ||
                alias.prefix.size()>=found->second.type_parameters.size() ||
                (alias.spelling!=alias.target && (!namespaces_ || namespaces_->lookup(alias.spelling,def.span)!=alias.target)))
                fail("E_REPL_RELOAD","incompatible generic function for '"+alias.name+"'; restore it or use :drop "+alias.name,alias.span);
            bind_alias(alias.name,{alias.target,alias.prefix,alias.span,alias.spelling});
        }
        for (const auto& [index,binding]:def.numbered_parameters) {
            auto source=static_cast<LocalId>(binding.first);
            numbering_.emplace(index,Numbering{source,source+1,binding.second});
            numbered_sources_.emplace(source,def.parameters[index].span);
        }
    }

    Value fold_constant(const Constant& decl,ConstantCalls& calls) {
        constant_calls_=&calls;
        constant_initializer_=true;
        auto result=[&]() -> Expression {
            if (!decl.block) return expr(decl.initializer,1,decl.annotation?&*decl.annotation:nullptr);
            if (decl.block->kind!=StmtKind::Match || decl.block->match_mode!=MatchMode::Val)
                fail("E_HIR","invalid constant value block",decl.span);
            auto [block,falls]=match(*decl.block,1);
            if (!falls || !block.local) fail("E_CONST","constant block must produce a value",decl.span);
            auto value=local_value(*block.local,decl.span);
            output_.body.push_back(std::move(block));
            return value;
        }();
        if (decl.annotation) expect(result.type,*decl.annotation,result.span);
        const auto& t=result.type;
        if (t==Type::unit() || t.contains_callable() || t.contains_shared() || t.contains_reader())
            fail("E_CONST","constant requires a value without identities, callables or readers",decl.span);
        if (result.kind==ExprKind::Literal) return *result.literal;
        // Use the ordinary checked MIR operations and short-circuit semantics.
        // Verify the whole reachable graph before executing any instruction.
        // The synthetic root has an empty effect bound, including on paths
        // skipped at run time by a conditional or short circuit.
        output_.signature.result=t;
        output_.signature.effect_upper=EffectMask{};
        output_.body.push_back({StmtKind::Return,{},{std::move(result)},{},{},decl.span});
        Module module;
        auto emit=[&](ResolvedFunction& function,bool close) {
            calls.specialize(function.specializations,limits_);
            check_access(function,signatures_,function.dependencies);
            check_must_use(function,function.dependencies,close);
            const auto first=module.functions.size();
            lower_bundle(function,module.functions,limits_.cleanup_expansion);
            for (auto i=first;i<module.functions.size();++i) calls.include(module.functions[i]);
        };
        emit(output_,false);
        for (std::size_t i=0;calls.next(i);++i) {
            const auto& def=*calls.pending[i];
            Resolver body(def,signatures_,limits_,namespaces_);
            body.constant_calls_=&calls;
            auto function=body.run(def);
            emit(function,def.resource_close);
        }
        module.effect_requirements=calls.program.take_effect_requirements();
        auto verified=VerifiedModule::verify(std::move(module),limits_.mir);
        try {
            return interpret_constant(verified,output_.name,limits_.mir.bigint_bits);
        } catch (const Diagnostic& failure) {
            auto related=failure.related;
            for (auto& note:related)
                if (note.label==detail::CallTrace::label(false) || note.label==detail::CallTrace::label(true))
                    note.kind=RelatedSpan::Kind::ConstantCall;
            auto context="while evaluating "+constant_label(decl);
            if (!related.empty() && related.back().kind==RelatedSpan::Kind::ConstantCall &&
                related.back().label==detail::CallTrace::label(false)) {
                // The outermost call is the initializer itself. Show it once.
                related.back().label=std::move(context);
                related.back().kind=RelatedSpan::Kind::Note;
            } else if (related.empty() || related.back().kind!=RelatedSpan::Kind::ConstantCall) {
                throw Diagnostic(failure.code,failure.what()+std::string(" ")+context,failure.span,std::move(related));
            } else related.push_back({std::move(context),decl.span});
            throw Diagnostic(failure.code,failure.what(),failure.span,std::move(related));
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
            std::vector<RelatedSpan> related;
            if (return_gap_ && !body.empty() && body.back().kind==StmtKind::Match && body.back().span==return_gap_->span)
                related.push_back(std::move(*return_gap_));
            fail("E_RETURN","not all normal paths return "+expected,def.span,std::move(related));
        }
        if (output_.cell_output) {
            auto& cell=*output_.cell_output;
            if (!body.empty() && body.back().kind==StmtKind::Evaluate) {
                cell.display=std::move(body.back().expressions.front());
                body.pop_back();
            }
            cell.bindings=std::move(scopes_.front());
            if (!aliases_.empty())
                std::erase_if(cell.bindings,[&](LocalId id){return aliases_.contains(id);});
            std::vector<Type> fields{cell.display?cell.display->type:Type::unit()};
            for (auto id:cell.bindings) {
                const auto& local=output_.locals[id];
                if (local.type.contains_result())
                    fail("E_REPL_STATE",cell_result_message(local.type),local.span);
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
    enum class LambdaUse { Ordinary, Task, CollectErrors, PropagatedStage };
    ResolvedFunction inferred_lambda_body(const Expr& body,const Type* hint,LambdaUse use) {
        task_boundary_=use==LambdaUse::Task;
        if (hint && hint->is_result()) callback_result_hint_=hint;
        // A pipeline stage or generic callback can have fully known inputs
        // while its result must still be inferred from its body.
        inferring_lambda_=true;
        // A propagated stage knows its success type before its wrapper.
        // Allow both Result and Option until the body establishes one.
        if (use==LambdaUse::PropagatedStage) lambda_return_=LambdaReturn::Open;
        else if (use==LambdaUse::Ordinary) {
            if (!hint || hint->kind==TypeKind::GenericParam) lambda_return_=LambdaReturn::Open;
            else if (is_option(*hint)) lambda_return_=LambdaReturn::Option;
        }
        if (use==LambdaUse::PropagatedStage) propagation_hint_=hint;
        auto value=expr(body,1,use==LambdaUse::CollectErrors || use==LambdaUse::PropagatedStage?hint:nullptr);
        if (lambda_exit_ && lambda_exit_->result && !value.type.is_result())
            fail("E_INFER","lambda uses local '?' on Result but returns "+value.type.display()+
                 ". Return Ok(value) on success or handle the error with match",lambda_exit_->site,
                 {{"lambda result inferred here",value.span}});
        if (lambda_exit_ && !lambda_exit_->result && !is_option(value.type))
            fail("E_PROPAGATE","local ? on Option requires the lambda to return Option, found "+value.type.display()+
                 ". Return Some(value) on success or handle None with match",lambda_exit_->site,
                 {{"lambda result inferred here",value.span}});
        output_.signature.result=value.type;
        output_.body.push_back({StmtKind::Return,{}, {std::move(value)}, {},{},body.span});
        if (inferred_boundary() || (lambda_exit_ && lambda_exit_->result)) infer_boundary_result();
        return std::move(output_);
    }
private:
    const Type* callback_result_hint_{};
    // Only the immediate operand of '?' has a convertible error channel.
    const Type* propagation_hint_{};
    bool packing_sequence_{};
    bool task_boundary_{};
    bool inferring_lambda_{};
    enum class LambdaReturn { Unavailable, Open, Option };
    LambdaReturn lambda_return_{LambdaReturn::Unavailable};
    struct LambdaExit { bool result; Span site; };
    std::optional<LambdaExit> lambda_exit_;
    bool open_lambda() const { return !local_block_ && lambda_return_==LambdaReturn::Open; }
    const Stmt* local_block_{};
    const Type& return_type() const {return local_block_?*local_block_->annotation:output_.signature.result;}
    RelatedSpan propagation_target() const {
        return {std::string(local_block_?"nearest do block":"enclosing function")+" returns "+return_type().display(),
                local_block_?local_block_->span:output_.span};
    }
    bool accepts_transposed_error(const Type& cause,const Span& at) {
        if (inferred_boundary()) {
            if (!callback_result_hint_) return true;
            const auto& hint=callback_result_hint_->type_arguments[1];
            if (symbolic(hint)) return hint.kind==TypeKind::GenericParam;
        }
        const auto& target=callback_result_hint_ && !local_block_?*callback_result_hint_:return_type();
        if (!target.is_result()) return false;
        // A hint must obey the same enum/list conversions as a real '?'.
        // An ambiguous variant still requires a user decision.
        bool missing=false;
        try { adapt_error(cause,target.type_arguments[1],at,&missing); }
        catch (const Diagnostic& d) {
            if (d.code!="E_PROPAGATE") throw;
            return false;
        }
        return !missing;
    }
    void check_propagation_operand(const Type& operand,const Span& at,const Type* expected) {
        if (open_lambda()) {
            if (!is_option(operand) && !operand.is_result())
                fail("E_PROPAGATE","postfix ? requires Option or Result, found "+operand.display(),at);
            if (!lambda_exit_) lambda_exit_=LambdaExit{operand.is_result(),at};
            else if (lambda_exit_->result!=operand.is_result())
                fail("E_PROPAGATE","cannot propagate both Option and Result from one lambda. Choose an error for None with .ok_or(error)? or use match",
                     at,{{"other propagation in this lambda",lambda_exit_->site}});
            return;
        }
        if (option_boundary()) {
            const bool inferred=!local_block_ && lambda_return_==LambdaReturn::Option;
            if (is_option(operand)) {
                if (inferred && !lambda_exit_) lambda_exit_=LambdaExit{false,at};
                return;
            }
            auto message="postfix ? requires Option, not "+operand.display();
            if (operand.is_result() && is_option(operand.type_arguments[0]) &&
                expected && expected->is_result() &&
                expected->type_arguments[0]==operand.type_arguments[0].type_arguments[0] &&
                expected->type_arguments[1]==operand.type_arguments[1])
                message+=". Use .transpose()? to return None and keep the inner Result for handling";
            else if (operand.is_result()) message+=". Handle Ok and Err with match to preserve the error, or use .ok()? to discard it";
            auto target=inferred?RelatedSpan{"lambda must return Option",output_.span}:propagation_target();
            fail("E_PROPAGATE",std::move(message),at,{std::move(target)});
        }
        if (operand.is_result()) return;
        auto message="postfix ? requires Result, not "+operand.display();
        std::vector<RelatedSpan> related;
        if (is_option(operand)) {
            if (inferred_boundary() || return_type().is_result()) {
                const auto& inner=operand.type_arguments[0];
                if (inner.is_result() && expected && is_option(*expected) &&
                    expected->type_arguments[0]==inner.type_arguments[0] &&
                    accepts_transposed_error(inner.type_arguments[1],at))
                    message+=". Use .transpose()? to propagate Err and keep None as an optional value";
                else if (inner.is_result() && (!expected || inner!=*expected))
                    message+=". Handle None and the inner Result with match";
                else if (!local_block_ && (output_.implicit_script || output_.cell_output)) {
                    message+=output_.implicit_script?" at script level":" at the top level of a REPL cell";
                    message+=". Choose an error for None with .ok_or(error)? or use ? inside a 'do -> Option[T]:' block to keep None local";
                }
                else message+=". Choose an error for None with .ok_or(error)? or .ok_or_else(() => error)?";
                if (!inferred_boundary()) related.push_back(propagation_target());
            } else {
                message+=". Handle Some and None with match or use .value_or(default_value) or .value_or_else(() => default_value)";
                if (!inferring_lambda_ || local_block_) related.push_back(propagation_target());
            }
        }
        fail("E_PROPAGATE",std::move(message),at,std::move(related));
    }
    bool option_boundary() const {
        return (!local_block_ && lambda_return_!=LambdaReturn::Unavailable) ||
               (!inferred_boundary() && is_option(return_type()));
    }
    [[noreturn]] static void missing_lambda_error(const Span& span) {
        fail("E_INFER","lambda uses local '?'. Provide a result context that establishes its Result error type",span);
    }
    void check_propagation_target(const Span& span) const {
        if (inferred_boundary() || return_type().is_result() || option_boundary()) return;
        if (local_block_)
            fail("E_PROPAGATE","postfix ? targets the nearest do block, which returns "+return_type().display()+" instead of Result",span,{propagation_target()});
        if (inferring_lambda_) missing_lambda_error(span);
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
    std::optional<std::uint32_t> collected_error(const Type& actual,const Type& element,const Span& at,bool closing,bool* missing=nullptr) {
        if (actual==element) return {};
        const auto code=closing?"E_INTERFACE":"E_PROPAGATE";
        const auto& builtin=TypeResolver::builtin_enums();
        std::optional<std::uint32_t> tag;
        if (element.is_sum() && std::none_of(builtin.begin(),builtin.end(),[&](const auto& decl){return decl.name==element.nominal;})) {
            observe_signature("<enum:"+element.nominal+">");
            std::vector<std::uint32_t> matches;
            for (std::uint32_t i=0;i<element.elements.size();++i) {
                const auto& fields=element.elements[i].elements;
                if (fields.size()==1 && fields.front()==actual) matches.push_back(i);
            }
            if (matches.size()>1) {
                auto message="ambiguous error "+actual.display()+" in "+element.display()+" because ";
                if (matches.size()==2) message+="both ";
                for (std::size_t n=0;n<matches.size();++n) {
                    if (n) message+=n+1==matches.size()?" and ":", ";
                    message+=element.fields[matches[n]];
                }
                message+=" match. Select a variant explicitly";
                if (closing) fail(code,std::move(message),at);
                fail(code,message+" with .map_error(...) before ?",at,{propagation_target()});
            }
            if (!matches.empty()) tag=matches.front();
        }
        if (!tag) {
            if (missing) { *missing=true;return {}; }
            auto message="cannot propagate error type "+actual.display()+" into "+element.display()+
                ". Expected an exact match or a unique single-field error variant";
            if (closing) fail(code,std::move(message),at);
            fail(code,message+". Convert the error with .map_error(...) before ? or handle it with match",
                 at,{propagation_target()});
        }
        return tag;
    }
    std::optional<std::uint32_t> adapt_error(const Type& actual,const Type& target,const Span& at,bool* missing=nullptr) {
        if (actual==target) return {};
        const auto& element=target.is_list()?target.elements[0]:target;
        if (inferred_errors(actual)) {
            for (const auto& cause:actual.type_arguments)
                if (cause!=target) collected_error(cause,element,at,false,missing);
            return {};
        }
        return collected_error(actual,element,at,false,missing);
    }
    std::optional<std::uint32_t> propagated_error(const Type& actual,const Span& at) {
        if (inferred_boundary() || open_lambda()) return {};
        return adapt_error(actual,return_type().type_arguments[1],at);
    }
    bool inferred_boundary() const {
        return !local_block_ && (pending_result(output_.signature.result) || task_boundary_ || callback_result_hint_ || output_.implicit_script || output_.cell_output.has_value());
    }
    void expect_return(const Type& value,const Type& target,const Span& at,const Span* origin=nullptr) {
        if (!pending_result(target)) return expect(value,target,at,origin);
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
        // Only a free error slot can combine the tail call with earlier
        // exits. An explicit constructor or callback error stays binding.
        const bool open_error=open_lambda() || (callback_result_hint_ &&
            callback_result_hint_->type_arguments[1].kind==TypeKind::GenericParam);
        const bool infer_tail=open_error && output_.signature.result.is_result() &&
            output_.body.front().expressions.front().kind!=ExprKind::VariantConstruct;
        bool missing=false;
        auto returned=[&](Expression& value) {
            if (!pending_result(value.type)) errors.add(value.type.type_arguments.at(1),value.span);
            else if (value.kind!=ExprKind::VariantConstruct || value.index!=0)
                fail("E_INFER","cannot infer this return expression; specify Result[T, E]",value.span);
            returns.push_back(&value);
        };
        auto expression=[&](auto&& self,Expression& e)->void {
            for (auto& arg:e.args) self(self,arg);
            if (e.kind!=ExprKind::Propagate || !e.args.at(0).type.is_result()) return;
            const auto& candidate=e.args.at(0).type.type_arguments.at(1);
            const auto& result=output_.signature.result;
            if (callback_result_hint_ || open_lambda() || (task_boundary_ && result.is_result() && result.type_arguments[1].is_list())) {
                if (!result.is_result()) fail("E_PROPAGATE","lambda must return Result to propagate errors",e.span);
                e.index=adapt_error(candidate,result.type_arguments[1],e.span,infer_tail?&missing:nullptr);
                if (infer_tail) uses.push_back(&e);
                return;
            }
            if (uses.empty()) origin=e.span;
            errors.add(candidate,e.span);
            uses.push_back(&e);
        };
        const Expression* unused_call=nullptr;
        auto statements=[&](auto&& self,std::vector<Statement>& body,bool in_defer)->void {
            for (auto& stmt:body) {
                if (stmt.kind==StmtKind::LocalBlock) continue;
                if (named && !in_defer && !unused_call && stmt.kind==StmtKind::Evaluate) {
                    const auto& value=stmt.expressions.at(0);
                    if (value.type.is_result() && value.type.type_arguments[0]==Type::unit() &&
                        !pending_result(value.type)) unused_call=&value;
                }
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
                self(self,stmt.body,in_defer || stmt.kind==StmtKind::Defer);self(self,stmt.alternate,in_defer);
                for (auto& arm:stmt.cases) {
                    if (arm.guard) expression(expression,*arm.guard);
                    self(self,arm.body,in_defer);
                    if (arm.value) expression(expression,*arm.value);
                }
            }
        };
        statements(statements,output_.body,false);
        if (output_.cell_output && output_.cell_output->display)
            expression(expression,*output_.cell_output->display);
        if (infer_tail) {
            // Preserve a compatible enum or list, including its existing
            // conversion tags. Otherwise recompute all tags for the union.
            if (!missing) return;
            returned(output_.body.front().expressions.front());
            for (auto* use:uses) {
                use->index.reset();
                errors.add(use->args[0].type.type_arguments[1],use->span);
            }
        }
        if (named && errors.members.empty()) {
            // A discarded Result is never implicit evidence for inference.
            // Point out the omitted propagation before the generic advice.
            if (unused_call)
                fail("E_INFER","no error type to infer. Append ? to propagate errors of type "+
                     unused_call->type.type_arguments[1].display()+". If handled locally, specify Result[T, E] or return T directly",
                     unused_call->span,{{"this function needs an error type for Result[T]",output_.span}});
            fail("E_INFER","no error type to infer; return the success type directly or specify Result[T, E]",output_.span);
        }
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
            if (named || infer_tail) {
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
    const std::size_t expression_capacity_=expression_capacity(limits_);
    void depth(std::size_t value, const Span& span) const {
        stack_.check();
        if (value > limits_.nesting) fail("E_LIMIT", "HIR nesting budget exceeded", span);
    }
    LocalId bind(const std::string& name, Type type, bool mut, const Span& span) {
        if (name.empty() || name == "_") fail("E_NAME", "binding requires a name in this fragment", span);
        if ((output_.implicit_script || output_.cell_output) && scopes_.size()==1 &&
            signatures_.contains(constant_key(visible_name(name,span))))
            fail("E_NAME","binding conflicts with constant '"+name+"'",span);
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
        if (aliases_.contains(id))
            fail("E_INFER","generic function '"+output_.locals[id].name+"' needs a concrete function type here",at);
        check_source_available(id,at);
        if (numbering_.contains(id))
            fail("E_ACCESS","a scoped enumeration requires next(), for or an inout Input parameter",at);
        const auto& local=output_.locals[id];
        if (readers_.contains(id))
            fail("E_ACCESS","scoped reader '"+local.name+"' can only be used with next(), for or an inout Reader or Input parameter",at,
                 {{"reader bound here",local.span}});
        if (local.view && local.type==Type::bytes())
            fail("E_ACCESS","borrowed byte range '"+local.name+"' cannot escape its scope; use .to_bytes() for an owned value",at,
                 {{"byte range bound here",local.span}});
        if (local.view)
            fail("E_ACCESS","borrowed rest '"+local.name+"' is limited to this case; use indexing, iteration or explicit materialization",at,
                 {{"rest bound here",local.span}});
    }
    LocalId lookup(const std::string& name, const Span& span) const {
        auto it = bindings_.find(name);
        if (it==bindings_.end()) {
            SpellingHint hint(name);
            for (const auto& [candidate,stack]:bindings_) {
                const auto id=stack.back();
                if (aliases_.contains(id) || numbering_.contains(id) || readers_.contains(id) ||
                    numbered_sources_.contains(id) || output_.locals[id].view) continue;
                hint.consider(candidate);
            }
            if (output_.cell_output) throw UnknownCellBinding(name,span,std::move(hint));
            fail("E_NAME","unknown local binding '"+name+"'"+hint.suffix(),span);
        }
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
    std::string visible_callee(const Expr& call) {
        // Only a qualified lookup can diagnose an unknown module member.
        // Avoid copying the source path on ordinary unqualified calls.
        if (namespaces_ && call.name.find('.')!=std::string::npos)
            return visible_name(call.name,call.module_member_span());
        return visible_name(call.name,call.span);
    }
    struct NamespacePath {
        std::string name;
        const Span* first_member;
    };
    std::optional<NamespacePath> namespace_path(const Expr& expr,bool allow_specialized_owner=false) const {
        if (!namespaces_) return {};
        std::vector<std::string_view> suffix;
        const auto* node=&expr;
        const Span* first_member=nullptr;
        while (node->kind==ExprKind::Field && node->args.size()==1) {
            first_member=&node->span;
            suffix.push_back(node->name);
            node=&node->args[0];
            if (!node->specialization.empty() && (!allow_specialized_owner || node!=&expr.args.front())) return {};
        }
        if (node->kind!=ExprKind::Name || bindings_.contains(node->name)) return {};
        auto name=node->name;
        for (auto part=suffix.rbegin();part!=suffix.rend();++part) {name+='.';name+=*part;}
        return NamespacePath{std::move(name),first_member};
    }
    std::optional<Expression> constant_value(const std::string& name,const Expr& input) {
        auto found=signatures_.find(constant_key(name));
        if (found==signatures_.end() && constant_calls_ && constant_calls_->constants.contains(constant_key(name)))
            throw RequiredDeclaration{constant_key(name),input.span};
        if (found==signatures_.end()) return {};
        if (!input.specialization.empty() || !input.owner_specialization.empty())
            fail("E_CONST","constants cannot be specialized",input.span);
        consult(found->first,found->second,false);
        return Expression{ExprKind::Literal,found->second.result,{},{},{},found->second.constant,input.span};
    }
    Signatures::const_iterator observe_signature(const std::string& name) {
        auto found=signatures_.find(name);
        if (found!=signatures_.end()) consult(name,found->second,false);
        else {Signature missing;missing.missing=true;dependency(name,std::move(missing));}
        return found;
    }
    const Signature* field_restriction(const Type& owner,const std::string& name,const Span& at) {
        if (owner.kind!=TypeKind::Struct) return nullptr;
        // Record absence as well, so making a field module-only invalidates
        // readers in an existing compiler session.
        if (constant_calls_ && !signatures_.contains(owner.nominal))
            constant_calls_->request(owner.nominal,at);
        auto rule=observe_signature(module_field_key(owner.nominal,name));
        if (rule==signatures_.end() || rule->second.contract_domain==at.file) return nullptr;
        return &rule->second;
    }
    [[noreturn]] void unknown_field(const Type& owner,const std::string& name,const Span& at,bool write) {
        SpellingHint hint(name);
        for (std::size_t i=0;i<owner.fields.size();++i) {
            if (write && (owner.kind!=TypeKind::Struct || !owner.mutable_fields[i])) continue;
            const auto& field=owner.fields[i];
            if (hint.accepts(field) && !field_restriction(owner,field,at)) hint.consider(field);
        }
        fail("E_FIELD","type "+owner.display()+" has no field '"+name+"'"+hint.suffix(),at);
    }
    void field_access(const Type& owner,const std::string& name,const Span& at,bool read=false) {
        if (auto rule=field_restriction(owner,name,at)) {
            auto message="field '"+name+"' of "+owner.nominal+" is only accessible inside its module";
            if (read && !rule->field_reader.empty())
                message+=". Use ."+rule->field_reader+"() to read it";
            fail("E_VISIBILITY",std::move(message),at);
        }
    }
    Signatures::const_iterator callable(const std::string& name,const Type* expected,const Span& at) {
        if (constant_calls_ && constant_calls_->prepare_variant)
            constant_calls_->prepare_variant(name,expected,at);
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
    std::string demand_specialization(const std::string& name,TypeArguments arguments,const Span& span) {
        auto* facts=shared_facts(arguments);
        const bool known=facts && !facts->key.empty() && facts->function==name;
        auto key=known?facts->key:specialization_name(name,arguments.values());
        auto existing=output_.specializations.find(key);
        if (existing==output_.specializations.end()) {
            if (output_.specializations.size()>=limits_.specializations)
                fail("E_LIMIT","generic function specialization count exceeds implementation budget",span);
            auto charge=[&](std::size_t nodes) {
                if (requested_nodes_>limits_.specialization_nodes || nodes>limits_.specialization_nodes-requested_nodes_)
                    fail("E_LIMIT","generic specialization request arguments exceed implementation budget",span);
                requested_nodes_+=nodes;
            };
            if (facts && facts->nodes) charge(*facts->nodes);
            else {
                const auto before=requested_nodes_;
                for (const auto& arg:arguments) {
                    std::size_t nodes=0;
                    measure_type(arg,1,nodes,span);
                    charge(nodes);
                }
                if (facts) facts->nodes=requested_nodes_-before;
            }
            if (facts && !known) {
                facts->function=name;
                facts->key=key;
            }
            if (speculative_) speculative_specializations_.push_back(key);
            output_.specializations.emplace(key,SpecializationRequest{name,std::move(arguments),span});
        } else if (existing->second.function!=name || existing->second.arguments!=arguments)
            fail("E_HIR","inconsistent specialization identity",span);
        return key;
    }
    // Track type containment, not values. A var keeps its inferred type
    // across assignments. Local aliases share an origin, never a copy of
    // the initializer tree. Parameter IDs precede all constructor nodes.
    using Origin=std::size_t;
    static constexpr Origin unknown_origin=SIZE_MAX;
    struct OriginNode {
        std::vector<Origin> children;
        Span span;
    };
    std::vector<OriginNode> origin_nodes_;
    std::vector<Origin> local_origins_;
    Origin component(Origin origin,std::size_t index) const {
        auto parameters=output_.signature.parameters.size();
        if (origin==unknown_origin || origin<parameters) return unknown_origin;
        const auto& children=origin_nodes_[origin-parameters].children;
        return index<children.size()?children[index]:unknown_origin;
    }
    Origin type_origin(const Expression& expression) {
        struct Frame {
            const Expression* expr;
            std::vector<Origin> children{};
        };
        auto parameters=output_.signature.parameters.size();
        std::vector<Frame> stack{{&expression}};
        while (!stack.empty()) {
            auto& [value,children]=stack.back();
            auto kind=value->kind;
            bool tuple_field=kind==ExprKind::Project && value->index && value->args.size()==1 &&
                             value->args.front().type.is_tuple();
            bool constructor=kind==ExprKind::List || kind==ExprKind::Tuple || kind==ExprKind::Array;
            if ((constructor || tuple_field) && children.size()<value->args.size()) {
                stack.push_back({&value->args[children.size()]});
                continue;
            }
            Origin result=unknown_origin;
            if (kind==ExprKind::Name && value->local) {
                auto id=*value->local;
                if (id<parameters) result=id;
                else if (id<local_origins_.size()) result=local_origins_[id];
            } else if (tuple_field) result=component(children.front(),*value->index);
            else if (constructor && std::ranges::any_of(children,[](Origin o){return o!=unknown_origin;})) {
                result=parameters+origin_nodes_.size();
                origin_nodes_.push_back({std::move(children),value->span});
            }
            stack.pop_back();
            if (stack.empty()) return result;
            stack.back().children.push_back(result);
        }
        return unknown_origin;
    }
    void remember_origin(const Statement& binding,bool annotated) {
        if (output_.name.find("::[")==std::string::npos) return;
        // An annotated local is a leaf. Consult the template annotation
        // later, even when the initializer happens to have the same type.
        Origin root;
        if (annotated) {
            root=output_.signature.parameters.size()+origin_nodes_.size();
            origin_nodes_.push_back({{},binding.span});
        } else root=type_origin(binding.expressions.front());
        if (root==unknown_origin) return;
        local_origins_.resize(output_.locals.size(),unknown_origin);
        if (binding.local) local_origins_[*binding.local]=root;
        if (!binding.pattern) return;
        std::vector<std::pair<const ResolvedPattern*,Origin>> pending{{&*binding.pattern,root}};
        while (!pending.empty()) {
            auto [pattern,origin]=pending.back();
            pending.pop_back();
            if (origin==unknown_origin) continue;
            if (pattern->local) local_origins_[*pattern->local]=origin;
            for (std::size_t i=0;i<pattern->elements.size();++i)
                pending.emplace_back(&pattern->elements[i],component(origin,i));
        }
    }
    std::shared_ptr<const std::string> caller_key_;
    void argument_flows(const Expression& call,const Expr& input,const Signature& signature) {
        if (output_.name.find("::[")==std::string::npos || signature.owner_parameters ||
            input.kind!=ExprKind::Call || !input.owner_specialization.empty()) return;
        auto& request=output_.specializations.at(call.callee);
        if (request.span!=call.span || request.caller) return;
        request.explicit_types=!input.specialization.empty();
        if (!request.explicit_types) {
            for (std::size_t i=0;i<signature.parameters.size();++i) {
                if (signature.parameters[i].kind!=TypeKind::GenericParam) continue;
                auto position=call.order.empty()?i:call.order[i];
                if (position>=call.args.size()) continue;
                // Nodes created solely for this argument are temporary.
                auto before=origin_nodes_.size();
                auto root=type_origin(call.args[position]);
                llvm::SmallVector<std::pair<Origin,const Span*>,8> pending{{root,nullptr}};
                std::unordered_set<Origin> seen;
                auto parameters=output_.signature.parameters.size();
                while (!pending.empty()) {
                    auto [origin,initializer]=pending.pop_back_val();
                    if (origin==unknown_origin || !seen.insert(origin).second) continue;
                    if (origin<parameters) {
                        auto& flow=request.flows.emplace_back(static_cast<LocalId>(origin),i,origin!=root);
                        if (initializer) flow.initializer=*initializer;
                    } else {
                        const auto& node=origin_nodes_[origin-parameters];
                        if (node.children.empty()) {
                            request.flows.push_back({{},i,origin!=root,node.span});
                            continue;
                        }
                        if (origin-parameters<before) initializer=&node.span;
                        for (auto child:node.children) pending.emplace_back(child,initializer);
                    }
                }
                origin_nodes_.resize(before);
            }
        }
        if (request.explicit_types || !request.flows.empty()) {
            if (!caller_key_) caller_key_=std::make_shared<const std::string>(output_.name);
            request.caller=caller_key_;
        }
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
    // Per resolver only: the first successful proof has already recorded
    // all method, contract and negative lookups in this body's dependencies.
    // Store owned types, never pointers into a preceding call's slots.
    struct InterfaceInference {
        Type receiver,pattern;
        std::vector<Type> solutions;
    };
    struct CheckedInterface {
        TypeArguments arguments;
        std::size_t receiver;
        Type requirement;
    };
    // Number holes by first occurrence, retaining repeated occurrences.
    // The local slot numbers are used only to transfer a complete solution.
    static bool number_holes(Type& pattern,const std::vector<InferenceSlot>& slots,
                             std::vector<unsigned>& positions) {
        std::vector<unsigned> numbers(slots.size(),UINT_MAX);
        auto visit=[&](auto& self,Type& t)->bool {
            if (t.kind==TypeKind::GenericParam) {
                if (t.bits>=slots.size() || slots[t.bits]) return false;
                auto& number=numbers[t.bits];
                if (number==UINT_MAX) {
                    number=static_cast<unsigned>(positions.size());
                    positions.push_back(t.bits);
                }
                t.bits=number;
                return true;
            }
            for (auto& child:t.elements) if (!self(self,child)) return false;
            for (auto& child:t.type_arguments) if (!self(self,child)) return false;
            return true;
        };
        return visit(visit,pattern);
    }
    // Bound retention per body even if every call uses a unique type.
    // Eviction only causes a fresh proof, never a rejection.
    template<class Proof> class RecentProofs {
        std::list<Proof> entries_;
    public:
        template<class Matches>
        bool reuse(Matches matches) {
            for (auto it=entries_.begin();it!=entries_.end();++it) {
                if (!matches(*it)) continue;
                entries_.splice(entries_.begin(),entries_,it);
                return true;
            }
            return false;
        }
        void remember(Proof proof) {
            constexpr std::size_t capacity=8;
            if (entries_.size()==capacity) entries_.pop_back();
            entries_.push_front(std::move(proof));
        }
    };
    struct InferredCall {
        const Signature* declaration;
        std::vector<std::optional<Type>> types;
        std::vector<bool> supplied;
        bool apply(const Signature& sig,std::vector<InferenceSlot>& slots) const {
            if (declaration!=&sig || types.size()!=slots.size()) return false;
            for (std::size_t i=0;i<slots.size();++i)
                if (supplied[i]!=slots[i].has_value() || (supplied[i] && *types[i]!=*slots[i])) return false;
            for (std::size_t i=0;i<slots.size();++i)
                if (!supplied[i] && types[i]) slots[i]=*types[i];
            return true;
        }
    };
    RecentProofs<InferredCall> inferred_calls_;
    RecentProofs<InterfaceInference> inferred_interfaces_;
    RecentProofs<CheckedInterface> checked_interfaces_;
    // Keep the whole-call shortcut for wide arguments and declarations
    // whose bounds would evict one another from the individual proof cache.
    struct CheckedCall { const Signature* declaration; TypeArguments arguments; };
    RecentProofs<CheckedCall> checked_calls_;
    bool reuse_interfaces() const {
        return !constant_calls_ && !speculative_ && limits_.interface_checks==SIZE_MAX;
    }
    // Only suggest a sibling of the resolved standard function. An arbitrary
    // Input constraint can fail for reasons unrelated to enumeration.
    static std::string reader_search_hint(std::string_view callee,const Type& next) {
        constexpr std::string_view module="std::reader::";
        if (!callee.starts_with(module) || !next.is_sum() ||
            next.nominal!="Option" || next.type_arguments.size()!=1) return {};
        const auto& item=next.type_arguments.front();
        callee.remove_prefix(module.size());
        if (item.is_result() && (callee=="find_numbered" || callee=="find_map_numbered")) {
            auto name=callee=="find_numbered"?"find_indexed":"find_map_indexed";
            return std::string(". Use '")+name+"' from std.reader for one search, or open "
                "'with val numbered = enumerate(inout source):' and pass 'inout numbered' for repeated searches";
        }
        if (!item.is_tuple() || item.elements.size()!=2 || item.elements[0]!=Type::natural(64) ||
            !item.elements[1].is_result()) return {};
        const bool map=callee=="find_map" || callee=="find_map_indexed";
        if (!map && callee!="find" && callee!="find_indexed") return {};
        std::string name=map?"find_map_numbered":"find_numbered";
        return ". This input already supplies positions. Use '"+name+"' from std.reader"+
            (callee.ends_with("_indexed")?" without a start argument":" to keep the position with the result");
    }
    void infer_interface_arguments(const Signature& signature,std::vector<InferenceSlot>& inferred,const Span& span,std::string_view callee={}) {
        if (signature.constraints.empty() ||
            std::ranges::all_of(inferred,[](const auto& t){return t.has_value();})) return;
        bool applicable=false;
        for (std::size_t i=0;i<std::min(signature.constraints.size(),inferred.size());++i)
            if (inferred[i] && !signature.constraints[i].empty()) { applicable=true; break; }
        if (!applicable) return;
        if (!reuse_interfaces()) return solve_interface_arguments(signature,inferred,span,callee);
        if (inferred_calls_.reuse([&](const InferredCall& prior){return prior.apply(signature,inferred);})) return;
        InferredCall result{&signature,{},{}};
        for (const auto& slot:inferred) result.supplied.push_back(slot.has_value());
        solve_interface_arguments(signature,inferred,span,callee);
        result.types.resize(inferred.size());
        for (std::size_t i=0;i<inferred.size();++i)
            if (inferred[i]) result.types[i]=*inferred[i];
        inferred_calls_.remember(std::move(result));
    }
    void solve_interface_arguments(const Signature& signature,std::vector<InferenceSlot>& inferred,const Span& span,std::string_view callee) {
        // Interfaces can determine a result type that is not present in
        // any ordinary parameter, from exact method contract equations.
        // No overload choice or inference through opaque method bodies.
        auto charge=[&] {
            if (conformance_work_>=limits_.interface_checks)
                fail("E_LIMIT","generic interface inference budget exceeded",span);
            ++conformance_work_;
        };
        auto known=[&]{return std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();});};
        for (;;) {
            auto before=known();
            if (static_cast<std::size_t>(before)==inferred.size()) return;
            for (std::size_t i=0;i<signature.constraints.size();++i) {
                if (i>=inferred.size() || !inferred[i]) continue;
                for (const auto& schema:signature.constraints[i]) {
                    charge();
                    std::size_t nodes=0;
                    auto ref=substitute(schema,inferred,1,nodes,span);
                    if (!symbolic(ref)) continue;
                    std::vector<unsigned> positions;
                    Type pattern;
                    const bool cache=reuse_interfaces() && !symbolic(*inferred[i]) &&
                        number_holes(pattern=ref,inferred,positions);
                    if (cache && inferred_interfaces_.reuse([&](const InterfaceInference& proof) {
                        if (proof.receiver!=*inferred[i] || proof.pattern!=pattern) return false;
                        for (std::size_t j=0;j<positions.size();++j)
                            inferred[positions[j]]=proof.solutions[j];
                        return true;
                    })) continue;
                    // Later members can fail after earlier ones have bound a
                    // slot. Preserve the names in the original equation.
                    llvm::SmallVector<bool,8> supplied;
                    for (const auto& slot:inferred) supplied.push_back(slot.has_value());
                    auto describe=[&](const Type& pattern) {
                        std::vector<Type> names;
                        for (unsigned j=0;j<inferred.size();++j)
                            names.push_back(supplied[j] && inferred[j]->kind!=TypeKind::GenericParam
                                ? *inferred[j] : Type::named(signature.type_parameters.at(j)));
                        std::size_t printed=0;
                        return substitute(pattern,names,1,printed,span).display();
                    };
                    auto key=interface_key(ref.nominal);
                    auto declaration=signatures_.find(key);
                    if (declaration==signatures_.end()) fail("E_HIR","missing interface declaration",span);
                    consult(key,declaration->second,true);
                    ContractArguments arguments{*inferred[i],ref.type_arguments};
                    for (const auto& member:declaration->second.names) {
                        charge();
                        auto contract=contract_key(ref.nominal,member);
                        const auto& requirement=signatures_.at(contract);
                        consult(contract,requirement,true);
                        auto expected=substitute_contract(requirement,arguments,span);
                        if (constant_calls_ && constant_calls_->prepare_method)
                            constant_calls_->prepare_method(*inferred[i],member);
                        auto actual=find_method(signatures_,*inferred[i],member,span,
                            [&](const auto& name,const auto& sig){consult(name,sig,true);},expected.receiver,&conformance_work_,limits_.interface_checks);
                        if (!actual && scoped_input(*inferred[i]) && ref.nominal=="Input" && member=="next") {
                            const auto result=scoped_next_type(*inferred[i]);
                            if (!infer_type(expected.result,result,inferred)) {
                                auto call=numbered_input(*inferred[i])?"next() on a numbered input":inferred[i]->display()+".next()";
                                fail("E_INTERFACE",call+" returns "+result.display()+
                                    ", but the Input constraint requires "+describe(expected.result)+reader_search_hint(callee,result),span);
                            }
                            continue;
                        }
                        if (!actual && ref.nominal=="Iterable" && member=="iter" && builtin_iterable(*inferred[i])) {
                            auto cursor=builtin_cursor_type(signatures_,*inferred[i],limits_,span,conformance_work_,
                                [&](const auto& name,const auto& sig){consult(name,sig,true);});
                            if (!infer_type(expected.result,cursor,inferred))
                                fail("E_INTERFACE","iter() conflicts with the inferred cursor type",span);
                            continue;
                        }
                        if (!actual || actual->signature->type_parameters.size()!=actual->owner_arguments.size()) {
                            std::string hint;
                            if (!actual && callee=="std::iter::next" && ref.nominal=="Iterator" && member=="next" &&
                                builtin_iterable(*inferred[i]) && !inferred[i]->contains_result())
                                hint=". Create a cursor once with 'var cursor = source.iter()' and pass 'inout cursor'";
                            fail("E_INTERFACE","type "+inferred[i]->display()+" has no compatible method '"+member+"' for "+describe(ref)+hint,span);
                        }
                        consult(actual->key,*actual->signature,true);
                        auto concrete=owner_contract(*actual,span);
                        const bool shape=expected.names==concrete.names && expected.modes==concrete.modes &&
                            expected.parameters.size()==concrete.parameters.size();
                        bool compatible=shape && infer_type(expected.result,concrete.result,inferred);
                        for (std::size_t j=0;compatible && j<expected.parameters.size();++j)
                            compatible=infer_type(expected.parameters[j],concrete.parameters[j],inferred);
                        if (!compatible) {
                            std::string hint;
                            if (shape && ref.nominal=="Input" && member=="next")
                                hint=reader_search_hint(callee,concrete.result);
                            fail("E_INTERFACE","method '"+member+"' of "+inferred[i]->display()+
                                " conflicts with inferred interface "+describe(ref)+mode_mismatch(expected,concrete)+hint,span);
                        }
                    }
                    if (cache && std::ranges::all_of(positions,[&](unsigned j){
                            return inferred[j] && !symbolic(*inferred[j]);
                        })) {
                        InterfaceInference proof{*inferred[i],std::move(pattern),{}};
                        for (auto j:positions) proof.solutions.push_back(*inferred[j]);
                        inferred_interfaces_.remember(std::move(proof));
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
    // Keep evidence even when lowering eliminates the reference. Only
    // context-free values may refine their provisional effect bound.
    EffectMask record_callback_bound(const std::string& target,EffectMask base,const Span& span,bool infer) {
        if (infer && callback_bounds_) {
            auto known=callback_bounds_->find(target);
            if (known!=callback_bounds_->end()) base|=known->second;
        }
        if (output_.reference_effects.size()>=limits_.mir.effect_work)
            fail("E_LIMIT","function reference evidence exceeds effect analysis budget",span);
        output_.reference_effects.push_back({target,base,span,infer});
        return base;
    }

    // A prepared closure may know a capture's type before its local ID
    // exists. Keep only the declaration and capture slot until emission.
    struct CaptureSlot {
        std::size_t position;
        const Stmt* declaration;
        std::string name;
    };
    using CaptureSlots=std::vector<CaptureSlot>;
    struct FutureCaptures {
        const Expr& lambda;
        std::map<std::string,std::pair<const Stmt*,Type>> types;
        CaptureSlots slots;
    };
    FutureCaptures* future_captures_{};
    const Type* local_lambda_result_{};
    Expression resolve_lambda(const Expr& input,std::size_t nesting,const Type* expected,
                              std::optional<Expression> immediate={},LambdaUse use=LambdaUse::Ordinary,
                              std::optional<GenericAlias> forwarded={}) {
        const auto& span=input.span;
        if (input.args.size()!=1 ||
            !input.specialization.empty() || !input.labels.empty() || input.target)
            fail("E_HIR","malformed lambda expression",span);
        const bool task=use==LambdaUse::Task;
        const bool direct=task || immediate.has_value();
        const bool standalone=!direct && !expected;
        const bool contextual=!direct && expected;
        if (contextual && !expected->is_callable())
            fail("E_INFER","lambda needs an expected function type",span);
        const auto* hint=contextual?&expected->callable_result():standalone?local_lambda_result_:expected;
        const bool infer_result=!hint || use==LambdaUse::PropagatedStage || (contextual && symbolic(*hint));
        if (!standalone && input.lambda_parameters.size()!=(contextual?expected->parameter_count():immediate?1:0))
            fail("E_ARGUMENT","lambda parameter count does not match expected type",span);
        // Expression-only syntax has no declaration-bearing expression
        // other than nested lambdas. Track their lexical parameter scopes
        // while collecting free local roots, including named call targets.
        std::map<std::string,std::size_t> excluded;
        std::map<std::string,Span> declared;
        Definition child;
        child.name="<lambda:"+output_.name+":"+std::to_string(output_.nested.size())+">";
        if (child.name.size()>readable_symbol_bytes)
            child.name="<lambda:#"+symbol_digest(child.name)+">";
        child.span=span;
        child.result=infer_result?Type::unit():*hint;
        if (contextual) {child.effect_upper=expected->callable_effects;child.effect_span=span;}
        for (std::size_t i=0;i<input.lambda_parameters.size();++i) {
            const auto& param=input.lambda_parameters[i];
            auto name=param.name;
            auto site=param.span;
            const auto* supplied=immediate?&immediate->type:contextual?&expected->elements[i]:nullptr;
            const auto* type=param.annotation?&*param.annotation:supplied;
            if (!type || symbolic(*type))
                fail("E_INFER","cannot infer lambda parameter '"+name+"', specify its type in parentheses",site);
            if (param.annotation) {
                check_type(*type,limits_,site);
                if (supplied && !symbolic(*supplied)) expect(*type,*supplied,site);
            }
            if (name.empty()) fail("E_NAME","lambda parameter requires a name",site);
            if (name!="_") {
                auto [old,added]=declared.emplace(name,site);
                if (!added) fail("E_NAME","duplicate lambda parameter '"+name+"'",site,{{"first parameter",old->second}});
                ++excluded[name];
            } else name="<discard:"+std::to_string(i)+">";
            child.parameters.push_back({name,*type,site,
                contextual?expected->parameter_mode(i):ParameterMode::Value});
        }
        std::vector<Expression> captures;
        std::map<LocalId,std::size_t> captured;
        std::map<std::string,GenericAlias> static_names;
        auto capture=[&](const std::string& name,const Span& site,bool transfer) {
            if (excluded.contains(name)) return;
            if (future_captures_ && &future_captures_->lambda==&input) {
                auto& future=*future_captures_;
                if (auto it=future.types.find(name);it!=future.types.end()) {
                    auto& [decl,type]=it->second;
                    if (!decl) return; // already captured
                    if (type.contains_result())
                        fail("E_MUST_USE","lambda cannot snapshot a Result-bearing capture '"+name+"'; handle it before capture",site,
                            {{"binding declared here",decl->span}});
                    if (captures.size()>=UINT32_MAX) fail("E_LIMIT","too many captures in lambda",site);
                    future.slots.push_back({captures.size(),decl,name});
                    child.parameters.push_back({name,type,site,ParameterMode::Borrow});
                    captures.push_back({ExprKind::Name,type,{},{},{},{},site});
                    decl=nullptr;
                    return;
                }
            }
            auto local=bindings_.find(name);
            if (local==bindings_.end()) return;
            auto id=local->second.back();
            if (auto alias=aliases_.find(id);alias!=aliases_.end()) {
                static_names.emplace(name,alias->second);
                return;
            }
            require_owned_binding(id,site);
            auto [entry,added]=captured.emplace(id,child.parameters.size());
            if (!added) {
                if (transfer) child.parameters[entry->second].mode=ParameterMode::Take;
                return;
            }
            const auto& type=output_.locals[id].type;
            if (captures.size()>=UINT32_MAX) fail("E_LIMIT","too many captures in lambda",site);
            child.parameters.push_back({name,type,site,transfer?ParameterMode::Take:ParameterMode::Borrow});
            captures.push_back({ExprKind::Name,type,{},id,{}, {},site});
        };
        std::size_t scan_work=0;
        auto scan=[&](auto&& self,const Expr& e,std::size_t level,bool pipe_take=false)->void {
            depth(level,e.span);
            if (++scan_work>limits_.specialization_nodes) fail("E_LIMIT","lambda capture analysis budget exhausted",e.span);
            if (e.kind==ExprKind::Lambda) {
                for (const auto& p:e.lambda_parameters) if (p.name!="_") ++excluded[p.name];
                for (const auto& arg:e.args) self(self,arg,level+1);
                for (const auto& p:e.lambda_parameters) if (p.name!="_" && --excluded.at(p.name)==0) excluded.erase(p.name);
                return;
            }
            // In both x |> take f and x |> f(take it), the transfer is
            // recorded on the stage marker, not on the input expression.
            // Only a direct name transfers an outer binding. For a computed
            // input the stage consumes the intermediate value instead.
            if (task && e.kind==ExprKind::Pipe && e.args.size()==2 && e.args[0].kind==ExprKind::Name) {
                const auto& stage=e.args[1];
                const auto& call=stage.kind==ExprKind::Propagate && stage.args.size()==1?stage.args[0]:stage;
                const bool transfer=call.kind==ExprKind::Call &&
                    std::any_of(call.args.begin(),call.args.end(),[](const auto& arg) {
                        return arg.kind==ExprKind::PipeInput && arg.argument_mode==ParameterMode::Take;
                    });
                self(self,e.args[0],level+1,transfer);
                self(self,stage,level+1);
                return;
            }
            if (e.kind==ExprKind::Name || e.kind==ExprKind::Call)
                capture(e.name.substr(0,e.name.find('.')),e.span,
                        task && e.kind==ExprKind::Name && (pipe_take || e.argument_mode==ParameterMode::Take));
            for (const auto& arg:e.args) self(self,arg,level+1);
        };
        // Forwarding calls contain only generated parameters and a statically
        // resolved target. Its source spelling must not capture a local alias.
        if (!forwarded) scan(scan,input.args[0],nesting+1);
        // An explicit transfer anywhere in a worker expression moves the
        // binding at spawn, even if a short-circuit skips the inner call.
        for (const auto& value:captures) {
            if (!value.local) continue; // deferred captures checked above
            const auto& parameter=child.parameters[captured.at(*value.local)];
            if (value.type.contains_result() && parameter.mode!=ParameterMode::Take)
                fail("E_MUST_USE","lambda cannot snapshot a Result-bearing capture '"+parameter.name+"'; handle it before capture",value.span,
                    {{"binding declared here",output_.locals[*value.local].span}});
        }
        if (!direct && !captures.empty()) {
            std::vector<Type> fields;
            for (const auto& value:captures) fields.push_back(value.type);
            check_type(Type::shared(Type::tuple(std::move(fields))),limits_,span);
        }
        child.body.push_back({StmtKind::Return,{},{},{input.args[0]},{},{},span});
        auto resolver=Resolver(child,signatures_,limits_,namespaces_,this);
        for (auto& [name,alias]:static_names) resolver.bind_alias(name,std::move(alias));
        if (forwarded) resolver.bind_alias(input.args[0].name,std::move(*forwarded));
        resolver.constant_calls_=constant_calls_;
        // The outer ? collects the stage error. Supplying a success type
        // should help infer Ok(...), without forcing the stage to return a list.
        auto resolved=infer_result || use==LambdaUse::CollectErrors
            ?resolver.inferred_lambda_body(input.args[0],hint,use)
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
            // Pipeline input precedes captures. Workers keep their
            // inferred borrow/take modes at the parent call site.
            Expression out{ExprKind::Call,std::move(result),{}, {},std::move(name),{},span};
            if (immediate) {
                out.args.push_back(std::move(*immediate));
                out.argument_modes.push_back(ParameterMode::Value);
            }
            for (auto& capture:captures) {
                out.argument_modes.push_back(child.parameters[out.args.size()].mode);
                out.args.push_back(std::move(capture));
            }
            if (captures.empty()) out.argument_modes.clear();
            return out;
        }
        std::vector<Type> inputs;
        if (standalone) {
            inputs.reserve(input.lambda_parameters.size());
            for (const auto& param:input.lambda_parameters) inputs.push_back(*param.annotation);
        }
        auto callable=standalone?Type::callable(std::move(inputs),std::move(result),{},record_callback_bound(name,0,span,true)):*expected;
        if (contextual) {
            for (std::size_t i=0;i<input.lambda_parameters.size();++i)
                if (const auto& type=input.lambda_parameters[i].annotation) callable.elements[i]=*type;
            if (infer_result) callable.elements.back()=std::move(result);
        }
        if (infer_result || standalone) check_type(callable,limits_,span);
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
            // A forwarded range carrier looks like a plain name after resolution.
            // Apply the same capture check as the general lambda path first.
            for (const auto& arg:body.args)
                if (auto id=view_id(arg);id && output_.locals[*id].type==Type::bytes())
                    require_owned_binding(*id,arg.span);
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
    bool bind_type_prefix(const Expr& input,const Signature& sig,std::vector<InferenceSlot>& inferred) {
        const auto& types=(sig.variant || sig.fallible_constructor) && !input.owner_specialization.empty()?
                          input.owner_specialization:input.specialization;
        const auto supplied=types.size();
        if (!supplied) return !inferred.empty();
        const auto arity=inferred.size()-sig.owner_parameters;
        if (sig.length_parameters && supplied>arity-sig.length_parameters)
            fail("E_INFER","Array lengths are inferred from arguments or the expected result",input.span);
        const bool exact=sig.constructor || sig.variant || sig.fallible_constructor;
        if (supplied>arity || (exact && supplied!=arity))
            fail("E_INFER","'"+input.name+"' expects "+(exact?"":"at most ")+std::to_string(arity)+" generic arguments",input.span);
        auto* facts=shared_facts(types);
        if (!facts || !facts->checked) {
            for (const auto& type:types) check_type(type,limits_,input.span);
            if (facts) facts->checked=true;
        }
        for (std::size_t i=0;i<supplied;++i)
            inferred[sig.owner_parameters+i].bind(types[i]);
        return supplied<arity;
    }
    void check_call_interfaces(const Signature& declaration,const TypeArguments& types,const Span& site,
                               const MethodLoader* load=nullptr) {
        if (declaration.constraints.empty() ||
            std::ranges::all_of(declaration.constraints,[](const auto& bounds){return bounds.empty();})) return;
        const bool reuse=reuse_interfaces() && !load;
        if (reuse && checked_calls_.reuse([&](const CheckedCall& prior){
                return prior.declaration==&declaration && prior.arguments==types;
            })) return;
        const auto& arguments=types.values();
        for (std::size_t i=0;i<declaration.constraints.size();++i) {
            if (i>=arguments.size()) fail("E_HIR","malformed generic constraint metadata",site);
            for (const auto& constraint:declaration.constraints[i]) {
                auto required=instantiate_interface(constraint,arguments,limits_,site);
                if (reuse && checked_interfaces_.reuse([&](const CheckedInterface& prior){
                        return prior.arguments.values()[prior.receiver]==arguments[i] && prior.requirement==required;
                    })) continue;
                require_conformance(signatures_,arguments[i],required,limits_,site,conformance_work_,
                    [&](const std::string& key,const Signature& proof){consult(key,proof,true);},{},load);
                if (reuse) checked_interfaces_.remember({types,i,std::move(required)});
            }
        }
        if (reuse) checked_calls_.remember({&declaration,types});
    }
    // Lift a capture-free call rather than evaluating defaults at binding time.
    // Bind the already resolved declaration so aliases and shadowing cannot
    // change the callee. The normal call path checks modes, effects and loans.
    Expression forwarding_callback(const Span& span,std::size_t nesting,const Type& type,GenericAlias callee) {
        Expr call{ExprKind::Call,{},callee.spelling,{},span};
        Expr lambda{ExprKind::Lambda,{},{},{},span};
        for (std::size_t i=0;i<type.parameter_count();++i) {
            auto name="<forward:"+std::to_string(i)+">";
            lambda.lambda_parameters.push_back({name,span});
            Expr arg{ExprKind::Name,{},std::move(name),{},span};
            auto mode=type.parameter_mode(i);
            if (mode!=ParameterMode::Borrow) arg.argument_mode=mode;
            call.args.push_back(std::move(arg));
        }
        lambda.args.push_back(std::move(call));
        return resolve_lambda(lambda,nesting,&type,{},LambdaUse::Ordinary,std::move(callee));
    }
    Expression function_reference(const Expr& input,const Type* expected,const Signature& declaration,
                                  const std::string& resolved_name,std::size_t nesting) {
        const auto& span=input.span;
        if (std::any_of(declaration.parameters.begin(),declaration.parameters.end(),is_byte_range))
            fail("E_ACCESS","call a function with borrowed byte ranges directly",span);
        std::optional<Signature> shortened;
        if (expected && expected->is_callable() && expected->parameter_count()<declaration.parameters.size()) {
            auto count=expected->parameter_count();
            auto key=parameter_key(resolved_name,count);
            if (constant_calls_ && !signatures_.contains(key)) constant_calls_->request(key,span);
            // Parameter defaults are guaranteed to form a contiguous suffix.
            if (observe_signature(key)!=signatures_.end()) {
                shortened=declaration;
                shortened->parameters.resize(count);
                if (!shortened->modes.empty()) shortened->modes.resize(count);
            }
        }
        const auto& sig=shortened?*shortened:declaration;
        if (sig.result.returns_reader()) fail("E_ACCESS","a reader factory requires a direct call in with val or match",span);
        if (sig.constructor || sig.receiver || sig.owner_parameters)
            fail("E_UNSUPPORTED","only named noncapturing functions can form function values in this prototype",span);
        if (expected && !symbolic(*expected) && !expected->is_callable())
            fail("E_TYPE","name '"+input.name+"' denotes a function, not a value of expected type "+expected->display(),span);
        if (expected && !expected->is_callable()) expected=nullptr;
        const bool exact_context=expected && !symbolic(*expected);
        std::vector<InferenceSlot> inferred(sig.type_parameters.size());
        if (bind_type_prefix(input,sig,inferred) && expected) {
            if (expected->parameter_count()!=sig.parameters.size())
                fail("E_TYPE","function '"+input.name+"' has "+std::to_string(sig.parameters.size())+
                     (sig.parameters.size()==1?" parameter, expected ":" parameters, expected ")+
                     std::to_string(expected->parameter_count()),span);
            ArgumentInference evidence;
            auto mismatch=[&](std::size_t position) {
                reference_mismatch(input,sig,*expected,position,evidence,
                                   binding_origin(input,sig,resolved_name,evidence));
            };
            auto match=[&](const Type& pattern,const Type& context) {
                return exact_context?infer_type(pattern,context,inferred,&evidence)
                                    :infer_type<true>(pattern,context,inferred,&evidence);
            };
            for (std::size_t i=0;i<sig.parameters.size();++i)
                if (!match(sig.parameters[i],expected->elements[i]))
                    mismatch(i);
            const auto& wanted=expected->callable_result();
            if (wanted.kind!=TypeKind::GenericParam && (pending_result(sig.result)
                ? !wanted.is_result() || !match(sig.result.type_arguments[0],wanted.type_arguments[0])
                : !match(sig.result,wanted)))
                mismatch(sig.parameters.size());
        }
        infer_interface_arguments(sig,inferred,span);
        for (std::size_t i=0;i<inferred.size();++i)
            if (!inferred[i]) fail("E_INFER","cannot infer generic parameter '"+sig.type_parameters[i]+
                "' of function reference '"+input.name+"'"+
                (i>=inferred.size()-sig.length_parameters?"; provide an expected type":"; provide an expected type or ::[...]"),span);
        auto types=finish_arguments(input,inferred);
        const auto& arguments=types.values();
        check_call_interfaces(declaration,types,span);
        auto params=sig.parameters;
        auto result=sig.result;
        if (!arguments.empty()) {
            for (auto& param:params) param=concrete_type(param,arguments,limits_,span);
            result=concrete_type(result,arguments,limits_,span);
        }
        // With neither a contextual nor a published bound, try the least
        // permission required by the signature. The reference evidence
        // below must still pass transitive effect checking, even if dead.
        EffectMask bound{};
        if (expected) bound=expected->callable_effects;
        else if (sig.effect_upper) bound=*sig.effect_upper;
        else if (std::find(sig.modes.begin(),sig.modes.end(),ParameterMode::Inout)!=sig.modes.end())
            bound=effect_mutate;
        if (sig.effect_upper && (*sig.effect_upper&~bound))
            fail("E_EFFECT","function '"+input.name+"' publishes effects "+effects_str(*sig.effect_upper)+
                ", outside expected callable bound "+effects_str(bound),span);
        TypeArguments forwarded;
        if (shortened) forwarded=types;
        auto target=arguments.empty()?resolved_name:demand_specialization(resolved_name,std::move(types),span);
        if (pending_result(result)) result=instance_result(target);
        if (!sig.effect_upper) bound=record_callback_bound(target,bound,span,!expected);
        auto type=Type::callable(std::move(params),std::move(result),sig.modes,bound);
        check_type(type,limits_,span);
        if (exact_context) expect(type,*expected,span);
        consult(resolved_name,declaration,false);
        if (shortened)
            return forwarding_callback(span,nesting,type,{resolved_name,std::move(forwarded),span,input.name});
        return {ExprKind::FunctionRef,std::move(type),{}, {},std::move(target),{},span};
    }
    static Span mode_site(const Expr& arg) {
        if (arg.argument_mode_begin==UINT64_MAX || arg.argument_mode==ParameterMode::Value) return arg.span;
        return {arg.span.file,arg.argument_mode_begin,arg.argument_mode_begin+mode_keyword(arg.argument_mode).size()};
    }
    [[noreturn]] static void unexpected_mode(const Expr& arg,ParameterMode required,std::string subject) {
        auto message=subject+(required==ParameterMode::Borrow?" borrows its argument":" takes its argument by value");
        message+=". Remove '"+std::string(mode_keyword(arg.argument_mode))+"'";
        if (arg.argument_mode==ParameterMode::Take) message+=". This parameter does not request an ownership transfer";
        else if (arg.argument_mode==ParameterMode::Inout) message+=". This parameter cannot update the caller's binding";
        fail("E_ACCESS",message,mode_site(arg));
    }
    // A pipeline substitutes a hidden binding for its input. Retain the
    // original place and call spelling only while resolving that stage.
    struct PipeArgument {
        LocalId marker;
        const Expression& source;
        const Expr& call;
        bool explicit_it;
    };
    const PipeArgument* pipe_argument_{};
    [[noreturn]] void required_mode(const Expr& arg,ParameterMode mode,const Type& expected,std::string subject) const {
        const std::string keyword(mode_keyword(mode));
        const auto site=mode_site(arg);
        auto message=subject+" requires explicit "+keyword;
        auto found=bindings_.find(arg.name);
        if (arg.kind==ExprKind::Name && found!=bindings_.end() && arg.specialization.empty()) {
            auto id=found->second.back();
            const auto* pipe=pipe_argument_ && pipe_argument_->marker==id?pipe_argument_:nullptr;
            if (pipe) {
                auto place=expression_place(pipe->source);
                if (!place) {
                    if (mode==ParameterMode::Inout) message+=". Pass a mutable variable, field or indexed element";
                    fail("E_ACCESS",message,site);
                }
                id=place->root;
                if (!place->path.empty()) {
                    if (mode==ParameterMode::Take)
                        fail("E_ACCESS",message+". Transfer a whole binding, not a field or indexed element",site);
                    if (mode==ParameterMode::Inout && output_.locals[id].mutable_binding) {
                        try { require_writable(output_.locals[id],*place); }
                        catch (const Diagnostic& problem) {
                            fail("E_ACCESS",message,site,{{problem.what(),problem.span}});
                        }
                    }
                }
            }
            const auto& local=output_.locals[id];
            if (local.temporary || local.view || aliases_.contains(id) || numbered_sources_.contains(id) ||
                local.name.starts_with("<")) fail("E_ACCESS",message,site);
            if (mode==ParameterMode::Inout && !local.mutable_binding)
                fail("E_ACCESS",message+". '"+local.name+"' is immutable. Pass a mutable binding instead",
                     site,{{"immutable binding declared here",local.span}});
            if (mode==ParameterMode::Take) {
                auto param=id<output_.signature.parameters.size()?output_.signature.mode(id):ParameterMode::Value;
                if (param==ParameterMode::Borrow || param==ParameterMode::Inout || scoped_input(local.type) ||
                    readers_.contains(id) || numbering_.contains(id))
                    fail("E_ACCESS",message+". Pass an owned value",site);
            }
            // Only print an edit for a source-level name of a compatible type.
            const auto& actual=pipe?pipe->source.type:local.type;
            if (!symbolic(expected) && expected!=actual) fail("E_ACCESS",message,site);
            if (mode!=ParameterMode::Share || actual.is_shared()) {
                if (pipe && arg.argument_mode!=ParameterMode::Value)
                    message+=". Replace '"+std::string(mode_keyword(arg.argument_mode))+"' with '"+keyword+"'";
                else if (pipe && !pipe->explicit_it)
                    message+=". Use '|> "+keyword+" "+pipe->call.name+"'";
                else
                    message+=". Use '"+keyword+" "+(pipe?"it":local.name)+"'";
                if (mode==ParameterMode::Take) message+=" to transfer ownership";
            }
        } else if (mode==ParameterMode::Inout) {
            message+=". Pass a mutable variable, field or indexed element";
        }
        fail("E_ACCESS",message,site);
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
        if (input.args.size()!=type.parameter_count()+1) {
            auto expected=type.parameter_count();
            auto actual=input.args.size()-1; // args[0] holds the callable.
            fail("E_ARGUMENT","function value expects "+std::to_string(expected)+
                 (expected==1?" argument, got ":" arguments, got ")+std::to_string(actual),
                 actual>expected?input.args[expected+1].span:span);
        }
        Expression out{ExprKind::IndirectCall,type.callable_result(),{std::move(callee)}, {},{}, {},span};
        out.argument_modes.push_back(ParameterMode::Value);
        for (std::size_t i=0;i<type.parameter_count();++i) {
            const auto& arg=input.args[i+1];
            auto required=type.parameter_mode(i),supplied=arg.argument_mode;
            if ((required==ParameterMode::Inout || required==ParameterMode::Take || required==ParameterMode::Share) && supplied!=required)
                required_mode(arg,required,type.elements[i],"argument "+std::to_string(i+1)+" of the function value");
            if (supplied!=ParameterMode::Value && supplied!=required)
                unexpected_mode(arg,required,"parameter "+std::to_string(i+1)+" of the function value");
            auto value=call_argument(arg,nesting+1,&type.elements[i]);
            if (value.type!=type.elements[i]) argument_mismatch(value,type.elements[i],i);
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
    // A receiver can be missing a type supplied by the result of a later
    // method. Keep the path on the resolver stack, without retrying calls.
    struct ReceiverContext {
        const Expr& call;
        std::size_t depth;
        const Type* expected;
        const ReceiverContext* outer;
    };
    const ReceiverContext* receiver_context_{};
    const ReceiverContext* receiver_context(const Expr& input,std::size_t nesting) const {
        auto* path=receiver_context_;
        return path && path->depth==nesting && path->call.args.front().span==input.span?path:nullptr;
    }
    void infer_receiver(const ReceiverContext& path,const Type& produced,
                        std::vector<InferenceSlot>& inferred) {
        const Type* result=&produced;
        const Type* expected=nullptr;
        llvm::SmallVector<const Signature*,4> methods;
        // Walk only known nominal families. Never select an owner by its
        // method name or by guessing a type for an unknown result.
        for (auto* link=&path;link;link=link->outer) {
            if (!nominal_family(*result) || !symbolic(*result)) return;
            const auto& call=link->call;
            if (constant_calls_ && constant_calls_->prepare_method)
                constant_calls_->prepare_method(*result,call.name);
            auto bound=find_method(signatures_,*result,call.name,call.span,
                [&](const auto& key,const auto& sig){consult(key,sig,true);},true,
                &conformance_work_,limits_.interface_checks,true);
            if (!bound || !bound->signature->owner_target || !bound->signature->owner_parameters) return;
            methods.push_back(bound->signature);
            result=&bound->signature->result;
            if (link->expected) {
                expected=link->expected;
                break;
            }
        }
        // With no outer result constraint, a method (Self, T) -> T
        // can expose an owner slot through its argument. Only inspect
        // already available types, never resolve or evaluate the argument here.
        Type argument;
        if (!expected) {
            if (methods.empty()) return;
            const auto& method=*methods.back();
            auto* last=&path;
            while (last->outer) last=last->outer;
            if (method.parameters.size()!=2 || last->call.args.size()!=2 ||
                method.result.kind!=TypeKind::GenericParam || method.result.bits>=method.owner_parameters ||
                method.parameters[1]!=method.result) return;
            const auto& arg=last->call.args[1];
            if (arg.kind==ExprKind::Literal && arg.literal) argument=arg.literal->type;
            else if (integer_literal_shape(arg)) argument=Type::big_integer();
            else if (float_literal_shape(arg,false)) argument=Type::floating(64);
            else if (arg.kind==ExprKind::Name) {
                auto found=bindings_.find(arg.name);
                if (found==bindings_.end() || found->second.empty()) return;
                argument=output_.locals[found->second.back()].type;
            } else return;
            expected=&argument;
        }
        // Method-local generic slots have independent numbering. Unknown
        // arguments in one schema must never bind slots in the next.
        Type owner;
        for (auto it=methods.rbegin();it!=methods.rend();++it) {
            const auto& method=**it;
            std::vector<InferenceSlot> slots(method.type_parameters.size());
            if (pending_result(*expected) || pending_result(method.result)) {
                if (!expected->is_result() || !method.result.is_result() ||
                    !infer_type<true>(method.result.type_arguments[0],expected->type_arguments[0],slots)) return;
            } else if (!infer_type<true>(method.result,*expected,slots)) return;
            std::size_t nodes=0;
            owner=substitute(*method.owner_target,slots,1,nodes,path.call.span);
            expected=&owner;
        }
        auto candidate=inferred;
        if (infer_type<true>(produced,owner,candidate)) inferred=std::move(candidate);
    }
    std::optional<Type> conversion_target(const Expr& input,std::size_t nesting,const Type* expected,
                                          Type (*schema)(Type)) {
        if (input.specialization.size()==1) return input.specialization[0];
        if (!input.specialization.empty()) return {};
        if (expected && expected->is_result() && !symbolic(expected->type_arguments[0]))
            return expected->type_arguments[0];
        if (auto* path=receiver_context(input,nesting)) {
            std::vector<InferenceSlot> slots(1);
            infer_receiver(*path,schema(Type::generic_parameter(0)),slots);
            if (slots[0]) return slots[0].take();
        }
        return {};
    }
    std::string receiver_spelling(const Type& type,const Expr& call,std::string_view module) const {
        if (call.name.size()<3) return {};
        SpellingHint hint(call.name);
        builtin_method_names(type,[&](std::initializer_list<const char*> names) {
            for (auto name:names) hint.consider(name);
        });
        // Only walk the receiver's keys. Probe generic specializations with
        // normal dispatch, without recording speculative session dependencies.
        auto work=conformance_work_;
        auto scan=[&](std::string prefix) {
            prefix.pop_back(); // remove the closing '>' after the empty name
            for (auto it=signatures_.lower_bound(prefix);
                 it!=signatures_.end() && it->first.starts_with(prefix);++it) {
                std::string_view key=it->first;
                if (!key.ends_with('>')) continue;
                auto member=key.substr(prefix.size(),key.size()-prefix.size()-1);
                if (!hint.accepts(member)) continue;
                auto match=find_method(signatures_,type,std::string(member),call.span,
                    [](const auto&,const auto&){},true,&work,limits_.interface_checks,false,module);
                // A consuming method requires Type.method(take object, ...).
                if (match && match->signature->mode(0)!=ParameterMode::Take) hint.consider(member);
            }
        };
        try {
            scan(member_key(type,"",module));
            if (nominal_family(type)) scan(family_method_key(type,""));
        } catch (const Diagnostic& error) {
            if (error.code=="E_LIMIT" || error.code=="E_INTERFACE") return {};
            throw;
        }
        return hint.suffix();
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
        if (auto base=namespace_path(input.args[0]); base) {
            auto path=base->name+"."+input.name;
            // In m.Type.method(), module lookup checks Type first.
            if (visible_name(path,base->first_member?*base->first_member:input.callee_span())!=path) {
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
            const bool bytes=owner.type==Type::bytes();
            const bool length=input.name=="length" || (bytes && input.name=="byte_length");
            const bool materialize=input.name==(bytes?"to_bytes":"to_list");
            const bool decode=bytes && input.name=="decode_utf8";
            const bool skip=input.name=="skip_any",reverse=input.name=="rfind";
            if (bytes && (skip || reverse || input.name=="find" || input.name=="find_any")) {
                if (input.args.size()<2 || input.args.size()>4 || !input.labels.empty() ||
                    !input.specialization.empty() || !input.owner_specialization.empty())
                    fail("E_ARGUMENT",input.name+" takes Bytes and up to two positional UInt[64] offsets",input.span);
                auto argument=[&](std::size_t i,const Type& type) {
                    const auto& arg=input.args[i];
                    if (arg.argument_mode!=ParameterMode::Value)
                        fail("E_ARGUMENT",input.name+" requires ordinary arguments",arg.span);
                    auto value=expr(arg,nesting+1,&type);
                    expect(value.type,type,value.span);
                    return value;
                };
                auto set=argument(1,Type::bytes());
                auto base=local_value(bounds.begin,input.span);
                const auto u64=Type::natural(64);
                // Search rejects out-of-range bounds, while skip_any saturates.
                // A single optional argument to rfind denotes the exclusive end.
                if (!skip) {
                    auto first=base;
                    Expression stop{ExprKind::Add,u64,{base,count},{},{},{},input.span};
                    auto bound=[&](std::size_t i) {
                        return Expression{ExprKind::SearchBound,u64,{base,count,argument(i,u64)},{},{},{},input.span};
                    };
                    if (input.args.size()==3 && reverse) stop=bound(2);
                    else {
                        if (input.args.size()>=3) first=bound(2);
                        if (input.args.size()==4) stop=bound(3);
                    }
                    const auto kind=reverse?ExprKind::RFindBytes:input.name=="find_any"?ExprKind::FindAnyByte:ExprKind::FindBytes;
                    auto result=Type::option(u64);
                    Expression search{kind,result,{owner,std::move(set),std::move(first),std::move(stop)},{},{},{},input.span};
                    return {ExprKind::RelativeHit,result,{std::move(search),base},{},{},{},input.span};
                }
                // Clamp before adding the base, even for UINT64_MAX.
                auto absolute=[&](std::size_t i) {
                    if (i==2 && input.args.size()==2) return base;
                    auto offset=count;
                    if (i<input.args.size())
                        offset={ExprKind::ClampOffset,u64,{argument(i,u64),count},{},{},{},input.span};
                    return Expression{ExprKind::Add,u64,{base,std::move(offset)},{},{},{},input.span};
                };
                Expression scan{ExprKind::SkipAnyByte,u64,{owner,std::move(set),absolute(2),absolute(3)},
                                {},{},{},input.span};
                return {ExprKind::Sub,u64,{std::move(scan),base},{},{},{},input.span};
            }
            if (!length && input.name!="is_empty" && input.name!="get" && !materialize && !decode)
                fail("E_ACCESS",bytes?"unsupported operation on borrowed byte range; use .to_bytes() for an owned value":
                     "unsupported operation on read-only rest '"+input.args.front().name+"'",input.span);
            if (!input.specialization.empty() || input.args.size()!=(input.name=="get"?2u:1u) ||
                std::any_of(input.labels.begin(),input.labels.end(),[](const auto& label){return !label.empty();}))
                fail("E_ARGUMENT","invalid borrowed range arguments",input.span);
            if (length) return count;
            if (decode) return {ExprKind::DecodeUtf8,Type::decode_result(),
                {owner,local_value(bounds.begin,input.span),count},{},{},{},input.span};
            if (input.name=="is_empty") {
                Expression zero{ExprKind::Literal,count.type,{},{},{},Value::integer(count.type,llvm::APInt(64,0)),input.span};
                return {ExprKind::Equal,Type::boolean(),{std::move(count),std::move(zero)},{},{},{},input.span};
            }
            if (materialize) {
                auto start=local_value(bounds.begin,input.span);
                Expression stop{ExprKind::Add,count.type,{start,count},{},{},{},input.span};
                auto type=owner.type.slice_type();
                check_type(type,limits_,input.span);
                return {ExprKind::Slice,std::move(type),{owner,start,std::move(stop)},{},{},{},input.span,3};
            }
            return view_index(*id,input.args[1],nesting,input.span,true);
        }
        const Type* array_hint=nullptr;
        if (input.name=="to_array" && expected && is_option(*expected) && expected->type_arguments[0].is_array())
            array_hint=&expected->type_arguments[0];
        auto receiver=[&] {
            auto* outer=receiver_context(input,nesting);
            const ReceiverContext path{input,nesting+1,expected,outer};
            llvm::SaveAndRestore<const ReceiverContext*> scope(receiver_context_,expected || outer || input.args.size()==2?&path:nullptr);
            // Empty and numeric list literals need their element type before
            // resolving the conversion. Do not reinterpret a typed receiver.
            if (array_hint && input.args[0].kind==ExprKind::List && !input.args[0].target) {
                auto source=Type::list(array_hint->sequence_element());
                return expr(input.args[0],nesting+1,&source);
            }
            return expr(input.args[0],nesting+1);
        }();
        if (constant_calls_ && constant_calls_->prepare_method)
            constant_calls_->prepare_method(receiver.type,input.name);
        const auto* scope=namespaces_ && local_extension_target(receiver.type)?namespaces_->file(input.span.file):nullptr;
        auto method=find_method(signatures_,receiver.type,input.name,input.span,
            [&](const auto& key,const auto& sig){consult(key,sig,true);},true,&conformance_work_,limits_.interface_checks,
            false,scope?std::string_view(scope->module):std::string_view{});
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
            if (input.args.size()>2 || !input.labels.empty() || !input.specialization.empty() || !input.owner_specialization.empty() ||
                (input.args.size()==2 && input.args[1].argument_mode!=ParameterMode::Value))
                fail("E_ARGUMENT","Array.to_bytes takes an optional positional UInt[64] length",input.span);
            Expression out{ExprKind::ArrayToBytes,Type::bytes(),{std::move(receiver)},{},{},{},input.span};
            if (input.args.size()==2) {
                auto length=Type::natural(64);
                out.args.push_back(expr(input.args[1],nesting+1,&length));
                expect(out.args.back().type,length,out.args.back().span);
            }
            return out;
        }
        if (!method && (receiver.type.is_list() || receiver.type==Type::bytes()) && input.name=="to_array") {
            const bool bytes=receiver.type==Type::bytes();
            const std::string operation=bytes?"Bytes.to_array":"List.to_array";
            const auto& at=input.span;
            if (input.args.size()>2 || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || (input.args.size()==2 && input.args[1].argument_mode!=ParameterMode::Value))
                fail("E_ARGUMENT",operation+" takes an optional positional compile-time length",at);
            if (receiver.type.contains_result())
                fail("E_MUST_USE","List.to_array could discard unhandled results on length mismatch",at);
            auto extent=array_extent(input,nesting,operation,array_hint);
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
        if (!method && receiver.type.is_list() && input.name=="remove_at") {
            if (input.args.size()!=2 || !input.labels.empty() || !input.specialization.empty())
                fail("E_ARGUMENT","List.remove_at takes one positional index",input.span);
            auto index=expr(input.args[1],nesting+1);
            if (!index.type.is_integer()) fail("E_TYPE","sequence index must be integer",index.span);
            Expression out{ExprKind::ListRemoveInout,receiver.type.sequence_element(),
                           {std::move(receiver),std::move(index)}, {},{}, {},input.span};
            out.argument_modes={ParameterMode::Inout,ParameterMode::Value};return out;
        }
        if (!method && receiver.type.is_list() && input.name=="insert") {
            if (input.args.size()!=3 || !input.labels.empty() || !input.specialization.empty())
                fail("E_ARGUMENT","List.insert takes a positional index and element",input.span);
            auto index=expr(input.args[1],nesting+1);
            if (!index.type.is_integer()) fail("E_TYPE","sequence index must be integer",index.span);
            auto value=expr(input.args[2],nesting+1,&receiver.type.elements[0]);
            expect(value.type,receiver.type.elements[0],value.span);
            Expression out{ExprKind::ListInsertInout,Type::unit(),{std::move(receiver),std::move(index),std::move(value)}, {},{}, {},input.span};
            out.argument_modes={ParameterMode::Inout,ParameterMode::Value,ParameterMode::Value};return out;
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
        if (!method && receiver.type.is_text()) {
            if (input.name=="ascii_lower" || input.name=="trim") {
                if (input.args.size()!=1 || !input.labels.empty() || !input.specialization.empty() ||
                    !input.owner_specialization.empty())
                    fail("E_ARGUMENT","Text."+input.name+" takes no arguments",input.span);
                return {input.name=="trim"?ExprKind::TrimText:ExprKind::AsciiLower,Type::text(),{std::move(receiver)},{},{},{},input.span};
            }
        }
        if (!method && receiver.type.is_blob()) {
            if (auto kind=binary_blob_method(input.name)) {
                const bool bounded=*kind==ExprKind::EqIgnoreAsciiCase && receiver.type==Type::bytes();
                if ((input.args.size()!=2 && !(bounded && input.args.size()==4)) || !input.labels.empty() ||
                    !input.specialization.empty() || !input.owner_specialization.empty() ||
                    input.args[1].argument_mode!=ParameterMode::Value)
                    fail("E_ARGUMENT",receiver.type.display()+"."+input.name+" takes one positional "+receiver.type.display()+
                         (bounded?" and optional UInt[64] start and stop":""),input.span);
                auto type=receiver.type;
                auto other=expr(input.args[1],nesting+1,&type);
                expect(other.type,type,other.span);
                auto result=Type::boolean();
                if (*kind==ExprKind::SplitOnce || *kind==ExprKind::RSplitOnce)
                    result=Type::option(Type::tuple({type,type}));
                else if (*kind==ExprKind::StripPrefix || *kind==ExprKind::StripSuffix)
                    result=Type::option(type);
                Expression out{*kind,result,{std::move(receiver),std::move(other)},{},{},{},input.span};
                auto u64=Type::natural(64);
                for (std::size_t i=2;i<input.args.size();++i) {
                    if (input.args[i].argument_mode!=ParameterMode::Value)
                        fail("E_ARGUMENT","Bytes.eq_ignore_ascii_case requires ordinary offsets",input.span);
                    out.args.push_back(expr(input.args[i],nesting+1,&u64));
                    expect(out.args.back().type,u64,out.args.back().span);
                }
                return out;
            }
        }
        if (!method && receiver.type.is_text() && input.name=="slice_bytes") {
            if (input.args.size()!=3 || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || input.args[1].argument_mode!=ParameterMode::Value ||
                input.args[2].argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT","Text.slice_bytes takes two positional UInt[64] byte offsets",input.span);
            auto u64=Type::natural(64);
            Expression out{ExprKind::TextByteSlice,Type::option(Type::text()),{std::move(receiver)},{},{},{},input.span};
            for (std::size_t i=1;i<3;++i) {
                auto offset=expr(input.args[i],nesting+1,&u64);
                expect(offset.type,u64,offset.span);
                out.args.push_back(std::move(offset));
            }
            return out;
        }
        if (!method && receiver.type.is_text() && (input.name=="trim_byte_range" || input.name=="next_field_byte_range" || input.name=="prev_field_byte_range")) {
            bool trim=input.name=="trim_byte_range";
            if (input.args.size()!=(trim?1u:2u) || !input.labels.empty() || !input.specialization.empty() ||
                !input.owner_specialization.empty() || (!trim && input.args[1].argument_mode!=ParameterMode::Value))
                fail("E_ARGUMENT",trim?"Text.trim_byte_range takes no arguments":
                    "Text."+input.name+" takes one positional UInt[64] byte offset",input.span);
            auto u64=Type::natural(64);
            auto pair=Type::tuple({u64,u64});
            auto kind=input.name=="prev_field_byte_range"?ExprKind::PreviousField:ExprKind::TextBounds;
            Expression out{kind,trim?pair:Type::option(pair),{std::move(receiver)},{},{},{},input.span};
            if (!trim) {
                auto start=expr(input.args[1],nesting+1,&u64);
                expect(start.type,u64,start.span);
                out.args.push_back(std::move(start));
            }
            return out;
        }
        if (!method && ((receiver.type.is_text() && (input.name=="find_byte_offset" || input.name=="rfind_byte_offset")) ||
                        (receiver.type==Type::bytes() && (input.name=="find" || input.name=="rfind" ||
                                                          input.name=="find_any" || input.name=="skip_any")))) {
            const bool reverse=input.name=="rfind" || input.name=="rfind_byte_offset";
            const auto pattern=receiver.type;
            auto name=pattern.display()+"."+input.name;
            const bool range=pattern==Type::bytes();
            if (input.args.size()<2 || input.args.size()>(range?4u:3u) || !input.labels.empty() ||
                !input.specialization.empty() || !input.owner_specialization.empty())
                fail("E_ARGUMENT",name+" takes positional "+pattern.display()+" and optional UInt[64] "+(reverse?"stop":"start")+
                     (range?" or UInt[64] start and stop":""),input.span);
            std::vector<Expression> args;
            args.push_back(std::move(receiver));
            for (std::size_t i=1;i<input.args.size();++i) {
                if (input.args[i].argument_mode!=ParameterMode::Value)
                    fail("E_ARGUMENT",name+" requires ordinary arguments",input.span);
                auto type=i==1?pattern:Type::natural(64);
                args.push_back(expr(input.args[i],nesting+1,&type));
                expect(args.back().type,type,args.back().span);
            }
            if (input.name=="skip_any")
                return {ExprKind::SkipAnyByte,Type::natural(64),std::move(args), {},{}, {},input.span};
            auto kind=reverse?ExprKind::RFindBytes:input.name=="find_any"?ExprKind::FindAnyByte:ExprKind::FindBytes;
            return {kind,Type::option(Type::natural(64)),std::move(args), {},{}, {},input.span};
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
        auto library_hint=[&] {
            return method_hint(receiver.type,input,namespaces_,[&](const std::string& name) {
                return bindings_.contains(name) || signatures_.contains(name) || signatures_.contains(constant_key(name));
            });
        };
        if (!method && receiver.type.is_blob() && (input.name=="parse_float" || input.name=="parse_int")) {
            const bool integer=input.name=="parse_int";
            if (input.args.size()>2 || (input.args.size()==2 &&
                (input.args[1].argument_mode!=ParameterMode::Value ||
                 (!input.labels.empty() && !input.labels[1].empty() && input.labels[1]!="max_bytes"))))
                fail("E_ARGUMENT",input.name+" accepts an optional UInt[64] max_bytes",input.span);
            auto result=integer?Type::integer_parse_result:Type::float_parse_result;
            auto target=conversion_target(input,nesting,expected,result);
            if (!target && integer)
                fail("E_INFER","parse_int requires a fixed integer type, e.g. parse_int::[UInt[64]](), or an expected Result type"+
                     library_hint(),input.span);
            if (!target) fail("E_INFER","parse_float requires a Float type argument or an expected Result type",input.span);
            check_type(*target,limits_,input.span);
            if (integer && !target->is_fixed_integer()) fail("E_TYPE","parse_int expects Int[N] or UInt[N]",input.span);
            if (!integer && !target->is_float()) fail("E_TYPE","parse_float expects Float[32] or Float[64]",input.span);
            Expression out{integer?ExprKind::ParseInt:ExprKind::ParseFloat,result(*target),{std::move(receiver)}, {},{}, {},input.span};
            if (input.args.size()==2) {
                auto size=Type::natural(64);
                out.args.push_back(expr(input.args[1],nesting+1,&size));
                expect(out.args.back().type,size,out.args.back().span);
            }
            return out;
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
            auto conversion=conversion_target(input,nesting,expected,Type::conversion_result);
            if (!conversion) fail("E_INFER","try_as requires a target type or an expected Result type",input.span);
            const auto& target=*conversion;
            check_type(target,limits_,input.span);
            const auto& base=target.is_distinct()?target.elements[0]:target;
            if (!base.is_integer() && !target.is_char()) fail("E_TYPE","integer try_as requires an integer, integer distinct or Char target",input.span);
            auto result=Type::conversion_result(target);
            check_type(result,limits_,input.span);
            return {ExprKind::TryConvert,std::move(result),{std::move(receiver)}, {},{}, {},input.span};
        }
        if (!method) {
            auto message="type "+receiver.type.display()+" has no receiver method '"+input.name+"'";
            if (input.name=="length" || input.name=="len" || input.name=="scalar_length" || input.name=="byte_length") {
                if (receiver.type.is_text())
                    message+=". Use scalar_length() for Unicode scalars or byte_length() for UTF-8 bytes";
                else if (receiver.type.is_blob())
                    message+=". Use byte_length() to count bytes";
                else if (receiver.type.is_collection())
                    message+=". Use length() to count elements";
            } else {
                auto suggestion=library_hint();
                if (suggestion.empty())
                    suggestion=receiver_spelling(receiver.type,input,scope?std::string_view(scope->module):std::string_view{});
                message+=suggestion;
            }
            fail("E_NAME",std::move(message),input.callee_span());
        }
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
    // A literal product can use known children before the rest of the
    // enclosing generic call is solved. Do not feed a caller's holes into
    // ordinary nested calls or use them as concrete collection types.
    static bool partial_context(const Expr& value,const Type& hint) {
        return hint.is_callable() || hint.is_reader() ||
            (value.kind==ExprKind::Tuple && hint.is_tuple() && value.args.size()==hint.elements.size()) ||
            (value.kind==ExprKind::Record && hint.kind==TypeKind::Record) ||
            (!value.target && !value.args.empty() &&
             ((value.kind==ExprKind::List && hint.is_list()) ||
              (value.kind==ExprKind::Array && hint.is_array() && value.args.size()==hint.extent)));
    }
    static const Type* product_hint(const Expr& value,const Type& hint) {
        if (!symbolic(hint)) return &hint;
        if (hint.is_callable() && value.kind!=ExprKind::Name && value.kind!=ExprKind::Field &&
            value.kind!=ExprKind::Lambda) return nullptr;
        return partial_context(value,hint)?&hint:nullptr;
    }
    static const Type* product_element(const Expr& value,const Type& hint,std::size_t i) {
        if (value.kind==ExprKind::Tuple && hint.is_tuple() && value.args.size()==hint.elements.size())
            return &hint.elements[i];
        if (value.kind!=ExprKind::Record || hint.kind!=TypeKind::Record || i>=value.labels.size()) return nullptr;
        // Record fields are canonicalized by name, expressions stay in source order.
        const auto& label=value.labels[i];
        auto field=std::lower_bound(hint.fields.begin(),hint.fields.end(),label);
        if (field==hint.fields.end() || *field!=label) return nullptr;
        return &hint.elements[field-hint.fields.begin()];
    }
    // Keep the checked product while other arguments settle. A numeric
    // literal can wait for its own slot without hiding a typed sibling.
    // Retype numeric operands only. Calls in independent counts stay intact.
    bool infer_product(const Expr& raw,Expression& value,const Type& pattern,
                       std::vector<InferenceSlot>& slots,ArgumentInference& evidence,
                       bool defaults,bool& waiting,std::size_t nesting) {
        evidence.current=&value;
        const bool tuple=raw.kind==ExprKind::Tuple && value.kind==ExprKind::Tuple && pattern.is_tuple();
        const bool record=raw.kind==ExprKind::Record && value.kind==ExprKind::Construct &&
            pattern.kind==TypeKind::Record && value.type.fields==pattern.fields;
        if ((tuple || record) && pattern.elements.size()==value.args.size()) {
            for (std::size_t i=0;i<pattern.elements.size();++i) {
                auto pos=record?value.order.at(i):i;
                auto& child=value.args.at(pos);
                if (!infer_product(raw.args.at(pos),child,pattern.elements[i],slots,evidence,
                                   defaults,waiting,nesting+1)) return false;
                if (value.type.elements[i]!=child.type) value.type.elements[i]=child.type;
            }
            return true;
        }
        if (pattern.kind==TypeKind::GenericParam && pattern.bits<slots.size() &&
            (integer_expression_shape(raw) || float_literal_shape(raw))) {
            const auto& slot=slots[pattern.bits];
            if (!slot && !defaults) {
                waiting=true;
                return true;
            }
            if (slot && *slot!=value.type) {
                if (slot->is_fixed_integer() && integer_expression_shape(raw))
                    value=contextual_integer(std::move(value),*slot);
                else if (slot->is_float() && float_literal_shape(raw))
                    value=expr(raw,nesting,&*slot);
            }
        }
        return infer_type(pattern,value.type,slots,&evidence,&value);
    }
    // A structural item may have independent evidence for each field.
    // These keys borrow nodes of the argument hint only while checking it.
    using ItemOrigins=std::unordered_map<const Type*,const Span*>;
    const ItemOrigins* item_origins_{};
    const Span* item_origin_for(const Type* hint) const {
        if (!hint || !item_origins_) return nullptr;
        auto found=item_origins_->find(hint);
        return found==item_origins_->end()?nullptr:found->second;
    }
    // Literal syntax fixes the collection family. For S: Iterable[C],
    // C: Iterator[T], a known T can guide the elements without guessing S
    // for a named value or bypassing the normal conformance proof.
    const Span* iterable_literal_hint(const Expr& arg,const Signature& sig,Type& hint,
                                      const std::vector<InferenceSlot>& slots,
                                      const ArgumentInference& evidence,ItemOrigins& origins) {
        if (hint.kind!=TypeKind::GenericParam || hint.bits>=sig.constraints.size() ||
            arg.target || (arg.kind!=ExprKind::List && arg.kind!=ExprKind::Array) ||
            arg.args.size()>UINT32_MAX) return nullptr;
        for (const auto& source:sig.constraints[hint.bits]) {
            if (source.nominal!="Iterable" || source.type_arguments.size()!=1) continue;
            const auto& cursor=source.type_arguments.front();
            if (cursor.kind!=TypeKind::GenericParam || cursor.bits>=sig.constraints.size()) continue;
            for (const auto& contract:sig.constraints[cursor.bits]) {
                if (contract.nominal!="Iterator" || contract.type_arguments.size()!=1) continue;
                const auto& pattern=contract.type_arguments.front();
                std::size_t nodes=0;
                auto item=substitute(pattern,slots,1,nodes,arg.span);
                // Open products still constrain individual fields. Only
                // structural literals can resolve their remaining holes.
                if (symbolic(item) && (arg.args.empty() ||
                    !(item.is_tuple() || item.kind==TypeKind::Record || item.is_list() || item.is_array())))
                    continue;
                hint=arg.kind==ExprKind::List?Type::list(std::move(item)):
                    Type::array(std::move(item),static_cast<std::uint32_t>(arg.args.size()));
                if (pattern.kind==TypeKind::GenericParam) return evidence.origins.at(pattern.bits);
                llvm::SmallVector<std::pair<const Type*,const Type*>,8> pending{{&pattern,&hint.elements[0]}};
                while (!pending.empty()) {
                    auto [field,resolved]=pending.pop_back_val();
                    if (field->kind==TypeKind::GenericParam) {
                        if (auto* site=evidence.origins.at(field->bits)) origins.emplace(resolved,site);
                    } else if (field->kind==resolved->kind && field->elements.size()==resolved->elements.size() &&
                               (field->is_tuple() || field->kind==TypeKind::Record || field->is_list() || field->is_array())) {
                        for (std::size_t i=0;i<field->elements.size();++i)
                            pending.emplace_back(&field->elements[i],&resolved->elements[i]);
                    }
                }
                return nullptr;
            }
        }
        return nullptr;
    }
    // A take parameter normally receives a temporary produced by ?. Preserve
    // that behavior for copyable containers. A noncopyable local must move
    // before the first tag test, including on the early-return edge.
    static Expression& propagation_source(Expression& value) {
        auto* source=&value;
        while (source->kind==ExprKind::Propagate) source=&source->args.at(0);
        return *source;
    }
    Expression call_argument(const Expr& arg,std::size_t nesting,const Type* expected=nullptr,const Span* origin=nullptr) {
        if (expected && is_byte_range(*expected)) {
            auto id=view_id(arg);
            if (!id || output_.locals[*id].type!=Type::bytes())
                fail("E_ACCESS","expected a byte range bound with val name = borrow raw[begin:end]",arg.span);
            // Forward a parameter unchanged. Repacking the same owner at every
            // call would retain a full logical buffer per stack frame.
            for (auto [carrier,owner]:output_.range_parameters)
                if (owner==*id) return local_value(carrier,arg.span);
            const auto bounds=*output_.locals[*id].view;
            return {ExprKind::Construct,*expected,{local_value(*id,arg.span),local_value(bounds.begin,arg.span),
                    local_value(bounds.length,arg.span)},{},{},{},arg.span};
        }
        if (arg.argument_mode==ParameterMode::Value) return expr(arg,nesting,expected,false,origin);
        auto ordinary=arg;ordinary.argument_mode=ParameterMode::Value;
        if (arg.argument_mode==ParameterMode::Inout && expected && expected->is_reader()) {
            auto id=reader_id(ordinary);
            if (!id) fail("E_ACCESS","inout Reader requires a scoped reader or reader parameter",arg.span);
            return local_value(*id,arg.span);
        }
        auto value=expr(ordinary,nesting,expected);
        if (arg.argument_mode==ParameterMode::Take && value.kind==ExprKind::Propagate) {
            auto& source=propagation_source(value);
            if (source.kind==ExprKind::Name && source.local &&
                noncopyable_type(source.type,source.span,signatures_,dependencies_))
                source=transfer_value(std::move(source));
        }
        if ((arg.argument_mode==ParameterMode::Take || arg.argument_mode==ParameterMode::Inout) &&
            ordinary.kind!=ExprKind::Cast && value.kind==ExprKind::FunctionWiden && expression_place(value.args[0]))
            fail("E_TYPE","take/inout of a callable place requires its exact function type; implicit effect widening would change the place contract",arg.span);
        return value;
    }
    bool stream_source(const Expr& e) {
        if (e.kind!=ExprKind::Call) return false;
        const bool standard=e.name=="stdin.lines" || e.name=="stdin.chunks" || e.name=="stdin.text_chunks";
        return (standard || e.name=="files.lines" || e.name=="files.chunks" || e.name=="files.text_chunks") &&
            !bindings_.contains(standard?"stdin":"files") && visible_callee(e)==e.name && !signatures_.contains(e.name);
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
    [[noreturn]] static void excess_arguments(const Expr& input,std::size_t count,bool receiver) {
        // Type.method(take object, ...) spells out the receiver. In
        // object.method(...) the compiler supplied it in the first slot.
        const bool implicit=receiver && count && input.args.front().argument_mode!=ParameterMode::Take;
        auto limit=count-implicit;
        auto actual=input.args.size()-implicit;
        fail("E_ARGUMENT","'"+call_display(input.name)+"' accepts "+
             (limit?"at most "+std::to_string(limit):"no")+
             (limit==1?" argument, got ":" arguments, got ")+std::to_string(actual),input.args[count].span);
    }
    // Map source arguments to parameters without changing evaluation order.
    std::vector<std::size_t> argument_positions(const Expr& input,std::span<const std::string> names,
                                                std::size_t count,Expression& out,const Type* constructed=nullptr,
                                                bool receiver=false) {
        if (input.labels.empty() && input.args.size()>count) excess_arguments(input,count,receiver);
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
                    if (next==count) excess_arguments(input,count,receiver);
                    pos=next++;
                } else {
                    named=true;
                    auto it=std::find(names.begin(),names.end(),label);
                    if (it==names.end()) {
                        // Later labels are already spoken for. Positional
                        // arguments, including a bound self, occupy earlier slots.
                        std::unordered_set<std::string_view> later(input.labels.begin()+i+1,input.labels.end());
                        SpellingHint hint(label);
                        for (std::size_t j=0;j<count;++j) {
                            const auto& candidate=names[j];
                            if (supplied[j] || !hint.accepts(candidate) || later.contains(candidate)) continue;
                            if (constructed && field_restriction(*constructed,candidate,site)) continue;
                            hint.consider(candidate);
                        }
                        fail("E_ARGUMENT","unknown parameter or field '"+label+"'"+hint.suffix(),site);
                    }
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
        static const std::string capture_names[]{"executable","arguments","timeout_ms","stdin","max_output_bytes"};
        static const std::string pipeline_names[]{"commands","timeout_ms","stdin","max_output_bytes"};
        const std::span<const std::string> names=pipeline?std::span<const std::string>(pipeline_names):
                                                         std::span<const std::string>(capture_names);
        if (input.args.empty() || !input.specialization.empty())
            fail("E_ARGUMENT",pipeline?"process.pipeline expects commands and optional timeout_ms, stdin, max_output_bytes":
                                        "process.capture expects executable and optional arguments, timeout_ms, stdin, max_output_bytes",s);
        Expression out{pipeline?ExprKind::ProcessPipeline:ExprKind::ProcessCapture,
                       pipeline?Type::pipeline_result():Type::process_result(),{},{},{},{},s};
        auto positions=argument_positions(input,names,names.size(),out);
        if (out.order.empty()) {
            out.order.resize(names.size(),UINT32_MAX);
            std::iota(out.order.begin(),out.order.begin()+input.args.size(),0);
        }
        if (out.order[0]==UINT32_MAX) fail("E_ARGUMENT","missing required parameter '"+names[0]+"'",s);
        auto words=Type::list(Type::text());
        const auto timeout=names.size()-3;
        for (std::size_t i=0;i<input.args.size();++i) {
            const auto& arg=input.args[i];
            auto pos=positions[i];
            if (arg.argument_mode!=ParameterMode::Value)
                fail("E_ARGUMENT","expected value argument '"+names[pos]+"'",arg.span);
            if (pos==timeout) out.args.push_back(timeout_argument(arg,nesting+1));
            else {
                auto type=pos==0?(pipeline?Type::list(words):Type::text()):pos==1?words:
                          pos==timeout+1?Type::bytes():Type::natural(64);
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
        if (out.order.back()==UINT32_MAX) {
            out.order.pop_back();
            if (out.order.back()==UINT32_MAX) out.order.pop_back();
        } else if (out.order[timeout+1]==UINT32_MAX) {
            out.order[timeout+1]=out.args.size();
            out.args.push_back({ExprKind::Literal,Type::bytes(),{},{},{},Value::blob(Type::bytes(),""),s});
        }
        return out;
    }
    std::string call_hint(const std::string& name,const Span& at) const {
        if (name.size()<3 || name.find('.')!=name.npos) return {};
        SpellingHint hint(name);
        auto consider=[&](const std::string& candidate,const Signature& sig) {
            if (sig.missing || sig.variant || sig.receiver || sig.constant || bindings_.contains(candidate)) return;
            hint.consider(candidate);
        };
        // Compare with the names the caller can actually write. Do not
        // register speculative lookups as dependencies of a session.
        if (const auto* scope=namespaces_?namespaces_->file(at.file):nullptr) {
            for (const auto& [candidate,target]:scope->direct) {
                if (!hint.accepts(candidate) || namespaces_->lookup(candidate,at)!=target) continue;
                auto it=signatures_.find(target);
                if (it!=signatures_.end()) consider(candidate,it->second);
            }
            if (scope!=&namespaces_->interactive) return hint.suffix();
        }
        // Unqualified declarations in standalone units and REPL cells.
        for (const auto& [candidate,sig]:signatures_)
            if (hint.accepts(candidate)) consider(candidate,sig);
        return hint.suffix();
    }
    Expression resolve_call(const Expr& input,std::size_t nesting,const Type* expected,bool bare=false,
                            std::optional<Expression> receiver={},std::vector<Type> owner_arguments={},bool acquire=false) {
        const auto& s=input.span;
        auto consume=[&](BoundMethod& method,const Type& target,std::optional<Expression> object) {
            if (!input.labels.empty() && !input.labels[0].empty() && input.labels[0]!="self")
                fail("E_ARGUMENT","consuming receiver must be the first explicit argument",input.args[0].span);
            if (!object) object=call_argument(input.args[0],nesting+1,&target);
            expect(object->type,target,object->span);
            auto call=input;
            call.name=method.key;
            call.target.reset();
            call.owner_specialization.clear();
            return resolve_call(call,nesting,expected,false,std::move(object),std::move(method.owner_arguments));
        };
        if (!receiver && input.target && input.kind==ExprKind::Call) {
            auto dot=input.name.find('.');
            if (dot==std::string::npos || input.args.empty() || input.args[0].argument_mode!=ParameterMode::Take)
                fail("E_HIR","invalid consuming method target",s);
            auto member=input.name.substr(dot+1);
            auto method=find_method(signatures_,*input.target,member,s,
                [&](const auto& key,const auto& sig){consult(key,sig,true);},true,&conformance_work_,limits_.interface_checks);
            if (!method || method->signature->mode(0)!=ParameterMode::Take)
                fail("E_ACCESS","type "+input.target->display()+" has no method '"+member+"' with a 'take self' receiver",input.callee_span());
            return consume(*method,*input.target,{});
        }
        if (!receiver && !bare) if (auto alias=generic_alias(input.name)) {
            if (!input.owner_specialization.empty()) fail("E_INFER","a function has no owner type arguments",s);
            auto found=signatures_.find(alias->target);
            if (alias->prefix.empty())
                return named_call(input,nesting,expected,false,{}, {},acquire,found,alias->target);
            auto call=input;
            call.specialization=alias->arguments(input);
            return named_call(call,nesting,expected,false,{}, {},acquire,found,alias->target);
        }
        auto name=receiver?input.name:visible_callee(input);
        auto dot=name.find('.');
        auto root=name.substr(0,dot);
        // The parser preserves simple X.method() as a qualified call. A
        // constant receiver must follow the same method path as a literal.
        if (constant_calls_ && !receiver && !bindings_.contains(root) && !signatures_.contains(constant_key(root)) &&
            constant_calls_->constants.contains(constant_key(root)))
            throw RequiredDeclaration{constant_key(root),s};
        if (!receiver && !bindings_.contains(root) && signatures_.contains(constant_key(root))) {
            if (dot==std::string::npos) fail("E_TYPE","a constant is not callable",s);
            auto member=input;
            member.kind=ExprKind::MemberCall;
            member.name=name.substr(dot+1);
            // Explicit type arguments belong to the method, not its receiver.
            auto value=constant_value(root,Expr{ExprKind::Name,{},root,{},s});
            member.args.insert(member.args.begin(),Expr{ExprKind::Literal,{},{},value->literal,s});
            if (!member.labels.empty()) {
                member.labels.insert(member.labels.begin(),"");
                member.label_spans.insert(member.label_spans.begin(),s);
            }
            return resolve_member(member,nesting,expected);
        }
        if (constant_calls_ && constant_calls_->prepare_method && !receiver &&
            dot!=std::string::npos && !bindings_.contains(root)) {
            if (!signatures_.contains(root)) constant_calls_->request(root,s);
            auto owner=signatures_.find(root);
            auto member=name.substr(dot+1);
            if (owner!=signatures_.end() && owner->second.constructor)
                constant_calls_->prepare_method(expand(owner->second,s).result,member);
            else if (root=="Int") constant_calls_->prepare_method(Type::big_integer(),member);
            else if (root=="Bool") constant_calls_->prepare_method(Type::boolean(),member);
            else if (root=="Unit") constant_calls_->prepare_method(Type::unit(),member);
        }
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
                    target=instantiate(owner->second.result,input.owner_specialization.values(),limits_,s);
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
                        consult(owner->first,owner->second,true);
                        attempt.commit();
                        return consume(*method,*target,std::move(object));
                    }
                }
            }
        }
        if (!input.owner_specialization.empty()) {
            if (receiver || dot==std::string::npos || bindings_.contains(root))
                fail("E_INFER","explicit owner specialization requires a type namespace",s);
            if (constant_calls_ && constant_calls_->prepare_variant)
                constant_calls_->prepare_variant(name,expected,s);
            auto owner=observe_signature("<type:"+root+">");
            if (owner==signatures_.end()) owner=observe_signature("<enum:"+root+">");
            if (owner==signatures_.end()) fail("E_NAME","unknown generic type namespace '"+root+"'",s);
            auto target=instantiate(owner->second.result,input.owner_specialization.values(),limits_,s);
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
            if ((input.args.size()!=3 && input.args.size()!=4) || !input.labels.empty() || !input.specialization.empty())
                fail("E_HIR","invalid internal range advancement",s);
            auto current=expr(input.args[0],nesting+1);
            auto stop=expr(input.args[1],nesting+1,&current.type);
            auto step=expr(input.args[2],nesting+1);
            if (!current.type.is_integer() || current.type!=stop.type || !step.type.is_integer())
                fail("E_TYPE","range endpoints must share an exact integer type and step must be integer",s);
            auto type=current.type;
            std::vector<Expression> args{std::move(current),std::move(stop),std::move(step)};
            if (input.args.size()==4) {
                auto count=Type::natural(64);
                args.push_back(expr(input.args[3],nesting+1,&count));
            }
            return {ExprKind::RangeAdvance,std::move(type),std::move(args), {},{}, {},s};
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
        if ((name=="files.append_bytes" || name=="files.replace_bytes" || name=="files.read_at") && !receiver && !bare && !signatures_.contains(name)) {
            Signature missing; missing.missing=true; dependency(name,std::move(missing));
            const bool read_at=name=="files.read_at";
            const bool replace=name=="files.replace_bytes";
            const auto signature=read_at?" expects path, offset and count":
                replace?" expects path, data, expected_size and expected_prefix":
                        " expects path, data, expected_size and optional expected_prefix";
            if ((input.args.size()!=3 || replace) && (input.args.size()!=4 || read_at))
                fail("E_ARGUMENT",name+signature,s);
            if (!input.specialization.empty())
                fail("E_ARGUMENT",name+signature,s);
            const Type types[]={Type::text(),read_at?Type::natural(64):Type::bytes(),Type::natural(64),Type::bytes()};
            const char* labels[]={"path",read_at?"offset":"data",read_at?"count":"expected_size","expected_prefix"};
            std::vector<Expression> args;
            for (std::size_t i=0;i<input.args.size();++i) {
                if (input.args[i].argument_mode!=ParameterMode::Value ||
                    (i<input.labels.size() && !input.labels[i].empty() && input.labels[i]!=labels[i]))
                    fail("E_ARGUMENT",name+signature,s);
                const bool data=!read_at && i==1;
                auto hint=data && input.args[i].kind==ExprKind::List?Type::list(Type::bytes()):types[i];
                args.push_back(expr(input.args[i],nesting+1,&hint));
                if (!data || args.back().type!=Type::list(Type::bytes()))
                    expect(args.back().type,hint,args.back().span);
            }
            if (read_at)
                return {ExprKind::FilesReadAt,Type::result(Type::bytes(),Type::file_error()),std::move(args),{},{},{},s};
            return {replace?ExprKind::FilesReplaceBytes:ExprKind::FilesAppendBytes,Type::result(Type::boolean(),Type::file_error()),std::move(args),{},{},{},s};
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
                if (!text_file && input.args[1].kind==ExprKind::List) payload=Type::list(Type::bytes());
                args.push_back(expr(input.args[1],nesting+1,&payload));
                if (text_file || args[1].type!=Type::list(Type::bytes()))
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
            if (input.args.empty() || input.args.size()>2 || !input.specialization.empty() || !input.labels.empty())
                fail("E_ARGUMENT","array.fill takes a value and an optional positional compile-time length",s);
            const auto* array=expected && expected->is_array()?expected:nullptr;
            auto value=expr(input.args[0],nesting+1,array?&array->elements[0]:nullptr);
            auto extent=array_extent(input,nesting,"array.fill",array);
            if (!extent && value.type.contains_result())
                fail("E_MUST_USE","zero-length array.fill cannot discard a Result-bearing value",value.span);
            auto result=Type::array(value.type,extent);
            check_type(result,limits_,s);
            return {ExprKind::ArrayFill,std::move(result),{std::move(value)}, {},{}, {},s};
        }
        if (constant_calls_ && !signatures_.contains(name)) constant_calls_->request(name,s);
        auto found=callable(name,expected,s);
        if (found==signatures_.end()) {
            if (!receiver && !bare && stream_source(input)) {
                auto example=input.name+(input.name.starts_with("stdin.")?"()":"(path)");
                fail("E_ACCESS",input.name+" opens a scoped reader. Use 'for item in "+example+
                     ":' or 'with val rows = "+example+":' and pass 'inout rows' to a reader function",
                     input.callee_span());
            }
            fail("E_NAME","unknown or ambiguous function/constructor '"+input.name+"'"+
                 (receiver?std::string{}:call_hint(input.name,s)),input.callee_span());
        }
        return named_call(input,nesting,expected,bare,std::move(receiver),std::move(owner_arguments),acquire,found,name);
    }
    static bool constructor_candidate(const Expr& arg) {
        const bool qualified=arg.kind==ExprKind::Field && arg.args.size()==1 &&
            arg.args[0].kind==ExprKind::Name && arg.args[0].specialization.empty();
        return (arg.kind==ExprKind::Call || arg.kind==ExprKind::Name || qualified) &&
            arg.argument_mode==ParameterMode::Value && !arg.target &&
            arg.specialization.empty() && arg.owner_specialization.empty();
    }
    // Repeated value parameters can contribute different positions of
    // the same product. Keep indices in source order, even for named calls.
    using ArgumentRows=std::vector<std::vector<std::size_t>>;
    static ArgumentRows argument_rows(const Expr& input,const Signature& sig,
                                      const std::vector<std::size_t>& positions) {
        ArgumentRows groups;
        if (input.args.size()<2) return groups;
        std::map<std::pair<ExprKind,std::string>,std::size_t> index;
        for (std::size_t i=sig.receiver?1:0;i<input.args.size();++i) {
            const auto& arg=input.args[i];
            if ((!branch_literal(arg.kind) && !constructor_candidate(arg)) ||
                arg.target || arg.argument_mode!=ParameterMode::Value) continue;
            const auto& pattern=sig.parameters[positions[i]];
            if (!symbolic(pattern)) continue;
            auto kind=constructor_candidate(arg)?ExprKind::VariantConstruct:arg.kind;
            auto [entry,added]=index.emplace(std::pair(kind,pattern.str()),groups.size());
            if (added) groups.emplace_back();
            auto& group=groups[entry->second];
            if (group.empty() || pattern==sig.parameters[positions[group.front()]]) group.push_back(i);
        }
        std::erase_if(groups,[](const auto& group){return group.size()<2;});
        return groups;
    }
    void prepare_argument_rows(const Expr& input,const Signature& sig,const std::vector<std::size_t>& positions,
                               const ArgumentRows& groups,const std::vector<InferenceSlot>& inferred,
                               std::vector<std::optional<Expression>>& typed,std::vector<bool>& delayed,
                               bool defaults,bool& waiting,std::exception_ptr& missing,std::size_t nesting) {
        for (const auto& group:groups) {
            if (std::any_of(group.begin(),group.end(),[&](auto i){return typed[i].has_value();})) continue;
            const auto i=group.front();
            std::size_t nodes=0;
            auto hint=substitute(sig.parameters[positions[i]],inferred,1,nodes,input.args[i].span);
            if (!symbolic(hint)) continue;
            // For a product pattern, infer_product defers individual
            // numbers while binding typed siblings to the same slot.
            // Delaying the entire product would hide that evidence.
            if (!defaults && branch_literal(input.args[i].kind) && !hint.is_tuple() && hint.kind!=TypeKind::Record &&
                std::any_of(group.begin(),group.end(),[&](auto pos){
                    return needs_numeric_context(input.args[pos]);
                })) {
                waiting=true;
                for (auto pos:group) delayed[pos]=true;
                continue;
            }
            std::vector<Expression> values(group.size());
            Rows rows;
            for (auto pos:group) rows.push_back({&input.args[pos],&values[rows.size()]});
            Attempt attempt(*this);
            try {
                if (!resolve_shared_shape(rows,&hint,nesting)) continue;
                attempt.commit();
                for (std::size_t j=0;j<group.size();++j) typed[group[j]]=std::move(values[j]);
            } catch (const Diagnostic& error) {
                if (error.code!="E_INFER" && error.code!="E_NAME") throw;
                if (!missing) missing=std::current_exception();
                for (auto pos:group) delayed[pos]=true;
            }
        }
    }
    // Render only the public type arguments, never the substituted
    // storage fields. Unknowns use their declared names, not solver IDs.
    [[noreturn]] static void missing_constructor_type(const Signature& schema,
            const std::vector<InferenceSlot>& slots,const Expr& source,bool checked,
            const Expr* empty=nullptr,std::optional<std::size_t> collection_slot={}) {
        const auto& type=schema.fallible_constructor?schema.result.type_arguments.at(0):schema.result;
        auto name=type.kind==TypeKind::Struct?source.name:display_symbol(type.nominal);
        constexpr std::string_view suffix=".try_create";
        if (checked && name.ends_with(suffix)) name.resize(name.size()-suffix.size());
        std::string pattern=name+"[",missing;
        std::size_t count=0;
        for (std::size_t i=0;i<slots.size();++i) {
            if (i) pattern+=", ";
            if (slots[i]) pattern+=slots[i]->display();
            else {
                const auto& parameter=schema.type_parameters.at(i);
                if (collection_slot==i) pattern+=empty->kind==ExprKind::List?"List[...]":"Array[..., 0]";
                else pattern+=parameter;
                if (count++) missing+=", ";
                missing+="'"+parameter+"'";
            }
        }
        pattern+="]";
        if (checked) pattern="Result["+pattern+", ConstructionError]";
        std::string message="cannot infer ";
        if (empty) {
            auto kind=empty->kind==ExprKind::List?"List":"Array";
            message="empty "+std::string(kind)+" requires an element type to infer ";
        }
        message+=count==1?"generic parameter ":"generic parameters ";
        message+=missing+" of "+name;
        if (type.is_result() && count==1 && slots.size()==2)
            message+=slots[0]?" (error type)":" (success type)";
        message+=". Provide an expected type matching "+pattern;
        fail("E_INFER",std::move(message),empty?empty->span:source.span);
    }
    struct PreparedFields {
        std::vector<std::size_t> positions;
        std::vector<std::uint32_t> order;
        std::vector<Expression> args;
    };
    static std::string call_display(const std::string& name) {
        if (name.starts_with("<method:") && name.ends_with(">")) {
            auto dot=name.rfind('.');
            if (dot!=std::string::npos) return name.substr(dot+1,name.size()-dot-2);
        }
        return name;
    }
    // Check access and omitted defaults before inspecting field values,
    // whether inference is local to this call or shared with its siblings.
    std::vector<std::size_t> checked_positions(const Expr& input,const std::vector<std::string>& names,
                                               std::size_t count,const Type* constructed,
                                               const std::string& callee,Expression& out,bool receiver=false) {
        const auto& s=input.span;
        auto positions=argument_positions(input,names,count,out,constructed,receiver);
        if (constructed && constructed->kind==TypeKind::Struct)
            for (std::size_t i=0;i<positions.size();++i) {
                const auto& field=names.at(positions[i]);
                const auto& site=input.args[i].span;
                if (!input.labels.empty() && !input.labels[i].empty())
                    field_access(*constructed,field,site);
                else if (field_restriction(*constructed,field,site))
                    fail("E_VISIBILITY","positional argument "+std::to_string(i+1)+" of '"+
                         input.name+"' targets a module-only field",site);
            }
        if (input.args.size()<count) {
            if (out.order.empty()) {
                out.order.resize(count,UINT32_MAX);
                std::iota(out.order.begin(),out.order.begin()+input.args.size(),0);
            }
            if (names.size()!=count)
                fail("E_ARGUMENT","wrong number of arguments for '"+call_display(input.name)+"'",s);
            std::string missing;
            std::size_t total=0;
            constexpr std::size_t shown=4;
            for (std::size_t i=0;i<out.order.size();++i) {
                if (out.order[i]!=UINT32_MAX) continue;
                // Variant payloads have no defaults, even if a struct with a
                // similarly named field exists in the same scope.
                if (!constructed || constructed->kind==TypeKind::Struct) {
                    auto key=constructed?initializer_key(constructed->nominal,names[i]):parameter_key(callee,i);
                    if (constant_calls_ && !signatures_.contains(key)) constant_calls_->request(key,s);
                    if (observe_signature(key)!=signatures_.end()) continue;
                }
                if (constructed && field_restriction(*constructed,names[i],s))
                    fail("E_ARGUMENT","cannot construct '"+call_display(input.name)+
                         "' directly because a required field is module-only. Check the module for a public function that creates this value",s);
                if (++total<=shown) {
                    if (!missing.empty()) missing+=", ";
                    missing+="'"+names[i]+"'";
                }
            }
            if (total) {
                if (total>shown) missing+=" and "+std::to_string(total-shown)+" more";
                fail("E_ARGUMENT",std::string("missing required ")+(constructed?"field":"parameter")+
                     (total>1?"s ":" ")+missing+" of '"+call_display(input.name)+"'",s);
            }
        }
        return positions;
    }
    Expression named_call(const Expr& input,std::size_t nesting,const Type* expected,bool bare,
                          std::optional<Expression> receiver,std::vector<Type> owner_arguments,bool acquire,
                          Signatures::const_iterator found,const std::string& name,
                          PreparedFields* payload=nullptr) {
        const auto& s=input.span;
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
                if (call.specialization.size()==1) call.specialization={call.specialization.front(),Type::natural(1)};
            }
            return named_call(call,nesting,expected,false,{}, {},acquire,found,name);
        }
        auto sig=expand(found->second,s);
        if (sig.receiver!=receiver.has_value()) fail("E_ARGUMENT","receiver method requires a bound receiver",s);
        auto call_label=[&] { return call_display(input.name); };
        if (bare && (!sig.variant || !sig.parameters.empty())) fail("E_ARGUMENT","enum variant '"+call_label()+"' requires a payload",s);
        if (!bare && sig.variant && sig.parameters.empty()) fail("E_ARGUMENT","nullary enum variant is written without parentheses",s);
        const bool omitted=input.args.size()<sig.parameters.size();
        const auto& constructed=sig.fallible_constructor?sig.result.type_arguments.at(0):sig.result;
        if (omitted && sig.constructor && constructed.kind!=TypeKind::Struct &&
            (!sig.variant || sig.names.size()!=sig.parameters.size()))
            fail("E_ARGUMENT","wrong number of arguments for '"+call_label()+"'",s);
        Expression out{ExprKind::Call,Type::unit(),{}, {},{}, {},s};
        std::vector<std::size_t> positions;
        if (payload) {
            positions=std::move(payload->positions);
            out.order=std::move(payload->order);
        } else positions=checked_positions(input,sig.names,sig.parameters.size(),
                                          sig.constructor?&constructed:nullptr,found->first,out,sig.receiver);
        for (std::size_t i=0;i<input.args.size();++i) {
            auto required=sig.mode(positions[i]);
            auto supplied=input.args[i].argument_mode;
            if (required==ParameterMode::Inout && supplied!=ParameterMode::Inout &&
                !(i==0 && receiver && supplied==ParameterMode::Value))
                required_mode(input.args[i],required,sig.parameters.at(positions[i]),"mutating argument '"+sig.names.at(positions[i])+"'");
            if (required==ParameterMode::Take && supplied!=ParameterMode::Take) {
                if (i==0 && receiver)
                    fail("E_ACCESS","consuming receiver requires an explicit qualified call Type.method(take object, ...)",mode_site(input.args[i]));
                required_mode(input.args[i],required,sig.parameters.at(positions[i]),"consuming argument '"+sig.names.at(positions[i])+"'");
            }
            if (required==ParameterMode::Share && supplied!=ParameterMode::Share)
                required_mode(input.args[i],required,sig.parameters.at(positions[i]),"shared argument '"+sig.names.at(positions[i])+"'");
            if (sig.constructor && supplied==ParameterMode::Take && required==ParameterMode::Value) {
                if (input.args[i].kind!=ExprKind::Name && input.args[i].kind!=ExprKind::Propagate)
                    fail("E_MOVE","a constructor takes a whole binding",input.args[i].span);
                supplied=ParameterMode::Value; // mark the operand after inference
            }
            if (supplied!=ParameterMode::Value && supplied!=required)
                unexpected_mode(input.args[i],required,"parameter '"+sig.names.at(positions[i])+"'");
            out.argument_modes.push_back(required);
        }
        if (std::all_of(out.argument_modes.begin(),out.argument_modes.end(),[](auto m){return m==ParameterMode::Value;}))
            out.argument_modes.clear();
        std::vector<InferenceSlot> inferred(sig.type_parameters.size());
        if (owner_arguments.size()!=sig.owner_parameters || owner_arguments.size()>inferred.size())
            fail("E_HIR","generic method owner argument mismatch",s);
        for (std::size_t i=0;i<owner_arguments.size();++i) inferred[i]=owner_arguments[i];
        const bool propagate=expected && expected==propagation_hint_ && sig.result.is_result() &&
            (expected->is_result() || open_lambda());
        if (!propagate && expected && expected==propagation_hint_ && !expected->is_result() && sig.result.is_result())
            expected=nullptr;
        if (expected && expected==propagation_hint_ && !propagate && symbolic(*expected)) expected=nullptr;
        // Opposite wrappers cannot unify. Infer the actual payload from
        // the arguments before reporting a possible transpose, e.g. map.
        if (expected && expected==propagation_hint_ && expected->is_result() && is_option(sig.result))
            expected=nullptr;
        const bool match_expected=bind_type_prefix(input,sig,inferred) && expected;
        const bool opposite=match_expected && !propagate && !sig.constructor &&
            !symbolic(*expected) && !pending_result(*expected) &&
            ((expected->is_result() && is_option(expected->type_arguments[0]) && is_option(sig.result)) ||
             (is_option(*expected) && expected->type_arguments[0].is_result() && sig.result.is_result()));
        if (match_expected && !opposite) {
            auto match_result=[&](const Type& pattern,const Type& wanted,bool success) {
                ArgumentInference evidence;
                if (infer_type(pattern,wanted,inferred,&evidence)) return;
                auto related=binding_origin(input,sig,found->first,evidence);
                if (evidence.conflict && !sig.owner_parameters && *evidence.conflict<input.specialization.size() &&
                    !symbolic(wanted) && !pending_result(pattern)) {
                    std::size_t nodes=0;
                    auto actual=substitute(pattern,inferred,1,nodes,s);
                    fail("E_TYPE",std::string(success?"success type":"result")+" of '"+call_label()+
                         "' expected "+wanted.display()+", found "+display_pattern(actual,&sig,s),s,std::move(related));
                }
                if (success) fail("E_TYPE","incompatible success type for '"+call_label()+"'",s,std::move(related));
                fail("E_TYPE","result of '"+call_label()+"' cannot have expected type "+expected->display(),s,std::move(related));
            };
            if (propagate) {
                if (!symbolic(expected->type_arguments[0]))
                    match_result(sig.result.type_arguments[0],expected->type_arguments[0],true);
            } else if (pending_result(*expected) || (pending_result(sig.result) && expected->is_result())) {
                // A missing error argument is not a type argument to pass
                // to arbitrary generic callees. Only Ok needs a temporary
                // payload-free result until the body has been checked.
                if (sig.result.is_result()) {
                    match_result(sig.result.type_arguments[0],expected->type_arguments[0],true);
                    if (sig.variant==0 && inferred.size()==2) inferred[1]=expected->type_arguments[1];
                }
            } else match_result(sig.result,*expected,false);
        }
        // Preserve known halves of a contextual Result even when the other
        // type argument still depends on the callback body.
        const bool callback_variant=(callback_result_hint_ || open_lambda()) && nesting==1 && sig.variant &&
            sig.result.is_result() && inferred.size()==2;
        if (callback_variant && callback_result_hint_)
            for (std::size_t i=0;i<2;++i) {
                const auto& hint=callback_result_hint_->type_arguments[i];
                if (!inferred[i] && !symbolic(hint)) inferred[i]=hint;
            }
        if (!sig.constraints.empty()) infer_interface_arguments(found->second,inferred,s,found->first);
        auto* path=receiver_context(input,nesting);
        // A declared outer error can fill a hole (e.g. Ok(value)?), but
        // cannot override an explicit type, a receiver or an argument.
        const Type* fallback=propagate && expected->is_result() && !symbolic(expected->type_arguments[1])?
            &expected->type_arguments[1]:nullptr;
        auto complete_context=[&] {
            if ((!path && !fallback) || std::all_of(inferred.begin(),inferred.end(),[](const auto& slot){return bool(slot);})) return;
            if (path) infer_receiver(*path,sig.result,inferred);
            if (fallback) {
                auto candidate=inferred;
                if (infer_type(sig.result.type_arguments[1],*fallback,candidate))
                    inferred=std::move(candidate);
            }
            path=nullptr;
            fallback=nullptr;
        };
        if (inferred.empty()) {
            // Ordinary calls do not need speculative argument inference.
            for (std::size_t i=0;i<input.args.size();++i) {
                const auto& parameter=sig.parameters[positions[i]];
                auto actual=i==0 && receiver?std::move(*receiver):call_argument(input.args[i],nesting+1,&parameter);
                contextual_distinct_literal(actual,parameter,sig);
                if (actual.type!=parameter) argument_mismatch(actual,parameter,positions[i],&sig);
                out.args.push_back(std::move(actual));
            }
        } else {
            std::vector<std::optional<Expression>> typed(input.args.size());
            if (payload) for (std::size_t i=0;i<typed.size();++i)
                typed[i]=std::move(payload->args.at(i));
            ArgumentInference evidence{std::vector<const Span*>(inferred.size())};
            std::vector<std::size_t> pending(input.args.size());
            std::iota(pending.begin(),pending.end(),0);
            bool allow_literal_defaults=false;
            const auto groups=argument_rows(input,sig,positions);
            // Each retry must bind another parameter or enable literal
            // defaults once. Unrelated calls do not share a retry budget.
            while (!pending.empty()) {
                auto known=std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();});
                std::vector<std::size_t> deferred;
                std::exception_ptr first_error;
                bool waiting_for_default=false;
                std::optional<std::size_t> empty_field;
                std::vector<bool> delayed;
                if (!groups.empty()) {
                    delayed.resize(input.args.size());
                    prepare_argument_rows(input,sig,positions,groups,inferred,typed,delayed,allow_literal_defaults,
                                          waiting_for_default,first_error,nesting+1);
                }
                for (auto i:pending) {
                    if (!delayed.empty() && delayed[i]) {
                        deferred.push_back(i);
                        continue;
                    }
                    const auto& parameter=sig.parameters[positions[i]];
                    std::size_t nodes=0;
                    auto hint=substitute(parameter,inferred,1,nodes,input.args[i].span);
                    const bool input_loan=parameter.kind==TypeKind::GenericParam &&
                        parameter.bits<sig.constraints.size() && sig.mode(positions[i])==ParameterMode::Inout &&
                        std::any_of(sig.constraints[parameter.bits].begin(),sig.constraints[parameter.bits].end(),
                            [](const Type& ref){return ref.nominal=="Input";});
                    if (scoped_input(hint) && !parameter.is_reader() && !input_loan)
                        fail("E_ACCESS","a generic scoped input requires an inout parameter constrained by Input",input.args[i].span);
                    const bool retained=typed[i].has_value();
                    ItemOrigins origins;
                    const Span* item_origin=retained?nullptr:
                        iterable_literal_hint(input.args[i],sig,hint,inferred,evidence,origins);
                    llvm::SaveAndRestore<const ItemOrigins*> sites(item_origins_,origins.empty()?nullptr:&origins);
                    const bool open=symbolic(hint);
                    // Reuse already checked siblings of a pending numeric literal.
                    if (!retained) {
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
                        } else if (open) {
                            // A typed argument can anchor a literal before its default applies.
                            if (!allow_literal_defaults && (integer_expression_shape(input.args[i]) || float_literal_shape(input.args[i]) ||
                                (input.args.size()>1 && (parameter.kind==TypeKind::GenericParam || parameter.is_list() ||
                                  parameter.is_array()) && needs_numeric_context(input.args[i])))) {
                                waiting_for_default=true;
                                deferred.push_back(i);
                                continue;
                            }
                            Attempt attempt(*this);
                            try {
                                typed[i]=call_argument(input.args[i],nesting+1,
                                    partial_context(input.args[i],hint)?&hint:nullptr);
                                attempt.commit();
                            } catch (const Diagnostic& d) {
                                // A nested constructor/call may require a context,
                                // including ambiguous short names of enum variants.
                                if (d.code!="E_INFER" && d.code!="E_NAME") throw;
                                typed[i].reset();
                                deferred.push_back(i);
                                if (!first_error) {
                                    first_error=std::current_exception();
                                    const auto& arg=input.args[i];
                                    if (sig.constructor && d.code=="E_INFER" && d.span==arg.span &&
                                        arg.args.empty() && (arg.kind==ExprKind::List || arg.kind==ExprKind::Array))
                                        empty_field=i;
                                }
                                continue;
                            }
                        } else typed[i]=call_argument(input.args[i],nesting+1,&hint,item_origin);
                    }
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
                    evidence.current=&actual;
                    bool waiting=false;
                    auto kind=input.args[i].kind;
                    const bool product=(kind==ExprKind::Tuple || kind==ExprKind::Record) && (retained || open);
                    bool matches=product
                        ?infer_product(input.args[i],actual,parameter,inferred,evidence,allow_literal_defaults,waiting,nesting+1)
                        :infer_type(parameter,actual.type,inferred,&evidence,&actual);
                    if (!matches)
                        argument_mismatch(actual,hint,positions[i],&sig,&evidence,
                                          binding_origin(input,sig,found->first,evidence));
                    if (waiting) {
                        waiting_for_default=true;
                        deferred.push_back(i);
                    }
                    if (!sig.constraints.empty()) infer_interface_arguments(found->second,inferred,s,found->first);
                }
                if (deferred.empty()) break;
                if ((path || fallback) && std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();})==known) {
                    // A numeric cause can be wrapped by '?' but is never
                    // itself an enum or list. Let its own type settle first.
                    if (waiting_for_default && fallback && (fallback->is_sum() || fallback->is_list()) &&
                        std::any_of(deferred.begin(),deferred.end(),[&](auto i) {
                            return sig.parameters[positions[i]]==sig.result.type_arguments[1] &&
                                (integer_expression_shape(input.args[i]) || float_literal_shape(input.args[i]));
                        })) fallback=nullptr;
                    complete_context();
                }
                if (std::count_if(inferred.begin(),inferred.end(),[](const auto& t){return t.has_value();})==known) {
                    if (waiting_for_default) allow_literal_defaults=true;
                    else if (empty_field) {
                        auto i=*empty_field;
                        const auto& field=sig.parameters[positions[i]];
                        auto slot=field.kind==TypeKind::GenericParam?std::optional<std::size_t>(field.bits):std::nullopt;
                        missing_constructor_type(sig,inferred,input,sig.fallible_constructor,&input.args[i],slot);
                    } else if (first_error) std::rethrow_exception(first_error);
                    else fail("E_INFER","cannot infer generic arguments for "+call_label(),s);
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
            ErrorSet causes;
            llvm::SmallVector<const Expression*,16> pending;
            for (const auto& arg:out.args) pending.push_back(&arg);
            while (!pending.empty()) {
                const auto& value=*pending.pop_back_val();
                if (value.kind==ExprKind::Propagate && value.args.at(0).type.is_result())
                    causes.add(value.args[0].type.type_arguments.at(1),value.span);
                for (const auto& child:value.args) pending.push_back(&child);
            }
            if (!causes.members.empty()) inferred[1]=causes.finish();
        }
        complete_context();
        TypeArguments default_types;
        if (!inferred.empty()) {
            for (std::size_t i=0;i<inferred.size();++i) {
                if (inferred[i]) continue;
                if (sig.constructor && (sig.variant || constructed.kind==TypeKind::Struct))
                    missing_constructor_type(sig,inferred,input,sig.fallible_constructor);
                fail("E_INFER","cannot infer generic parameter '"+sig.type_parameters[i]+"' of "+call_label()+
                    (i>=inferred.size()-sig.length_parameters?"; provide an expected type":"; provide an expected type or ::[...]"),s);
            }
            auto types=finish_arguments(input,inferred);
            const auto& arguments=types.values();
            if (!sig.constraints.empty())
                check_call_interfaces(found->second,types,s,constant_calls_?&constant_calls_->prepare_method:nullptr);
            out.type=concrete_type(sig.result,arguments,limits_,s);
            if (contains_input_loan(out.type) && !sig.result.returns_reader())
                fail("E_ACCESS","a function cannot return a scoped reader or enumeration, including inside another value",s);
            if (!sig.constructor) {
                if (omitted) default_types=types;
                out.callee=demand_specialization(found->first,std::move(types),s);
                if (!receiver) argument_flows(out,input,sig);
                if (pending_result(out.type)) out.type=instance_result(out.callee);
            }
        } else out.type=sig.result;
        if (opposite) expect(out.type,*expected,s);
        if (sig.constructor) for (std::size_t i=0;i<input.args.size();++i)
            if (input.args[i].argument_mode==ParameterMode::Take) {
                auto& source=propagation_source(out.args.at(i));
                if (source.kind==ExprKind::IdentityValue && source.mode(0)==ParameterMode::Take) continue;
                if (source.kind!=ExprKind::Name || !source.local)
                    fail("E_MOVE","a constructor takes a whole binding",input.args[i].span);
                source=transfer_value(std::move(source));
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
                const Signature* hint=nullptr;
                if (packing_sequence_ && sig.constructor && !sig.fallible_constructor) {
                    auto found=observe_signature(packed_default_key(key));
                    if (found!=signatures_.end()) hint=&found->second;
                }
                const auto& init=signatures_.at(key);
                consult(key,init,true);
                const auto& types=sig.constructor?target.type_arguments:default_types.values();
                if (!types.empty()) key=demand_specialization(key,types,s);
                auto type=types.empty()?init.result:concrete_type(init.result,types,limits_,s);
                if (hint && !output_.packed_defaults.contains(key)) {
                    if (!hint->constant || hint->constant->type==type)
                        output_.packed_defaults.emplace(key,hint->constant);
                    else if (hint->constant->type.is_big_integer() && type.is_fixed_integer() &&
                             numeric::representable(*hint->constant,type))
                        output_.packed_defaults.emplace(key,numeric::convert_exact(*hint->constant,type,s));
                }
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
    std::optional<Expression> constructor_reference(const std::string& name,const Span& span,const Type* expected,
                                                    const TypeArguments& specialization,std::size_t nesting) {
        const bool callback=expected && expected->is_callable();
        auto found=callable(visible_name(name,span),callback?&expected->callable_result():expected,span);
        if (found==signatures_.end() || !found->second.constructor) return {};
        Expr input{ExprKind::Call,{},name,{},span};
        input.specialization=specialization;
        if (!callback) {
            if (!found->second.variant) return {};
            return resolve_call(input,nesting,expected,true);
        }
        const auto sig=expand(found->second,span);
        // Nullary variants are values, not zero-argument functions.
        if (sig.variant && sig.parameters.empty())
            return resolve_call(input,nesting,expected,true);
        auto type=*expected;
        const auto count=std::min(type.parameter_count(),sig.parameters.size());
        const auto& owner=sig.fallible_constructor?sig.result.type_arguments.at(0):sig.result;
        // Never use a hidden field as evidence for another call's unknown input.
        if (owner.kind==TypeKind::Struct)
            for (std::size_t i=0;i<count;++i)
                if (field_restriction(owner,sig.names.at(i),span))
                    fail("E_VISIBILITY","positional argument "+std::to_string(i+1)+" of '"+
                         name+"' targets a module-only field",span);
        // map([], Box) can infer the element type from a result List[Box[Int]].
        if (symbolic(type)) {
            std::vector<InferenceSlot> slots(sig.type_parameters.size());
            if (bind_type_prefix(input,sig,slots)) {
                if (!infer_type<true>(sig.result,type.callable_result(),slots))
                    fail("E_TYPE","incompatible callback result for '"+name+"'",span);
                for (std::size_t i=0;i<count;++i)
                    if (!infer_type<true>(sig.parameters[i],type.elements[i],slots))
                        fail("E_TYPE","incompatible callback input "+std::to_string(i+1)+" for '"+name+"'",span);
            }
            std::size_t nodes=0;
            for (std::size_t i=0;i<count;++i)
                if (symbolic(type.elements[i]))
                    type.elements[i]=substitute(sig.parameters[i],slots,1,nodes,span);
        }
        return forwarding_callback(span,nesting,type,{found->first,specialization,span,name});
    }
    void pop_scope() {
        for (auto id : scopes_.back()) {
            auto it = bindings_.find(output_.locals[id].name);
            it->second.pop_back();
            if (it->second.empty()) bindings_.erase(it);
        }
        scopes_.pop_back();
    }
    static std::size_t field_position(const std::vector<std::string>& names,const std::string& label) {
        return static_cast<std::size_t>(std::find(names.begin(),names.end(),label)-names.begin());
    }
    std::size_t pattern_field(const Type& expected,const std::vector<std::string>& names,
                              const std::vector<std::string>& labels,const std::vector<std::optional<Span>>& used,
                              const std::string& label,const std::string& owner,const Span& site) {
        auto index=field_position(names,label);
        if (index==names.size()) {
            auto message="unknown pattern field '"+label+"' in "+owner;
            // A correction must not conflict with a later label
            // or expose a module-only field through a suggestion.
            std::unordered_set<std::string_view> supplied(labels.begin(),labels.end());
            const std::string* hint=nullptr;
            for (std::size_t j=0;j<names.size();++j) {
                const auto& candidate=names[j];
                if (used[j] || supplied.contains(candidate) || !similar_label(label,candidate) ||
                    field_restriction(expected,candidate,site)) continue;
                if (hint) {hint=nullptr;break;}
                hint=&candidate;
            }
            if (hint) message+=". Did you mean '"+*hint+"'?";
            fail("E_FIELD",std::move(message),site);
        }
        return index;
    }
    [[noreturn]] void skipped_result_field(const Type& owner,const std::vector<std::string>* names,
                                           std::size_t index,const Span& at) {
        std::string message="'*_' cannot skip a Result-bearing field";
        if (names && index<names->size() && !(*names)[index].empty()) {
            const auto& name=(*names)[index];
            // Neither a private name nor its declaration position is public.
            if (field_restriction(owner,name,at))
                fail("E_MUST_USE",message+". Handle the value through the defining module",at);
            message+=" '"+name+"'";
        } else message+=" at index "+std::to_string(index);
        fail("E_MUST_USE",message+". Bind it and handle or explicitly ignore it",at);
    }

    void binding_access(const BindingPattern& p,const Type& type,std::size_t i,std::size_t index) {
        const auto& site=p.labels.empty()?p.elements[i].span:p.label_spans.at(i);
        if (!p.labels.empty() && !p.labels.at(i).empty())
            field_access(type,type.fields.at(index),site);
        else if (field_restriction(type,type.fields.at(index),site))
            fail("E_VISIBILITY","positional binding "+std::to_string(i+1)+" of '"+
                 p.constructor+"' targets a module-only field",site);
    }

    ResolvedPattern bind_pattern(const BindingPattern& pattern,const Type& type,bool mut,std::size_t nesting) {
        depth(nesting,pattern.span);
        ResolvedPattern out{type,{}, {},pattern.span};
        if (!pattern.name.empty()) {
            if (!pattern.elements.empty()) fail("E_HIR","binding leaf has children",pattern.span);
            if (pattern.name!="_") out.local=bind(pattern.name,type,mut,pattern.span);
            else if (type.contains_result()) fail("E_MUST_USE","discard binding cannot silently discard Result-bearing value; use explicit ignore",pattern.span);
        } else {
            if (pattern.rest && pattern.constructor.empty()) fail("E_PATTERN","only struct bindings allow '*_'",*pattern.rest);
            if (pattern.elements.empty() && !pattern.rest) fail("E_HIR","empty tuple binding",pattern.span);
            if (!pattern.constructor.empty()) {
                const auto& name=pattern.constructor;
                if (type.kind!=TypeKind::Struct || bindings_.contains(name.substr(0,name.find('.'))) ||
                    visible_name(name,pattern.span)!=type.nominal)
                    fail("E_PATTERN","binding requires the struct constructor of "+type.display(),pattern.span);
                auto marker=observe_signature(noncopyable_key(type.nominal));
                if (marker!=signatures_.end() && marker->second.resource_marker)
                    fail("E_RESOURCE","cannot split a resource with its own close obligation",pattern.span);
                if (pattern.elements.size()>type.elements.size())
                    fail("E_PATTERN","too many fields in binding of "+name,pattern.span);
                if (!pattern.rest && pattern.elements.size()!=type.elements.size())
                    fail("E_PATTERN","bind all "+std::to_string(type.elements.size())+" fields of "+name+
                         " or add '*_' to skip remaining fields",pattern.span);
                if (!pattern.labels.empty() && (pattern.labels.size()!=pattern.elements.size() ||
                    pattern.label_spans.size()!=pattern.elements.size()))
                    fail("E_HIR","invalid struct binding labels",pattern.span);
                std::vector<std::optional<Span>> used(type.elements.size());
                out.elements.resize(type.elements.size());
                bool named=false;
                for (std::size_t i=0;i<pattern.elements.size();++i) {
                    const auto& child=pattern.elements[i];
                    const auto& site=pattern.labels.empty()?child.span:pattern.label_spans[i];
                    auto index=i;
                    if (!pattern.labels.empty() && !pattern.labels[i].empty()) {
                        named=true;
                        const auto& label=pattern.labels[i];
                        index=pattern_field(type,type.fields,pattern.labels,used,label,name,site);
                        if (used[index]) fail("E_PATTERN","field '"+label+"' bound twice in "+name,
                                             site,{{"previous binding",*used[index]}});
                    } else if (named) fail("E_PATTERN","positional binding follows a named field",site);
                    binding_access(pattern,type,i,index);
                    used[index]=site;
                    // Resolve names in source order, but project in storage order.
                    out.elements[index]=bind_pattern(child,type.elements[index],mut,nesting+1);
                }
                if (pattern.rest) {
                    // A rest wildcard never reads a field. Give every skipped slot
                    // the same Result and resource checks as an explicit discard.
                    BindingPattern discard{"_",{},*pattern.rest};
                    for (std::size_t i=0;i<used.size();++i)
                        if (!used[i]) {
                            if (type.elements[i].contains_result())
                                skipped_result_field(type,&type.fields,i,*pattern.rest);
                            out.elements[i]=bind_pattern(discard,type.elements[i],mut,nesting+1);
                        }
                }
                return out;
            } else if (!type.is_tuple() || type.elements.size()!=pattern.elements.size())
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
    static bool integer_operation(ExprKind kind) {
        switch (kind) {
        case ExprKind::Add: case ExprKind::Sub: case ExprKind::Mul:
        case ExprKind::FloorDiv: case ExprKind::Mod:
        case ExprKind::BitAnd: case ExprKind::BitOr: case ExprKind::BitXor: return true;
        default: return false;
        }
    }
    static bool integer_base_operation(ExprKind kind) {
        return kind==ExprKind::Shl || kind==ExprKind::Shr || kind==ExprKind::Power;
    }
    static bool integer_tree(ExprKind kind) {
        return integer_operation(kind) || integer_base_operation(kind) || kind==ExprKind::Chain ||
               kind==ExprKind::BitNot || kind==ExprKind::PrefixChain;
    }
    // A shift count or exponent has its own type. Visit only operands
    // whose type must agree with the result, including in a flat chain.
    template<class Node>
    static Node* integer_children(Node& node,std::vector<Node*>& pending) {
        const bool base_only=integer_base_operation(node.kind) ||
            (node.kind==ExprKind::Chain && integer_base_operation(node.args.front().kind));
        if (!base_only)
            for (std::size_t i=node.args.size();i>1;--i) pending.push_back(&node.args[i-1]);
        return &node.args.front();
    }
    static bool integer_expression_shape(const Expr& root) {
        std::vector<const Expr*> pending;
        const Expr* node=&root;
        for (;;) {
            if (node->kind==ExprKind::Chain) {
                if (node->steps.empty() || node->args.size()!=node->steps.size()+1) return false;
                const auto family=chain_family(node->args.front().kind);
                if (family!=ExprKind::Shl && !integer_operation(family)) return false;
                for (const auto& step:node->steps)
                    if (chain_family(step.kind)!=family ||
                        (!integer_operation(step.kind) && !integer_base_operation(step.kind))) return false;
            } else if (node->kind==ExprKind::BitNot || node->kind==ExprKind::PrefixChain) {
                if (node->args.size()!=1) return false;
                for (const auto& step:node->steps) if (step.kind!=ExprKind::BitNot) return false;
            } else if (integer_operation(node->kind) || integer_base_operation(node->kind)) {
                if (node->args.size()!=2) return false;
            } else if (!integer_literal_shape(*node)) return false;
            else {
                if (pending.empty()) return true;
                node=pending.back();
                pending.pop_back();
                continue;
            }
            node=integer_children(*node,pending);
        }
    }
    static bool float_literal_shape(const Expr& e,bool arithmetic=true) {
        if (e.kind==ExprKind::FloatLiteral) return true;
        if ((e.kind==ExprKind::Neg || e.kind==ExprKind::Pos) && e.args.size()==1)
            return float_literal_shape(e.args[0],arithmetic);
        if (e.kind==ExprKind::PrefixChain && e.args.size()==1)
            return std::all_of(e.steps.begin(),e.steps.end(),[](const auto& step) {
                return step.kind==ExprKind::Pos || step.kind==ExprKind::Neg;
            }) && float_literal_shape(e.args.front(),arithmetic);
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
    Expression contextual_integer(Expression value,const Type& target,const Span* origin=nullptr) {
        if (!value.type.is_big_integer() || !target.is_fixed_integer()) return value;
        // The source has passed integer_expression_shape. Preserve the checked
        // tree, including operator spans, and convert only signed leaves.
        std::vector<Expression*> pending;
        Expression* node=&value;
        for (;;) {
            if (integer_tree(node->kind)) {
                node->type=target;
                node=integer_children(*node,pending);
                continue;
            }
            auto known=known_integer(*node);
            if (!known || !known->type.is_big_integer()) fail("E_HIR","expected an integer literal",node->span);
            if (!numeric::representable(*known,target))
                fail("E_LITERAL","integer literal is outside the representable range of "+target.display(),node->span,
                     inferred_from(origin,node->span));
            *node={ExprKind::Literal,target,{}, {},{},numeric::convert_exact(*known,target,node->span),node->span};
            if (pending.empty()) return value;
            node=pending.back();
            pending.pop_back();
        }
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
    Expression expr(const Expr& input,std::size_t nesting,const Type* expected=nullptr,bool acquire=false,
                    const Span* origin=nullptr) {
        if (!origin) origin=item_origin_for(expected);
        // Resolve the tree once in Int, then apply its external context
        // without repeating a shape check at every level of parentheses.
        if (expected && expected->is_fixed_integer() &&
            integer_tree(input.kind) && integer_expression_shape(input))
            return contextual_integer(expr_impl(input,nesting,nullptr,acquire),*expected,origin);
        auto value=expr_impl(input,nesting,expected,acquire,nullptr,origin);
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
    static void check_ordered_item(const Type& type,const Span& at) {
        if (type.is_tuple() && !type.elements.empty()) {
            for (const auto& item:type.elements) check_ordered_item(item,at);
        } else if (!type.is_integer() && !type.is_float() && !type.is_blob() && !type.is_char())
            fail("E_TYPE","tuple ordering requires ordered elements, found "+type.display(),at);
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
        if (!left.is_integer() || !right.type.is_integer()) {
            const char* op=nullptr;
            switch (kind) {
            case ExprKind::FloorDiv: op="//"; break;
            case ExprKind::Mod: op="%"; break;
            case ExprKind::BitAnd: op="&"; break;
            case ExprKind::BitOr: op="|"; break;
            case ExprKind::BitXor: op="^"; break;
            default: break;
            }
            if (op) fail("E_TYPE",std::string("operator '")+op+"' requires integer operands, found "+
                         left.display()+" and "+right.type.display(),s);
        }
        bool ordering=kind==ExprKind::Less || kind==ExprKind::LessEqual ||
            kind==ExprKind::Greater || kind==ExprKind::GreaterEqual;
        if (ordering && left.is_tuple()) {
            expect(right.type,left,right.span);
            check_ordered_item(left,s);
            return;
        }
        const bool accepts_float=ordering || kind==ExprKind::Add || kind==ExprKind::Sub ||
            kind==ExprKind::Mul || kind==ExprKind::FloatDiv;
        if (kind==ExprKind::FloatDiv && !left.is_float())
            fail("E_TYPE","division with / requires Float operands; use // for integer division",s);
        if (!left.is_integer() && !(accepts_float && left.is_float()) && !(left.is_blob() && (kind==ExprKind::Add || ordering)) &&
            !(left.is_char() && ordering) && !(left.is_list() && kind==ExprKind::Add))
            fail("E_TYPE","operation requires compatible operands",s);
        expect(right.type, left, right.span);
    }
    Expression chain(const Expr& input,std::size_t nesting,const Type* expected,const Span* origin) {
        const auto family=chain_family(input.args.front().kind);
        if (family==ExprKind::Literal || input.args.front().args.size()!=2)
            fail("E_HIR","invalid first operation in chain",input.span);
        const bool contextual=contextual_binary(family);
        const auto& pair=input.args.front().args;
        const bool fixed_prefix=contextual && expected && expected->is_fixed_integer() &&
            integer_expression_shape(input.args.front());
        const Type* hint=contextual && expected && (expected->is_float() || fixed_prefix)?expected:nullptr;
        auto first=expr(input.args.front(),nesting+1,hint,false,origin);
        const Span* integer_origin=nullptr;
        if (first.type.is_fixed_integer()) {
            integer_origin=fixed_prefix?origin:&pair[integer_expression_shape(pair[0])?1:0].span;
        }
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
                if ((out.type.is_fixed_integer() && integer_expression_shape(term)) ||
                    (out.type.is_float() && floating) ||
                    (out.type.is_list() && term.kind==ExprKind::List && step.kind==ExprKind::Add))
                    target=&out.type;
                else if (expected && expected->is_float()) target=expected;
                else if (expected && expected->is_fixed_integer() && integer_expression_shape(term)) target=expected;
            }
            auto right=expr(term,nesting+1,target,false,target==&out.type?integer_origin:nullptr);
            // Retype the literal leaves once. Keep every operator and its
            // original span so intermediate overflows still occur in order.
            if (contextual && out.type.is_big_integer() && right.type.is_fixed_integer() &&
                std::all_of(input.args.begin(),input.args.begin()+i,integer_expression_shape)) {
                integer_origin=&term.span;
                out.type=right.type;
                for (std::size_t j=0;j<i;++j)
                    out.args[j]=contextual_integer(std::move(out.args[j]),out.type,integer_origin);
            }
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
    // Related literal positions share a type, not an evaluation order.
    // Allocate each row in source order and write checked children directly
    // into their final slots. Never retry a whole product to learn its fields.
    struct Row {
        const Expr* source;
        Expression* result;
        const std::vector<LocalId>* locals{};
        std::size_t extra_depth{};
    };
    // A branch retains LocalIds, never pointers into output_.locals. Enter
    // its scope only while checking a leaf or finishing its own container.
    class RowScope {
        Resolver& owner_;
        const std::vector<LocalId>* active_{};
    public:
        explicit RowScope(Resolver& owner):owner_(owner) {}
        RowScope(const RowScope&)=delete;
        // Consecutive items of the same list share one restored scope.
        // Reinstalling all local names for every item would be quadratic.
        void select(const std::vector<LocalId>* locals) {
            if (active_==locals) return;
            if (active_) owner_.pop_scope();
            active_=locals;
            if (!active_) return;
            owner_.scopes_.push_back(*active_);
            for (auto id:*active_)
                owner_.bindings_[owner_.output_.locals.at(id).name].push_back(id);
        }
        ~RowScope() { if (active_) owner_.pop_scope(); }
    };
    using Rows=std::vector<Row>;
    struct ConstructorField { const Type* pattern; Row row; };
    // Split only literal containers whose source shape matches the declared
    // field. A variable or call stays intact and can supply several slots.
    struct ConstructorFields {
        std::vector<Rows> columns;
        struct Group {
            const Type* pattern;
            Rows rows;
            std::optional<Type> tried;
            std::exception_ptr error;
        };
        std::map<std::string,std::size_t> index;
        std::vector<Group> whole;
        std::vector<ConstructorField> containers;
        void add(ConstructorField field) {
            auto [entry,added]=index.emplace(field.pattern->str(),whole.size());
            if (added || *whole[entry->second].pattern!=*field.pattern) {
                whole.push_back({field.pattern,{field.row},{},{}});
            } else whole[entry->second].rows.push_back(field.row);
        }
    };
    bool collect_constructor_fields(ConstructorFields& plan,ConstructorField root,std::size_t nesting) {
        std::vector<ConstructorField> pending{root};
        while (!pending.empty()) {
            auto field=pending.back();
            pending.pop_back();
            const auto& pattern=*field.pattern;
            auto [source,result,locals,extra]=field.row;
            if (source->argument_mode!=ParameterMode::Value) return false;
            if (nesting+extra>expression_capacity_)
                fail("E_LIMIT","HIR expression nesting budget exceeded",source->span);
            if (pattern.kind==TypeKind::GenericParam) {
                plan.columns.at(pattern.bits).push_back(field.row);
                continue;
            }
            const auto kind=source->kind;
            const auto count=source->args.size();
            const bool sequence=(kind==ExprKind::List && pattern.is_list()) ||
                                (kind==ExprKind::Array && pattern.is_array() && count==pattern.extent);
            const bool product=count==pattern.elements.size() &&
                ((kind==ExprKind::Tuple && pattern.is_tuple()) ||
                 (kind==ExprKind::Record && pattern.kind==TypeKind::Record && source->labels.size()==count));
            if (source->target || (!sequence && !product)) {
                plan.add(field);
                continue;
            }
            if (kind==ExprKind::List && count>limits_.mir.list_elements)
                fail("E_LIMIT","List constructor exceeds element budget",source->span);
            plan.containers.push_back(field);
            result->args.resize(count);
            for (auto i=count;i>0;--i) {
                auto pos=i-1;
                auto child=sequence?&pattern.elements[0]:product_element(*source,pattern,pos);
                if (!child) return false;
                pending.push_back({child,{&source->args[pos],&result->args[pos],locals,extra+1}});
            }
        }
        return true;
    }
    // Resolve opaque expressions once their required slots are available.
    // Retry an incomplete expression only after another slot is bound.
    void resolve_constructor_fields(ConstructorFields& plan,std::vector<InferenceSlot>& slots,
                                const Type* hint,std::size_t nesting,const Signature& schema,
                                const Expr& first,bool checked) {
        std::vector<std::size_t> columns, empty;
        for (std::size_t i=0;i<slots.size();++i) {
            const auto& rows=plan.columns[i];
            if (rows.empty()) continue;
            // An empty literal contributes no element type. Keep its span
            // while other fields settle, including a possible hint for it.
            auto kind=rows.front().source->kind;
            if (!slots[i] && (kind==ExprKind::List || kind==ExprKind::Array) &&
                std::all_of(rows.begin(),rows.end(),[&](const Row& row) {
                    return row.source->kind==kind && !row.source->target && row.source->args.empty();
                })) empty.push_back(i);
            else columns.push_back(i);
        }
        std::vector<std::exception_ptr> omissions(slots.size());
        auto count=[&] {return std::count_if(slots.begin(),slots.end(),[](auto& x){return x.has_value();});};
        bool defaults=false;
        while (!plan.whole.empty() || !columns.empty()) {
            auto known=count();
            std::exception_ptr missing;
            bool waiting=false;
            std::vector<ConstructorFields::Group> deferred;
            for (auto& group:plan.whole) {
                const auto& span=group.rows.front().source->span;
                std::size_t nodes=0;
                auto expected=substitute(*group.pattern,slots,1,nodes,span);
                const bool open=symbolic(expected);
                if (group.tried && *group.tried==expected) {
                    if (!missing) missing=group.error;
                    deferred.push_back(std::move(group));
                    continue;
                }
                if (open && !defaults) {
                    RowScope scope(*this);
                    if (std::all_of(group.rows.begin(),group.rows.end(),
                        [&](const Row& row){return needs_numeric_context(row,scope);})) {
                        deferred.push_back(std::move(group));
                        waiting=true;
                        continue;
                    }
                }
                Attempt attempt(*this);
                try {
                    resolve_rows(group.rows,&expected,nesting);
                    attempt.commit();
                } catch (const Diagnostic& error) {
                    if (!open || (error.code!="E_INFER" && error.code!="E_NAME")) throw;
                    // A change to an unrelated slot cannot help this group.
                    group.tried=std::move(expected);
                    group.error=std::current_exception();
                    if (!missing) missing=group.error;
                    deferred.push_back(std::move(group));
                    continue;
                }
                const auto& actual=group.rows.front().result->type;
                if (!infer_type(*group.pattern,actual,slots)) expect(actual,expected,span);
            }
            plan.whole=std::move(deferred);
            std::vector<std::size_t> pending;
            for (auto i:columns) {
                const auto* expected=slots[i]?&*slots[i]:hint?&hint->type_arguments[i]:nullptr;
                auto& column=plan.columns[i];
                if (omissions[i] && !slots[i]) {
                    if (!missing) missing=omissions[i];
                    pending.push_back(i);
                    continue;
                }
                if (plan.whole.empty() || slots[i]) {
                    resolve_rows(column,expected,nesting);
                } else {
                    Attempt attempt(*this);
                    try {
                        resolve_rows(column,expected,nesting);
                        attempt.commit();
                    } catch (const Diagnostic& error) {
                        if (error.code!="E_INFER" && error.code!="E_NAME") throw;
                        omissions[i]=std::current_exception();
                        if (!missing) missing=omissions[i];
                        pending.push_back(i);
                        continue;
                    }
                }
                if (!slots[i]) slots[i]=column.front().result->type;
            }
            columns=std::move(pending);
            if (known!=count()) defaults=false;
            else if (waiting) defaults=true;
            else if (missing) std::rethrow_exception(missing);
        }
        for (auto i:empty) {
            if (!slots[i]) missing_constructor_type(schema,slots,first,checked,plan.columns[i].front().source,i);
            resolve_rows(plan.columns[i],&*slots[i],nesting);
        }
        if (std::any_of(slots.begin(),slots.end(),[](const auto& slot){return !slot;})) {
            for (const auto& field:plan.containers) {
                const auto& source=*field.row.source;
                if (!source.args.empty() || (source.kind!=ExprKind::List && source.kind!=ExprKind::Array)) continue;
                const auto& item=field.pattern->elements[0];
                if (item.kind==TypeKind::GenericParam && !slots[item.bits])
                    missing_constructor_type(schema,slots,first,checked,&source);
            }
            missing_constructor_type(schema,slots,first,checked);
        }
        // Children were allocated in source order. Finish inside out so
        // moving a completed container never invalidates a pending child.
        RowScope scope(*this);
        for (auto it=plan.containers.rbegin();it!=plan.containers.rend();++it) {
            auto [source,result,locals,extra]=it->row;
            scope.select(locals);
            auto type=concrete_type(*it->pattern,slots,limits_,source->span);
            auto children=std::move(result->args);
            *result=expr_impl(*source,nesting+extra,&type,false,&children);
        }
    }
    bool resolve_constructor_rows(const Rows& rows,const Type* hint,std::size_t nesting) {
        const Signature* schema=nullptr;
        bool checked=false;
        std::vector<Signatures::const_iterator> constructors;
        ConstructorFields plan;
        std::vector<PreparedFields> payloads(rows.size());
        {
            RowScope scope(*this);
            for (const auto& row:rows) {
                const auto& source=*row.source;
                if (!constructor_candidate(source) || source.name.empty()) return false;
                scope.select(row.locals);
                const bool qualified=source.kind==ExprKind::Field;
                auto spelling=qualified?source.args[0].name+"."+source.name:source.name;
                auto root=spelling.substr(0,spelling.find('.'));
                if (bindings_.contains(root) || signatures_.contains(constant_key(root)) ||
                    (constant_calls_ && constant_calls_->constants.contains(constant_key(root)))) return false;
                auto name=qualified?visible_name(spelling,source.span):visible_callee(source);
                if (signatures_.contains(constant_key(name))) return false;
                auto found=callable(name,nullptr,source.span);
                if (found==signatures_.end() || !found->second.constructor || found->second.enum_owner.empty())
                    return false;
                const auto& sig=found->second;
                const auto& owner=signatures_.at(sig.enum_owner);
                if (!sig.variant && (owner.result.kind!=TypeKind::Struct || source.kind!=ExprKind::Call))
                    return false;
                if (!schema) {
                    if (owner.type_parameters.empty()) return false;
                    schema=&owner;
                    checked=sig.fallible_constructor;
                    plan.columns.resize(owner.type_parameters.size());
                } else if (schema!=&owner || checked!=sig.fallible_constructor) return false;
                const auto& type=owner.result;
                const auto& fields=sig.variant?type.elements.at(*sig.variant).elements:type.elements;
                const auto& names=sig.variant?type.variant_fields.at(*sig.variant):type.fields;
                const auto count=qualified?0:source.args.size();
                if (count>fields.size() || (sig.variant && (fields.size()!=count ||
                    fields.empty()!=(source.kind!=ExprKind::Call))) ||
                    (!source.labels.empty() && source.labels.size()!=count) ||
                    (!source.label_spans.empty() && source.label_spans.size()!=count)) return false;
                if (source.kind==ExprKind::Call) {
                    auto& payload=payloads[constructors.size()];
                    Expression order{};
                    payload.positions=checked_positions(source,names,fields.size(),&type,found->first,order);
                    payload.order=std::move(order.order);
                    payload.args.resize(count);
                    for (std::size_t i=0;i<count;++i) {
                        const auto& field=fields[payload.positions[i]];
                        Row child{&source.args[i],&payload.args[i],row.locals,row.extra_depth};
                        if (!collect_constructor_fields(plan,{&field,child},nesting+1)) return false;
                    }
                }
                constructors.push_back(found);
            }
        }
        if (checked && hint) hint=hint->is_result()?&hint->type_arguments[0]:nullptr;
        const bool related=hint && hint->kind==schema->result.kind && hint->nominal==schema->result.nominal &&
            hint->type_arguments.size()==plan.columns.size();
        std::vector<InferenceSlot> slots(plan.columns.size());
        for (std::size_t i=0;i<slots.size();++i) {
            if (related && !symbolic(hint->type_arguments[i])) slots[i].bind(hint->type_arguments[i]);
        }
        resolve_constructor_fields(plan,slots,related?hint:nullptr,nesting+1,*schema,*rows.front().source,checked);
        const auto& at=rows.front().source->span;
        auto common=checked?concrete_type(expand(constructors.front()->second,at).result,slots,limits_,at)
                           :concrete_type(schema->result,slots,limits_,at);
        RowScope scope(*this);
        for (std::size_t i=0;i<rows.size();++i) {
            const auto& row=rows[i];
            scope.select(row.locals);
            if (row.source->kind!=ExprKind::Call) *row.result=expr(*row.source,nesting+row.extra_depth,&common);
            else *row.result=named_call(*row.source,nesting+row.extra_depth,&common,false,
                                        {},{},false,constructors[i],constructors[i]->first,&payloads[i]);
        }
        return true;
    }
    bool resolve_shared_shape(const Rows& rows,const Type* hint,std::size_t nesting) {
        const auto& first=*rows.front().source;
        if (constructor_candidate(first)) return resolve_constructor_rows(rows,hint,nesting);
        const auto kind=first.kind;
        const bool array=kind==ExprKind::Array,record=kind==ExprKind::Record;
        const bool sequence=array || kind==ExprKind::List;
        if (!sequence && !record && kind!=ExprKind::Tuple) return false;
        std::map<std::string,std::size_t> positions;
        if (record) for (std::size_t i=0;i<first.labels.size();++i)
            if (!positions.emplace(first.labels[i],i).second) return false;
        for (auto [source,result,locals,extra]:rows) {
            if (source->kind!=kind || source->target || source->argument_mode!=ParameterMode::Value ||
                (kind!=ExprKind::List && source->args.size()!=first.args.size())) return false;
            if (kind==ExprKind::List && source->args.size()>limits_.mir.list_elements)
                fail("E_LIMIT","List constructor exceeds element budget",source->span);
            if (array && source->args.size()>UINT32_MAX)
                fail("E_LIMIT","Array length exceeds UInt32 representation",source->span);
            if (record) {
                if (source->labels.size()!=source->args.size()) return false;
                for (const auto& label:source->labels) if (!positions.contains(label)) return false;
            }
        }
        // Lists can differ in length, but all their elements share one
        // context. Records use the first row's field order for inference.
        std::vector<Rows> columns(sequence?1:first.args.size());
        for (auto [source,result,locals,extra]:rows) {
            result->args.resize(source->args.size());
            for (std::size_t i=0;i<source->args.size();++i) {
                auto pos=sequence?0:record?positions.at(source->labels[i]):i;
                columns[pos].push_back({&source->args[i],&result->args[i],locals,extra});
            }
        }
        std::optional<Type> complete;
        for (std::size_t i=0;i<columns.size();++i) {
            auto& column=columns[i];
            if (column.empty()) return false;
            const Type* child=nullptr;
            if (hint && sequence && (array?hint->is_array():hint->is_list())) child=&hint->elements[0];
            if (hint && !sequence) child=product_element(first,*hint,i);
            resolve_rows(column,child,nesting+1);
            if (sequence) {
                const auto& item=column.front().result->type;
                complete=array?Type::array(item,static_cast<std::uint32_t>(first.args.size())):Type::list(item);
                check_type(*complete,limits_,first.span);
            }
        }
        RowScope scope(*this);
        for (auto [source,result,locals,extra]:rows) {
            scope.select(locals);
            auto children=std::move(result->args);
            *result=expr_impl(*source,nesting+extra,complete?&*complete:nullptr,false,&children);
        }
        return true;
    }
    // A type hint can reach a number through a product, collection or
    // inferred call. Stop at explicit specializations and conversions.
    static bool numeric_context(const Expr& root,Resolver* context=nullptr) {
        const Expr* current=&root;
        std::vector<const Expr*> pending;
        for (;;) {
            if (integer_expression_shape(*current) || float_literal_shape(*current)) return true;
            if (!current->target && current->specialization.empty() &&
                (branch_literal(current->kind) || current->kind==ExprKind::Call) &&
                (!context || !context->supplies_numeric_type(*current)))
                for (const auto& child:current->args) pending.push_back(&child);
            if (pending.empty()) return false;
            current=pending.back();
            pending.pop_back();
        }
    }
    bool supplies_numeric_type(const Expr& source) {
        // A homogeneous collection can get its element type locally,
        // even inside a generic call. A tuple's positions are independent.
        if (source.kind==ExprKind::List || source.kind==ExprKind::Array)
            return std::any_of(source.args.begin(),source.args.end(),[&](const Expr& item) {
                return item.kind==ExprKind::Name && bindings_.contains(item.name) && !generic_alias(item.name);
            });
        if (source.kind!=ExprKind::Call || bindings_.contains(source.name.substr(0,source.name.find('.'))))
            return false;
        auto found=observe_signature(visible_callee(source));
        return found!=signatures_.end() && found->second.type_parameters.empty();
    }
    bool needs_numeric_context(const Expr& source) {
        return numeric_context(source) && numeric_context(source,this);
    }
    bool needs_numeric_context(const Row& row,RowScope& scope) {
        if (!numeric_context(*row.source)) return false;
        scope.select(row.locals);
        return numeric_context(*row.source,this);
    }
    // Borrow the site of the expression that actually supplied the type.
    // A type assembled from several columns has no single such site.
    const Span* resolve_rows(const Rows& rows,const Type* hint,std::size_t nesting,const Span* origin=nullptr) {
        stack_.check();
        for (const auto& row:rows) if (nesting+row.extra_depth>expression_capacity_)
            fail("E_LIMIT","HIR expression nesting budget exceeded",row.source->span);
        if (!origin) origin=item_origin_for(hint);
        const Type* element=hint && !symbolic(*hint)?hint:nullptr;
        Expression* anchor=nullptr;
        RowScope scope(*this);
        if (!element && rows.size()>1) {
            if (resolve_shared_shape(rows,hint,nesting)) return nullptr;
            std::exception_ptr missing;
            // Look for concrete evidence before defaulting a numeric
            // literal. Keep the original result slots and evaluation order.
            auto try_anchor=[&](const Row& row) {
                auto [source,result,locals,extra]=row;
                scope.select(locals);
                Attempt attempt(*this);
                try {
                    *result=expr(*source,nesting+extra,hint?product_hint(*source,*hint):nullptr);
                    attempt.commit();
                    anchor=result;
                    element=&result->type;
                    origin=&source->span;
                } catch (const Diagnostic& error) {
                    if (error.code!="E_INFER") throw;
                    if (!missing) missing=std::current_exception();
                }
            };
            std::vector<const Row*> deferred;
            const Row* fallback=nullptr;
            for (const auto& row:rows) {
                if (integer_expression_shape(*row.source) || float_literal_shape(*row.source)) {
                    if (!fallback) fallback=&row;
                    continue;
                }
                if (needs_numeric_context(row,scope)) deferred.push_back(&row);
                else try_anchor(row);
                if (anchor) break;
            }
            if (!anchor) for (auto row:deferred) {
                try_anchor(*row);
                if (anchor) break;
            }
            // A generic call may itself require the default type of a
            // literal, even if the call precedes it in source order.
            if (!anchor && missing && fallback) try_anchor(*fallback);
            if (!anchor && missing) std::rethrow_exception(missing);
        }
        // A homogeneous row of named callbacks has no explicit bound.
        // Infer each independently, then widen to their union. An
        // unspecialized generic name may still need the anchor's type.
        if (!hint && anchor && element->is_callable() &&
            std::all_of(rows.begin(),rows.end(),[](const auto& row){return row.source->kind==ExprKind::Name;})) {
            auto joined=*element;
            for (auto [source,result,locals,extra]:rows) {
                if (result==anchor) continue;
                scope.select(locals);
                try {
                    Attempt attempt(*this);
                    *result=expr(*source,nesting+extra,nullptr);
                    attempt.commit();
                } catch (const Diagnostic& error) {
                    if (error.code!="E_INFER") throw;
                    *result=expr(*source,nesting+extra,element,false,origin);
                }
                joined.callable_effects|=result->type.callable_effects;
            }
            for (const auto& row:rows) {
                auto& value=*row.result;
                if (value.type==joined) continue;
                if (!value.type.callable_widens_to(joined)) expect(value.type,joined,value.span,origin);
                value={ExprKind::FunctionWiden,joined,{std::move(value)}, {},{}, {},row.source->span};
            }
            return origin;
        }
        for (auto [source,result,locals,extra]:rows) {
            if (result==anchor) continue;
            scope.select(locals);
            *result=expr(*source,nesting+extra,!element && hint?product_hint(*source,*hint):element,false,origin);
            if (element) expect(result->type,*element,result->span,origin);
            else {element=&result->type;origin=&source->span;}
        }
        return origin;
    }
    void collection_items(const Expr& input,Expression& out,const Type* target,const Type* partial,
                          std::size_t nesting,std::vector<Expression>* prepared,const Span* origin) {
        if (prepared) {out.args=std::move(*prepared);return;}
        if (target) {
            const auto& element=target->elements[0];
            for (const auto& item:input.args) {
                auto value=expr(item,nesting,&element,false,origin);
                expect(value.type,element,value.span,origin);
                out.args.push_back(std::move(value));
            }
            return;
        }
        out.args.resize(input.args.size());
        Rows rows;
        rows.reserve(input.args.size());
        for (std::size_t i=0;i<input.args.size();++i) rows.push_back({&input.args[i],&out.args[i]});
        resolve_rows(rows,partial,nesting);
    }
    Expression expr_impl(const Expr& input, std::size_t nesting,const Type* expected,bool acquire,
                         std::vector<Expression>* prepared=nullptr,const Span* origin=nullptr) {
        stack_.check();
        llvm::SaveAndRestore<bool> packing(packing_sequence_,packing_sequence_ ||
            ((input.kind==ExprKind::List || input.kind==ExprKind::Array) && input.args.size()>=256));
        if (nesting>expression_capacity_) fail("E_LIMIT","HIR expression nesting budget exceeded",input.span);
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
        if (!input.lambda_parameters.empty())
            fail("E_HIR","lambda parameters attached to non-lambda expression",s);
        if (input.kind!=ExprKind::Slice && input.slice_mask)
            fail("E_HIR","unexpected slice mask",s);
        if (input.kind != ExprKind::Literal && input.literal)
            fail("E_HIR", "unexpected literal payload", s);
        if (input.target && input.kind!=ExprKind::Cast && input.kind!=ExprKind::Array &&
            input.kind!=ExprKind::List && input.kind!=ExprKind::ListToArray && input.kind!=ExprKind::Call)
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
        if (input.kind==ExprKind::PrefixChain) {
            arity(1);
            if (input.steps.empty() || !input.specialization.empty()) fail("E_HIR","invalid prefix chain",s);
            const auto* hint=expected && expected->is_float() && float_literal_shape(input)?expected:nullptr;
            out.args.push_back(expr(input.args[0],nesting+1,hint));
            out.type=out.args.front().type;
            out.steps=input.steps;
            for (const auto& step:out.steps) {
                if (step.kind==ExprKind::Not) expect(out.type,Type::boolean(),step.span);
                else if (step.kind==ExprKind::Pos || step.kind==ExprKind::Neg || step.kind==ExprKind::BitNot) {
                    if (!out.type.is_integer() && !(step.kind!=ExprKind::BitNot && out.type.is_float()))
                        fail("E_TYPE","operation requires a numeric operand of the appropriate kind",step.span);
                } else fail("E_HIR","invalid prefix operator",step.span);
            }
            return out;
        }
        if (input.kind==ExprKind::Chain) {
            if (input.steps.empty() || input.args.size()!=input.steps.size()+1)
                fail("E_HIR","wrong operator count in chain",s);
            return chain(input,nesting,expected,origin);
        }
        if (!input.steps.empty()) fail("E_HIR","unexpected operator sequence",s);
        if (auto op=atomic_op(input.kind)) {
            arity(atomic_arity(*op));
            out.args.push_back(expr(input.args[0],nesting+1));
            if (!atomic_target(out.args.front().type))
                fail("E_TYPE","atomic bank tag must be a non-generic struct or enum declared in a module",s);
            const auto type=Type::natural(64);
            for (std::size_t n=1;n<input.args.size();++n) {
                out.args.push_back(expr(input.args[n],nesting+1,&type));
                expect(out.args.back().type,type,out.args.back().span);
            }
            out.type=*op==Op::AtomicStore?Type::unit():Type::natural(64);
            return out;
        }
        if (input.kind==ExprKind::VirtProcessId || input.kind==ExprKind::VirtUserRead) {
            arity(0);
            out.type=Type::natural(64);
            return out;
        }
        if (input.kind==ExprKind::VirtUserBatch) {
            arity(1);
            out.type=Type::natural(64);
            out.args.push_back(expr(input.args[0],nesting+1,&out.type));
            expect(out.args.front().type,out.type,out.args.front().span);
            return out;
        }
        if (input.kind==ExprKind::VirtUserWrite) {
            arity(2);
            for (auto type:{Type::array(Type::natural(8),64),Type::natural(64)}) {
                out.args.push_back(expr(input.args[out.args.size()],nesting+1,&type));
                expect(out.args.back().type,type,out.args.back().span);
            }
            out.type=Type::natural(64);
            return out;
        }
        if (const auto* reg=virt_register(input.kind)) {
            arity(reg->argument_bits()?1:0);
            if (reg->argument_bits()) {
                const auto type=Type::natural(reg->argument_bits());
                out.args.push_back(expr(input.args[0],nesting+1,&type));
                expect(out.args.back().type,type,out.args.back().span);
            }
            out.type=reg->read?Type::natural(reg->bits):Type::unit();
            return out;
        }
        if (input.kind==ExprKind::Child) {
            const auto u64=Type::natural(64),timeout=Type::option(Type::natural(32));
            std::vector<Type> types{u64};
            if (input.args.size()==5) types={Type::text(),Type::list(Type::text()),timeout,Type::bytes(),u64};
            else if (input.args.size()==2) types={u64,timeout};
            else arity(1);
            for (std::size_t i=0;i<types.size();++i) {
                out.args.push_back(expr(input.args[i],nesting+1,&types[i]));
                expect(out.args.back().type,types[i],out.args.back().span);
            }
            out.type=types.size()==2?Type::tuple({u64,u64,Type::bytes()}):Type::tuple({u64,u64});
            return out;
        }
        if (input.kind==ExprKind::Tcp || input.kind==ExprKind::TcpClient) {
            if (input.kind==ExprKind::TcpClient) arity(3);
            const bool blocks=input.args.size()==6;
            if (!blocks && input.args.size()!=5 && input.args.size()!=4) arity(3);
            const auto u64=Type::natural(64);
            for (std::size_t i=0;i<input.args.size();++i) {
                auto type=i==5?Type::list(Type::bytes()):
                    (i==0 || (i==4 && blocks) || (i==3 && input.args.size()==4))?Type::bytes():u64;
                out.args.push_back(expr(input.args[i],nesting+1,&type));
                expect(out.args.back().type,type,out.args.back().span);
            }
            out.type=Type::tuple({u64,u64,Type::bytes()});
            return out;
        }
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
                const auto* param=call->lambda_parameters.size()==1?&call->lambda_parameters.front():nullptr;
                auto source=expr(input.args[0],nesting+1,param && param->annotation?&*param->annotation:nullptr);
                bool propagate=stage.kind==ExprKind::Propagate;
                std::optional<Type> result_hint;
                if (propagate) {
                    if (defer_depth_) fail("E_CONTROL","propagation '?' cannot leave a defer block",stage.span);
                    check_propagation_target(stage.span);
                    if (!inferred_boundary() && expected && !symbolic(*expected))
                        result_hint=option_boundary()?Type::option(*expected):Type::result(*expected,return_type().type_arguments[1]);
                } else if (expected && !symbolic(*expected)) result_hint=*expected;
                auto use=propagate && result_hint && result_hint->is_result() && (result_hint->type_arguments[1].is_list() || result_hint->type_arguments[1].is_sum())
                    ?LambdaUse::CollectErrors:LambdaUse::Ordinary;
                if (propagate && result_hint && open_lambda()) use=LambdaUse::PropagatedStage;
                auto invoked=resolve_lambda(*call,nesting+1,result_hint?&*result_hint:nullptr,std::move(source),use);
                if (!propagate) return invoked;
                check_propagation_operand(invoked.type,stage.span,expected);
                auto tag=invoked.type.is_result()?propagated_error(invoked.type.type_arguments[1],stage.span):std::nullopt;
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
                (integer_expression_shape(source) || float_literal_shape(source) || source.kind==ExprKind::Lambda ||
                 source.kind==ExprKind::List || source.kind==ExprKind::Array || source.kind==ExprKind::MapLiteral ||
                 source.kind==ExprKind::Tuple ||
                 (source.kind==ExprKind::Name && source.name=="None" && !bindings_.contains(source.name)))) {
                const bool indirect=bindings_.contains(call->name);
                bool direct=false;
                auto index=static_cast<std::size_t>(marker-call->args.begin());
                if (indirect) ++index; // callable value is the first operand
                if (!bindings_.contains(call->name.substr(0,call->name.find('.')))) {
                    auto known=callable(visible_callee(*call),nullptr,call->span);
                    direct=known!=signatures_.end() && !known->second.receiver && !known->second.immediate_callback;
                    if (direct && known->first=="range" && known->second.type_parameters.size()==2 &&
                        known->second.result.nominal=="Range" && implicit_range_start(*call)) ++index;
                }
                if (direct || indirect) {
                    auto mode=marker->argument_mode;
                    const auto mode_begin=marker->argument_mode_begin;
                    *marker=source;
                    marker->argument_mode=mode;
                    marker->argument_mode_begin=mode_begin;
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
            // A local stage already has a checked signature. Give its
            // value argument the same context as an ordinary indirect
            // call, without reordering the source or borrowing a local
            // type across a possible reallocation in expr().
            std::optional<Type> source_type;
            if (auto local=bindings_.find(call->name);local!=bindings_.end() &&
                !local->second.empty() && !generic_alias(call->name) &&
                marker->argument_mode==ParameterMode::Value && source.argument_mode==ParameterMode::Value) {
                const auto& target=output_.locals[local->second.back()].type;
                auto slot=static_cast<std::size_t>(marker-call->args.begin());
                if (target.is_callable() && target.parameter_count()==call->args.size() &&
                    target.parameter_mode(slot)==ParameterMode::Value)
                    source_type=target.elements[slot];
            }
            auto value=expr(source,nesting+1,source_type?&*source_type:nullptr);
            auto name="<pipe:"+std::to_string(output_.locals.size())+">"; // impossible source name
            bool writable=marker->argument_mode==ParameterMode::Inout;
            marker->kind=ExprKind::Name;
            marker->name=name;
            scopes_.emplace_back();
            auto local=bind(name,value.type,writable,s);
            output_.locals[local].temporary=true;
            auto invoked=[&] {
                const PipeArgument pipe{local,value,*call,marker->span.begin!=call->span.begin};
                llvm::SaveAndRestore<const PipeArgument*> scope(pipe_argument_,&pipe);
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
            // The first independently typed element resolves the holes.
            // Never install the partial hint as a runtime collection type.
            const Type* partial=nullptr;
            if (target && !input.target && symbolic(*target)) {
                partial=&target->elements[0];
                target=nullptr;
            }
            if (target) {check_type(*target,limits_,s);if (!target->is_list()) fail("E_HIR","invalid List target",s);}
            if (!target && input.args.empty()) fail("E_INFER","empty List requires an explicit or contextual type",s);
            if (input.args.size()>limits_.mir.list_elements) fail("E_LIMIT","List constructor exceeds element budget",s);
            collection_items(input,out,target,partial,nesting+1,prepared,target==expected?origin:nullptr);
            out.type=target?*target:Type::list(out.args[0].type);
            check_type(out.type,limits_,s);return out;
        }
        if (input.kind==ExprKind::Array) {
            if (bindings_.contains("Array")) fail("E_TYPE","local binding 'Array' is not callable",s);
            if (!input.specialization.empty() || !input.labels.empty())
                fail("E_ARGUMENT","Array constructor takes only positional elements",s);
            const Type* target=input.target?&*input.target:(expected && expected->is_array()?expected:nullptr);
            const Type* partial=nullptr;
            if (target && !input.target && symbolic(*target)) {
                partial=&target->elements[0];
                target=nullptr;
            }
            if (target) {
                check_type(*target,limits_,s);
                if (!target->is_array()) fail("E_HIR","invalid Array constructor target",s);
                if (input.args.size()!=target->extent) fail("E_ARGUMENT","Array constructor element count differs from "+target->display(),s);
                out.type=*target;
            } else if (input.args.empty()) fail("E_INFER","empty Array requires an explicit or contextual type",s);
            if (input.args.size()>UINT32_MAX) fail("E_LIMIT","Array length exceeds UInt32 representation",s);
            collection_items(input,out,target,partial,nesting+1,prepared,target==expected?origin:nullptr);
            if (!target) out.type=Type::array(out.args[0].type,static_cast<std::uint32_t>(out.args.size()));
            check_type(out.type,limits_,s);
            return out;
        }
        if (input.kind==ExprKind::Call) return resolve_call(input,nesting,expected,false,{},{},acquire);
        if (input.kind==ExprKind::IndirectCall) return resolve_indirect(input,nesting);
        if (input.kind==ExprKind::MemberCall) return resolve_member(input,nesting,expected,acquire);
        if (input.kind==ExprKind::Name && input.args.empty()) if (auto alias=generic_alias(input.name)) {
            const auto& sig=signatures_.at(alias->target);
            if ((!expected || !expected->is_callable()) && !sig.effect_upper &&
                alias->prefix.size()+input.specialization.size()<sig.type_parameters.size())
                fail("E_INFER","use '"+input.name+"' in a call or provide an expected function type",s,
                     {{"generic function bound here",alias->declaration}});
            if (alias->prefix.empty()) return function_reference(input,expected,sig,alias->target,nesting);
            auto reference=input;
            reference.specialization=alias->arguments(input);
            return function_reference(reference,expected,sig,alias->target,nesting);
        }
        if (input.kind==ExprKind::Name && input.args.empty() && !bindings_.contains(input.name)) {
            if (auto length=length_values_.find(input.name);length!=length_values_.end()) {
                if (!input.specialization.empty()) fail("E_TYPE","cannot specialize an Array length",s);
                auto type=Type::natural(64);
                return {ExprKind::Literal,type,{},{},{},Value::integer(type,llvm::APInt(64,length->second)),s};
            }
            auto name=visible_name(input.name,s);
            if (auto value=constant_value(name,input)) return std::move(*value);
            if (constant_calls_ && !signatures_.contains(name)) constant_calls_->request(name,s);
            if (auto found=observe_signature(name);found!=signatures_.end() && !found->second.constructor && !found->second.missing)
                return function_reference(input,expected,found->second,found->first,nesting);
            if (auto variant=constructor_reference(input.name,s,expected,input.specialization,nesting)) return std::move(*variant);
        }
        if (input.kind==ExprKind::Field) if (auto path=namespace_path(input,true)) {
            auto name=visible_name(path->name,*path->first_member);
            if (auto value=constant_value(name,input)) return std::move(*value);
            if (name!=path->name) {
                if (constant_calls_ && !signatures_.contains(name)) constant_calls_->request(name,s);
                if (auto found=observe_signature(name);found!=signatures_.end() && !found->second.constructor && !found->second.missing)
                    return function_reference(input,expected,found->second,found->first,nesting);
                const auto& specialization=input.specialization.empty()?input.args[0].specialization:input.specialization;
                if (auto variant=constructor_reference(path->name,s,expected,specialization,nesting)) return std::move(*variant);
            }
        }
        if (input.kind==ExprKind::Field && input.args.size()==1 && input.args[0].kind==ExprKind::Name
            && !bindings_.contains(input.args[0].name)) {
            const auto& specialization=input.specialization.empty()?input.args[0].specialization:input.specialization;
            if (auto variant=constructor_reference(input.args[0].name+"."+input.name,s,expected,specialization,nesting)) return std::move(*variant);
        }
        if (!input.specialization.empty()) fail("E_INFER","explicit specialization requires a generic call or constructor",s);
        if (input.kind==ExprKind::TextJoin) {
            if (input.args.empty()) fail("E_HIR","formatted Text requires a segment",s);
            auto text=Type::text();
            for (const auto& arg:input.args) {
                auto value=expr(arg,nesting+1);
                auto field=value.span;
                if (value.type.is_sum() && !inferred_errors(value.type))
                    value={ExprKind::VariantText,text,{std::move(value)},{},{},{},field};
                else if (value.type.is_char())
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
                // Direct arguments and lifted captures still have source locations here.
                // MIR independently verifies the actual worker signature after lowering.
                auto check_transfer=[](const Type& type,const Span& at,bool result) {
                    const char* kind=type.contains_shared()?"Shared":type.contains_callable()?"a callback":nullptr;
                    if (!kind) return;
                    fail("E_TASK",std::string(result?"task result":"task input")+" cannot contain "+kind+
                         (result?". Return the computed value instead":". Pass the data the task needs instead"),at);
                };
                for (std::size_t j=0;j<call.args.size();++j) {
                    const auto& arg=call.args[j];
                    if (call.mode(j)!=ParameterMode::Value && call.mode(j)!=ParameterMode::Borrow &&
                        call.mode(j)!=ParameterMode::Take)
                        fail("E_TASK","task arguments must be values, read-only borrows or explicit transfers",arg.span);
                    check_transfer(arg.type,arg.span,false);
                }
                check_transfer(call.type,job.args.front().span,true);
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
        std::optional<Expression> right_anchor;
        bool list_context_binary=input.kind==ExprKind::Add || input.kind==ExprKind::Equal || input.kind==ExprKind::NotEqual;
        if (list_context_binary && input.args.size()==2 && input.args[0].kind==ExprKind::List && !input.args[0].target &&
            (input.args[1].kind!=ExprKind::List || input.args[1].target) && !(input.kind==ExprKind::Add && expected && expected->is_list()))
            right_anchor=expr(input.args[1],nesting+1);
        // A bare Ok or Err needs the opposite operand for its missing type.
        // Resolve that operand once, preserving runtime source order in args.
        if ((input.kind==ExprKind::Equal || input.kind==ExprKind::NotEqual) && input.args.size()==2) {
            const auto& left=input.args[0];
            if (left.kind==ExprKind::Call && (left.name=="Ok" || left.name=="Err") &&
                left.specialization.empty() && left.owner_specialization.empty())
                right_anchor=expr(input.args[1],nesting+1);
        }
        if (prepared) out.args=std::move(*prepared);
        for (std::size_t i=0;!prepared && i<input.args.size();++i) {
            const Type* hint=i==0 && right_anchor && right_anchor->type.is_result()?&right_anchor->type:nullptr;
            if (input.kind==ExprKind::Power && i==0 && expected && (expected->is_fixed_integer() || expected->is_float()))
                hint=expected;
            if (input.kind==ExprKind::Power && i==1 && out.args[0].type.is_float() && float_literal_shape(input.args[i]))
                hint=&out.args[0].type;
            if (contextual_binary(input.kind) &&
                ((i==1 && out.args[0].type.is_fixed_integer()) || (expected && expected->is_fixed_integer())) &&
                integer_expression_shape(input.args[i])) {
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
                else if (i==0 && right_anchor && right_anchor->type.is_list()) hint=&right_anchor->type;
            }
            if (expected && (input.kind==ExprKind::Tuple || input.kind==ExprKind::Record)) {
                if (auto child=product_element(input,*expected,i)) hint=product_hint(input.args[i],*child);
            } else if (input.kind==ExprKind::If && i>0) hint=expected?expected:(i==2?&out.args[1].type:nullptr);
            else if (!hint && (input.kind==ExprKind::Equal || input.kind==ExprKind::NotEqual) && i==1) hint=&out.args[0].type;
            if (input.kind==ExprKind::Propagate) {
                // Move the entire binding before inspecting its tag.
                if (input.args[i].argument_mode==ParameterMode::Take) {
                    out.args.push_back(transfer_binding(input.args[i]));
                    continue;
                }
                std::optional<Type> propagation_type;
                const bool direct=input.args[i].kind==ExprKind::Call || input.args[i].kind==ExprKind::MemberCall;
                const auto* success=expected && !symbolic(*expected)?expected:nullptr;
                const auto* error=return_type().is_result() && !pending_result(return_type())?
                    &return_type().type_arguments[1]:nullptr;
                if (success && option_boundary()) {
                    propagation_type=Type::option(*success);
                } else if (success && error) {
                    auto owner=signatures_.find("<enum:Result>");
                    if (owner!=signatures_.end())
                        propagation_type=instantiate(owner->second.result,{*success,*error},limits_,s);
                } else if (direct && (error || (success && inferred_boundary()))) {
                    // Only one half is known. A contextual hole must never
                    // become a concrete call argument.
                    propagation_type=Type::result(success?*success:Type::generic_parameter(0),
                                                  error?*error:Type::generic_parameter(1));
                }
                if (propagation_type) {
                    llvm::SaveAndRestore<const Type*> scope(propagation_hint_,&*propagation_type);
                    out.args.push_back(expr(input.args[i],nesting+1,&*propagation_type,acquire));
                    continue;
                }
            }
            const bool product=input.kind==ExprKind::Tuple || input.kind==ExprKind::Record;
            const Span* source=hint && (product || hint==expected)?origin:nullptr;
            if (i==1 && contextual_binary(input.kind) && hint==&out.args[0].type && hint->is_fixed_integer())
                source=integer_expression_shape(input.args[0])?origin:&input.args[0].span;
            out.args.push_back(i==1 && right_anchor?std::move(*right_anchor):
                expr(input.args[i],nesting+1,hint,acquire && input.kind==ExprKind::Propagate,
                     source));
        }
        // Infer a literal from the other operand in both directions, without
        // changing source evaluation order or converting existing variables.
        if (contextual_binary(input.kind) && out.args.size()==2) {
            for (unsigned i=0;i<2;++i)
                if (out.args[i].type.is_big_integer() && out.args[1-i].type.is_fixed_integer() &&
                    integer_expression_shape(input.args[i]))
                    out.args[i]=contextual_integer(std::move(out.args[i]),out.args[1-i].type,&input.args[1-i].span);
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
            if (!type.is_named_product()) {
                auto hint=payload_hint(type,input.name);
                if (!hint.empty()) fail("E_TYPE",type.display()+" has no field '"+input.name+"'"+hint,s);
                fail("E_TYPE","named field access requires a structure or record",s);
            }
            auto field=std::find(type.fields.begin(),type.fields.end(),input.name);
            if (field==type.fields.end()) unknown_field(type,input.name,s,false);
            field_access(type,input.name,s,true);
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
                auto& source=out.args[0];
                if (auto bits=bit_bound(source);bits && bits->fits(out.type)) break;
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
            check_propagation_operand(out.args[0].type,s,expected);
            check_propagation_target(s);
            if (out.args[0].type.is_result()) out.index=propagated_error(out.args[0].type.type_arguments[1],s);
            out.type=out.args[0].type.type_arguments[0];
            break;
        case ExprKind::Call: fail("E_HIR","unexpected call dispatch",s);
        default: fail("E_HIR", "unknown expression kind", s);
        }
        if (expected && expected->is_fixed_integer() && integer_literal_shape(input))
            out=contextual_integer(std::move(out),*expected,origin);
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
            // extents holds the possible lengths of the gap, not the backing
            // array. A List has no static bound on the number of skipped items.
            // Anonymous fixed-array gaps are checked against prior arms
            // once the complete pattern and its sibling constraints exist.
            if (out.gap && expected.contains_result() && (expected.is_list() ||
                ((view || !input.name.empty()) &&
                 std::any_of(extents.begin(),extents.end(),[](auto n){return n!=0;})))) {
                const auto at=input.rest_span.value_or(s);
                const auto first=*out.gap;
                std::string where;
                if (!extents.empty() && std::all_of(extents.begin(),extents.end(),
                        [&](auto n){return n==extents.front();})) {
                    where=extents.front()==1?" at index "+std::to_string(first):
                        " at indices "+std::to_string(first)+" through "+std::to_string(first+extents.front()-1);
                } else where=" starting at index "+std::to_string(first)+" if the range is nonempty";
                if (input.name.empty())
                    fail("E_MUST_USE","'*_' may skip Result elements"+where+
                         ". Match the exact length or handle each element in a loop",at);
                fail("E_MUST_USE","a borrowed range cannot discharge pending Result elements"+where+
                     ". Handle each element in a loop",at);
            }
            if (!input.name.empty()) {
                if (!out.gap || input.name=="_") fail("E_HIR","invalid named sequence rest",s);
                for (const auto& prior:captures) if (prior.name==input.name)
                    fail("E_NAME","duplicate pattern capture '"+input.name+"'",s,{{"previous capture",prior.span}});
                captures.push_back({input.name,expected,s,true,std::move(extents)});
            }
            const auto& element=expected.elements.front();
            out.explicit_results_handled=element.is_result() &&
                !element.type_arguments[0].contains_result() && !element.type_arguments[1].contains_result();
            for (const auto& child:input.children) {
                out.children.push_back(typed_pattern(child,element,captures,nesting+1));
                const auto& item=out.children.back();
                if (item.kind!=K::Constructor && !item.discard_all_tags)
                    out.explicit_results_handled=false;
            }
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
            // Both tags are distinct and every payload is an explicit
            // wildcard. This proves reachability of both alternatives and
            // exhaustiveness, but does not discharge nested obligations.
            if (out.children.size()==2 && expected.is_result() &&
                out.children[0].variant!=out.children[1].variant &&
                std::all_of(out.children.begin(),out.children.end(),[](const TypedPattern& p) {
                    return p.kind==PatternKind::Constructor && p.children.size()==1 &&
                           p.children.front().kind==PatternKind::Wildcard;
                })) {
                out.discard_all_tags=true;
                return out;
            }
            Coverage coverage(s);
            PatternMatrix rows;
            for (const auto& child:out.children) {
                coverage.require_reachable(rows,child,expected,view,true);
                rows.push_back({{&child},rows.size()});
            }
            // Prove the union once before combining it with other columns.
            // A borrowed range may have several logical lengths. Leave its
            // coverage to the per-extent checks. If this optional proof runs
            // out of work, keep the original choices for ordinary analysis.
            if (expected.is_collection() && !view) {
                try {
                    out.exhaustive_choices=!coverage.subject_useful(rows,nullptr,expected,nullptr);
                } catch (const Diagnostic& error) {
                    if (error.code!="E_LIMIT") throw;
                }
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
            std::string identity;
            if (input.name==pull_some_pattern) {
                if (!is_option(expected))
                    fail("E_TYPE","for ... from expects Option[T], found "+expected.display()+
                         (expected.is_result() && is_option(expected.type_arguments.front())?
                          ". Use ? to propagate the error":""),s);
                identity="Option.Some";
            } else {
                auto root=input.name.substr(0,input.name.find('.'));
                if (bindings_.contains(root)) fail("E_PATTERN","value pattern must refer to a constant constructor, not local binding '"+root+"'",s);
                identity=visible_name(input.name,s);
            }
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
        auto owner=[&]() {return input.kind==K::Record?std::string("record"):input.name;};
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
                index=pattern_field(expected,*names,input.labels,used,label,owner(),site);
            }
            if (index>=fields->size()) fail("E_PATTERN","too many payload patterns",site);
            if (used[index]) fail("E_PATTERN","payload field '"+label+"' matched twice in "+owner(),
                                  site,{{"previous pattern",*used[index]}});
            if (expected.kind==TypeKind::Struct) {
                const auto& field=expected.fields.at(index);
                if (label.empty() && field_restriction(expected,field,site))
                    fail("E_VISIBILITY","positional pattern "+std::to_string(index+1)+" of '"+
                         input.name+"' targets a module-only field. Match public fields by name and add '*_'",site);
                if (!label.empty()) field_access(expected,field,site);
            }
            used[index]=site;
            out.indices.push_back(static_cast<std::uint32_t>(index));
            out.children.push_back(typed_pattern(input.children[i],(*fields)[index],captures,nesting+1));
        }
        if (!input.rest && std::any_of(used.begin(),used.end(),[](const auto& value){return !value;})) {
            if (!names) fail("E_PATTERN","closed pattern must cover every field",s);
            auto message="closed pattern must cover every field in "+owner();
            for (std::size_t j=0;j<names->size();++j) {
                const auto& missing=(*names)[j];
                if (used[j] || missing.empty() || field_restriction(expected,missing,s)) continue;
                message+=". Missing field '"+missing+"'";
                break;
            }
            // The closing parenthesis belongs to this constructor, even
            // when an enclosing constructor ends immediately afterwards.
            auto close=s;
            if (input.has_payload && close.end>close.begin) close.begin=close.end-1;
            fail("E_PATTERN",message+". Add '*_' to ignore remaining fields",close);
        }
        if (input.rest && input.kind==K::Tuple) fail("E_PATTERN","tuple binding has no rest wildcard",s);
        return out;
    }
    void bind_captures(TypedPattern& pattern,const std::map<std::string,LocalId>& locals) {
        if (pattern.kind==PatternKind::Capture || (pattern.kind==PatternKind::Sequence && !pattern.name.empty())) pattern.local=locals.at(pattern.name);
        for (auto& child:pattern.children) bind_captures(child,locals);
    }
    static bool expects_target_type(StmtKind kind,std::optional<ExprKind> op) {
        // Shifts and powers have independent count/exponent types.
        return kind==StmtKind::Assign || (op && op!=ExprKind::Power && op!=ExprKind::Shl && op!=ExprKind::Shr);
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
        if (!bindings_.contains(input.name) && signatures_.contains(constant_key(visible_name(input.name,s))))
            fail("E_MUTABILITY","cannot assign to constant '"+input.name+"'",s);
        if (auto alias=generic_alias(input.name))
            fail("E_MUTABILITY","cannot assign to immutable binding '"+input.name+"'",s,
                 {{"immutable binding declared here",alias->declaration,RelatedSpan::Kind::BindingConflict}});
        out.local = lookup(input.name, s);
        const auto& local = output_.locals[*out.local];
        if (!local.mutable_binding) fail("E_MUTABILITY", "cannot assign to immutable binding '" + input.name + "'", s,
                                         {{"immutable binding declared here",local.span,RelatedSpan::Kind::BindingConflict}});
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
            if (found==assignment_type.fields.end()) unknown_field(assignment_type,step.field,at,true);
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
    static bool branch_literal(ExprKind kind) {
        return kind==ExprKind::Tuple || kind==ExprKind::Record ||
               kind==ExprKind::List || kind==ExprKind::Array;
    }
    // Only follow tails that forward the very same result. A typed do,
    // a managed scope or a declaration has its own typing context.
    static bool shared_literal_tails(const Stmt& root) {
        std::vector<const Stmt*> pending{&root};
        std::optional<ExprKind> common;
        bool numeric=false, constructors=true;
        while (!pending.empty()) {
            auto block=pending.back();
            pending.pop_back();
            for (const auto& arm:block->cases) {
                if (arm.body.empty()) continue;
                const auto& last=arm.body.back();
                if (last.kind==StmtKind::Match && last.match_mode==MatchMode::Statement) {
                    pending.push_back(&last);
                    continue;
                }
                if (last.kind==StmtKind::Scope || last.kind==StmtKind::LocalBlock) return false;
                if (last.kind!=StmtKind::Evaluate) continue;
                if (last.expressions.size()!=1) return false;
                const auto kind=last.expressions.front().kind;
                if (!branch_literal(kind)) {
                    constructors=constructors && constructor_candidate(last.expressions.front());
                    numeric=numeric || numeric_context(last.expressions.front());
                    continue;
                }
                if (common && *common!=kind) return false;
                common=kind;
            }
        }
        return numeric || constructors || common.has_value();
    }
    struct BranchGroup {
        struct Leaf { Expr source; std::vector<LocalId> bindings; std::size_t extra; };
        // Use indices until the enclosing statements have stopped moving.
        struct Destination { std::size_t arm, index; bool nested; };
        std::vector<std::vector<Destination>> blocks;
        std::vector<Leaf> leaves;
        std::vector<LocalId> readers;
        std::size_t base, depth;
    };
    void finish_branches(BranchGroup& group,Statement& root) {
        if (group.leaves.empty()) return;
        std::vector<Expression> values(group.leaves.size());
        // A variable or call can supply a complete type for every literal.
        // Conversely, several partial literals can jointly type a generic
        // call. Prefer the group that already has a numeric type.
        Rows first,second;
        const bool literals=branch_literal(group.leaves.front().source.kind);
        for (std::size_t i=0;i<values.size();++i) {
            auto& leaf=group.leaves[i];
            auto& rows=branch_literal(leaf.source.kind)==literals?first:second;
            rows.push_back({&leaf.source,&values[i],&leaf.bindings,leaf.extra});
        }
        if (second.empty()) resolve_rows(first,nullptr,group.depth+1);
        else {
            auto needs_context=[&](const Rows& rows) {
                RowScope scope(*this);
                auto numeric=[&](const Row& row){return needs_numeric_context(row,scope);};
                // Product positions are checked together. Other expressions
                // can supply a whole type from any single concrete value.
                return branch_literal(rows.front().source->kind)
                    ?std::any_of(rows.begin(),rows.end(),numeric)
                    :std::all_of(rows.begin(),rows.end(),numeric);
            };
            if (needs_context(first) && !needs_context(second)) first.swap(second);
            const Type* hint=nullptr;
            const Span* origin=nullptr;
            {
                Attempt attempt(*this);
                try {
                    origin=resolve_rows(first,nullptr,group.depth+1);
                    attempt.commit();
                    hint=&first.front().result->type;
                } catch (const Diagnostic& error) {
                    if (error.code!="E_INFER") throw;
                }
            }
            origin=resolve_rows(second,hint,group.depth+1,origin);
            if (!hint) resolve_rows(first,&second.front().result->type,group.depth+1,origin);
        }
        const auto common=values.front().type;
        std::vector<std::pair<Statement*,std::size_t>> todo{{&root,0}};
        while (!todo.empty()) {
            auto [block,index]=todo.back();
            todo.pop_back();
            block->match_result=common;
            for (auto dest:group.blocks[index]) {
                auto& arm=block->cases[dest.arm];
                if (!dest.nested) {
                    arm.value=std::move(values[dest.index]);
                    continue;
                }
                auto& child=arm.body.back();
                child.match_mode=MatchMode::Val;
                child.local=hidden_local(common,child.span,"<block result>");
                arm.value=local_value(*child.local,child.span);
                todo.emplace_back(&child,dest.index);
            }
        }
    }
    struct ScopeValue { const Type* hint; };
    std::pair<Statement,bool> match(const Stmt& input,std::size_t nesting,bool nested=false,
                                    const Type* hint=nullptr,bool shared_scope=false,
                                    BranchGroup* inherited=nullptr) {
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
        else if (input.match_mode==MatchMode::Assert) out.match_result=Type::boolean();
        else if (input.annotation) { check_type(*input.annotation,limits_,s); out.match_result=*input.annotation; }
        const auto& subject=input.expressions.front();
        auto id=view_id(subject);
        if (id && output_.locals[*id].type==Type::bytes()) require_owned_binding(*id,subject.span);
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
        // A product may be incomplete in every arm. Delay matching
        // literal shapes together instead of speculating on entire trees.
        std::exception_ptr first_inference_error;
        BranchGroup local_group;
        auto group=inherited;
        if (!group && !out.match_result && !shift && !power_base && input.cases.size()>1 &&
            (nested || input.match_mode!=MatchMode::Statement) && shared_literal_tails(input)) {
            group=&local_group;
            group->base=scopes_.size();
            group->depth=nesting;
        }
        const auto block=group?group->blocks.size():0;
        if (group) group->blocks.emplace_back();
        const Span* result_origin=nullptr;
        out.cases.reserve(input.cases.size()); // pattern and result spans remain stable
        for (const auto& arm:input.cases) {
            Captures captures;
            auto pattern=typed_pattern(arm.pattern,type,captures,nesting+1,view);
            if (arm.implicit_loop_fallback) {
                // An irrefutable loop pattern has no mismatch edge. Neither
                // implicit break nor continue may discard an unhandled Result.
                if (!coverage.subject_useful(rows,nullptr,type,view)) continue;
                if (type.contains_result()) coverage.check_loop_result(rows,type,view);
            }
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
            coverage.require_reachable(rows,pattern,type,view);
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
            // A false guard leaves the subject for the following arm. An
            // immediate assertion failure explicitly rejects the whole input.
            const bool rejects_input=selected.pattern.kind==PatternKind::Wildcard &&
                !arm.body.empty() && arm.body.front().kind==StmtKind::Assert &&
                !arm.body.front().expressions.empty() &&
                arm.body.front().expressions.front().kind==ExprKind::Literal &&
                arm.body.front().expressions.front().literal &&
                arm.body.front().expressions.front().literal->bits.isZero();
            if (!rejects_input && (!selected.guard || selected.guard->kind!=ExprKind::Literal || !selected.guard->literal->bits.isZero()))
                coverage.check_discards(rows,type,view,selected.pattern,arm.pattern,
                    [&](const TypedPattern& node,std::size_t index,const Span& at) {
                        const auto& fields=node.variant?node.type.variant_fields.at(*node.variant):node.type.fields;
                        skipped_result_field(node.type,&fields,index,at);
                    });
            bool value_mode=nested || input.match_mode!=MatchMode::Statement;
            const auto& prefix=arm.body;
            std::optional<Stmt> tail;
            if (value_mode && !prefix.empty() && (prefix.back().kind==StmtKind::Evaluate ||
                (prefix.back().kind==StmtKind::Scope && (prefix.back().pattern || !prefix.back().name.empty())) ||
                (prefix.back().kind==StmtKind::Match && prefix.back().match_mode==MatchMode::Statement))) {
                tail=prefix.back();
            }
            auto [body,arm_falls]=sequence(prefix,nesting+1,tail.has_value(),
                                           tail && out.match_result?&*out.match_result:nullptr);
            selected.body=std::move(body);
            if (tail) {
                auto context=out.match_result?&*out.match_result:nullptr;
                if (tail->kind==StmtKind::Match || tail->kind==StmtKind::Scope) {
                    ScopeValue value{context};
                    auto joining=arm_falls?group:nullptr;
                    const auto child=joining?joining->blocks.size():0;
                    auto [inner,normal]=tail->kind==StmtKind::Scope
                        ? statement(*tail,nesting+1,&value)
                        : match(*tail,nesting+1,true,context,false,joining);
                    arm_falls=arm_falls && normal;
                    if (arm_falls && joining)
                        group->blocks[block].push_back({out.cases.size(),child,true});
                    else if (arm_falls) selected.value=local_value(inner.scope_result?*inner.scope_result:*inner.local,tail->span);
                    selected.body.push_back(std::move(inner));
                } else {
                    if (tail->expressions.size()!=1) fail("E_HIR","malformed block value",tail->span);
                    if (!context && power_base && power_base->is_float() && float_literal_shape(tail->expressions[0]))
                        context=&*power_base;
                    if (group && arm_falls) {
                        auto& dest=group->blocks[block];
                        dest.push_back({out.cases.size(),group->leaves.size(),false});
                        auto& leaf=group->leaves.emplace_back(BranchGroup::Leaf{
                            std::move(tail->expressions[0]),{},nesting-group->depth});
                        for (auto i=group->base;i<scopes_.size();++i)
                            leaf.bindings.insert(leaf.bindings.end(),scopes_[i].begin(),scopes_[i].end());
                    } else if (!context && arm_falls && !shift && !power_base && input.cases.size()>1) {
                        {
                            Attempt attempt(*this);
                            try {
                                selected.value=expr(tail->expressions[0],nesting+1);
                                attempt.commit();
                            } catch (const Diagnostic& error) {
                                if (error.code!="E_INFER") throw;
                                if (!first_inference_error) first_inference_error=std::current_exception();
                            }
                        }
                        if (!selected.value)
                            pending.push_back({out.cases.size(),std::move(tail->expressions[0]),scopes_.back()});
                    } else {
                        auto value=expr(tail->expressions[0],nesting+1,context,false,result_origin);
                        if (arm_falls) selected.value=std::move(value);
                    }
                }
            } else if (value_mode && arm_falls) {
                if (selected.body.empty() || selected.body.back().kind!=StmtKind::LocalBlock)
                    fail("E_MATCH","a value block must end with an expression on every normal path",arm.span);
                const auto& last=selected.body.back();
                selected.value=local_value(*last.local,last.span);
            }
            const bool supplies_result=selected.value && !out.match_result;
            if (selected.value) {
                const auto& value=*selected.value;
                if (power_base) check_exponent(*power_base,value.type,value.span);
                if (shift && !value.type.is_integer()) fail("E_TYPE","shift requires an integer count",value.span);
                if (out.match_result) expect_return(value.type,*out.match_result,value.span,result_origin);
                else out.match_result=value.type;
            }
            falls|=arm_falls && input.match_mode!=MatchMode::Return;
            if (!shared_scope) pop_scope();
            out.cases.push_back(std::move(selected));
            if (supplies_result) result_origin=&out.cases.back().value->span;
            if (!arm.guard) rows.push_back({{&out.cases.back().pattern},rows.size()});
        }
        if (!out.match_result && first_inference_error) std::rethrow_exception(first_inference_error);
        if (!pending.empty()) {
            Rows values;
            values.reserve(pending.size());
            for (auto& retry:pending) {
                auto& value=out.cases[retry.arm].value.emplace();
                values.push_back({&retry.expression,&value,&retry.bindings});
            }
            resolve_rows(values,out.match_result?&*out.match_result:nullptr,nesting+1,result_origin);
            if (!out.match_result) out.match_result=values.front().result->type;
        }
        // Reader capabilities are keyed by LocalId. Keep them available
        // for delayed expressions, with names visible only in their arm.
        if (type.is_reader_wrapper())
            for (const auto& arm:out.cases) for (auto local:arm.captures) {
                if (group) group->readers.push_back(local);
                else readers_.erase(local);
            }
        std::optional<std::uint32_t> uncovered;
        CoverageExample example;
        out.exhaustive=!coverage.subject_useful(rows,nullptr,type,view,&uncovered,&example);
        if (type.is_reader_wrapper()) {
            if (!out.exhaustive || !reader_arm) fail("E_MATCH","reader match must handle both outcomes",s);
            // Dispatch on the ownership tag before inspecting error payloads.
            // The unguarded success arm is disjoint from all earlier cases.
            if (group) for (auto& dest:group->blocks[block])
                if (dest.arm<=*reader_arm) dest.arm=dest.arm==*reader_arm?0:dest.arm+1;
            std::rotate(out.cases.begin(),out.cases.begin()+*reader_arm,out.cases.begin()+*reader_arm+1);
        }
        if (!out.exhaustive && (nested || input.match_mode!=MatchMode::Statement)) {
            std::string message="non-exhaustive value match";
            auto detail=uncovered_case(type,uncovered,example);
            if (!detail.empty()) message+=". This "+detail;
            fail("E_MATCH",std::move(message),s);
        }
        if (!out.exhaustive && nesting==1) {
            auto detail=uncovered_case(type,uncovered,example);
            if (!detail.empty()) return_gap_=RelatedSpan{std::move(detail),s};
        }
        if (group==&local_group) {
            finish_branches(local_group,out);
            for (auto id:local_group.readers) readers_.erase(id);
        }
        if (nested && falls && !inherited) {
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
    // Only these declarations can change which name a later statement
    // sees. Loop variables, case captures and other nested bindings expire
    // with their own block. Writes preserve the destination's static type.
    static bool declares_in_block(const Stmt& stmt) {
        return stmt.kind==StmtKind::Val || stmt.kind==StmtKind::Var ||
            (stmt.kind==StmtKind::Match && (stmt.match_mode==MatchMode::Val || stmt.match_mode==MatchMode::Var));
    }
    static bool needs_lambda_inputs(const Stmt& stmt) {
        if (stmt.kind!=StmtKind::Val || stmt.annotation || stmt.pattern || stmt.name.empty() ||
            stmt.name=="_" || stmt.expressions.size()!=1) return false;
        const auto& init=stmt.expressions.front();
        return init.kind==ExprKind::Lambda && ((init.args.size()==1 && init.args.front().kind==ExprKind::Call) ||
            std::any_of(init.lambda_parameters.begin(),init.lambda_parameters.end(),
                [](const auto& p){return !p.annotation;}));
    }
    struct LambdaArgument {
        std::size_t position;
        const Expr* value;
        const Stmt* later_binding;
        const MatchPattern* capture;
    };
    static const Expr& hint_stage(const Expr& expression) {
        return expression.kind==ExprKind::Pipe && expression.args.size()==2?expression.args[1]:expression;
    }
    static const Expr& hint_argument(const Expr& expression,std::size_t i) {
        const auto& stage=hint_stage(expression);
        const auto& arg=stage.args[i];
        return &stage!=&expression && arg.kind==ExprKind::PipeInput?expression.args.front():arg;
    }
    static const Type* aggregate_element(const Expr& value,const Type& type,std::size_t slot) {
        if (value.kind==ExprKind::List && type.is_list()) return &type.elements.front();
        if (value.kind==ExprKind::Array && type.is_array() && value.args.size()==type.extent)
            return &type.elements.front();
        return product_element(value,type,slot);
    }
    // A projected argument can borrow from a signature, an outer result
    // or a substitution. Keep substitutions stable until the walk ends,
    // charging all nested expansions against one structural budget.
    struct ProjectionTypes {
        std::optional<std::deque<Type>> owned;
        std::size_t nodes{};
        const Type* instantiate(const Type& pattern,const std::vector<InferenceSlot>& slots,const Span& at) {
            if (!symbolic(pattern)) return &pattern;
            auto type=substitute(pattern,slots,1,nodes,at);
            if (symbolic(type)) return nullptr;
            if (!owned) owned.emplace();
            return &owned->emplace_back(std::move(type));
        }
    };
    struct ReturnedStep {
        const Expr* value;
        std::size_t parent,slot;
        bool dependent{};
        std::optional<std::size_t> parameter{};
    };
    struct BodyHints {
        const Expr& lambda;
        std::vector<const Stmt*>& waiting;
        bool defaults;
    };
    std::vector<const Type*> returned_inputs(const Expr& call,const Type* expected,ProjectionTypes& storage,
                                             const ReturnedStep* children=nullptr,const BodyHints* body=nullptr) {
        // A lexical binding hides a global function or constructor even
        // while its signature is unknown. Never resolve it by spelling.
        if (auto local=lambda_index_->lexical_type(call)) {
            const auto* type=local->callee(call);
            if (!type || (expected && type->callable_result()!=*expected)) return {};
            std::vector<const Type*> inputs;
            inputs.reserve(call.args.size());
            for (std::size_t i=0;i<call.args.size();++i)
                inputs.push_back(type->parameter_mode(i)==ParameterMode::Value?&type->elements[i]:nullptr);
            return inputs;
        }
        auto found=hint_callee(call,expected);
        if (found==signatures_.end()) return {};
        const auto& raw=found->second;
        if (raw.receiver || raw.owner_parameters || raw.constant || raw.missing) return {};
        const auto& sig=hint_signature(found->first,raw,call.span);
        if (!sig.constructor) {
            // Only the declared contract participates. Never run a body,
            // evaluate a sibling argument or specialize a function here.
            if (pending_result(sig.result) || (expected && (pending_result(*expected) || symbolic(*expected))) ||
                call.args.size()!=sig.parameters.size()) return {};
            consult(found->first,raw,!call.labels.empty());
            std::vector<InferenceSlot> slots(sig.type_parameters.size());
            bind_type_prefix(call,sig,slots);
            if (expected && !infer_type(sig.result,*expected,slots)) return {};
            std::vector<std::size_t> positions;
            if (!hint_positions(call,sig,positions)) return {};
            if (body && !slots.empty() &&
                !infer_body_arguments(call,sig,positions,slots,children,*body)) return {};
            std::vector<const Type*> inputs;
            inputs.reserve(call.args.size());
            for (std::size_t i=0;i<call.args.size();++i) {
                auto pos=positions.empty()?i:positions[i];
                inputs.push_back(storage.instantiate(sig.parameters[pos],slots,call.span));
            }
            return inputs;
        }
        if (!expected) return {};
        const auto& result=*expected;
        // Check the nominal owner and field access before projecting.
        // A checked constructor forwards fields only into the success payload.
        if (sig.fallible_constructor && (!result.is_result() || result.type_arguments.size()!=2 ||
            result.type_arguments[1]!=sig.result.type_arguments.at(1))) return {};
        const auto& owner=sig.fallible_constructor?result.type_arguments[0]:result;
        const auto& schema=sig.fallible_constructor?sig.result.type_arguments.at(0):sig.result;
        if (schema.kind!=owner.kind || schema.nominal!=owner.nominal ||
            (sig.variant && *sig.variant>=owner.elements.size())) return {};
        const auto& args=call.owner_specialization.empty()?call.specialization:call.owner_specialization;
        if (!args.empty() && args.values()!=owner.type_arguments) return {};
        std::vector<std::size_t> positions;
        if (!hint_positions(call,sig,positions)) return {};
        const auto& fields=sig.variant?owner.elements[*sig.variant].elements:owner.elements;
        std::vector<const Type*> types;
        for (auto pos:positions) {
            if (pos>=fields.size()) return {};
            types.push_back(&fields[pos]);
        }
        return types;
    }
    // Index unchanged parameters in aggregates and calls. Paths share
    // prefixes and belong to the declaration, including calls via aliases.
    struct ReturnedParameters {
        std::vector<ReturnedStep> steps;
        std::map<std::size_t,std::vector<std::size_t>> leaves;

        bool has_call{};
        template<class Normalize,class Reference>
        void index(const Expr& lambda,Normalize normalize,Reference reference) {
            if (lambda.args.size()!=1) return;
            std::map<std::string_view,std::size_t> names;
            for (std::size_t i=0;i<lambda.lambda_parameters.size();++i) {
                const auto& param=lambda.lambda_parameters[i];
                if (param.name!="_") names.emplace(param.name,i);
            }
            steps.push_back({&lambda.args.front(),0,0});
            for (std::size_t i=0;i<steps.size();++i) {
                const auto& value=*steps[i].value;
                if (value.kind==ExprKind::Name) {
                    if (auto it=names.find(value.name);it!=names.end()) {
                        steps[i].dependent=true;
                        steps[i].parameter=it->second;
                        if (!lambda.lambda_parameters[it->second].annotation) leaves[it->second].push_back(i);
                    } else reference(value);
                } else if (value.kind==ExprKind::Tuple || value.kind==ExprKind::Record ||
                           value.kind==ExprKind::List || value.kind==ExprKind::Array ||
                           value.kind==ExprKind::Call || value.kind==ExprKind::MemberCall) {
                    const bool member=value.kind==ExprKind::MemberCall;
                    if (member || value.kind==ExprKind::Call) {
                        auto* call=normalize(value,names);
                        if (!call) {
                            steps[i].dependent=true;
                            continue;
                        }
                        steps[i].value=call;
                        has_call=true;
                    }
                    for (std::size_t j=member;j<value.args.size();++j)
                        steps.push_back({&value.args[j],i,j-member});
                } else if (value.kind!=ExprKind::Literal && value.kind!=ExprKind::Cast &&
                           !integer_expression_shape(value) && !float_literal_shape(value)) {
                    // Opaque subexpressions may hide a parameter reference.
                    steps[i].dependent=true;
                }
            }
            // Mark dependent paths once. Independent siblings can then be
            // inspected without walking back into the parameter being solved.
            for (auto i=steps.size();i>1;--i)
                if (steps[i-1].dependent) steps[steps[i-1].parent].dependent=true;
        }
        // A whole call visits each shared prefix once. Borrow from the
        // result only during this traversal, before its substitution expires.
        template<class Accept>
        bool project_all(Resolver& resolver,const Type* result,Accept accept,const BodyHints* body=nullptr) const {
            bool matched=false;
            std::vector<const Type*> fields;
            ProjectionTypes storage;
            std::vector<const Type*> types(steps.size());
            types.front()=result;
            for (std::size_t i=1;i<steps.size();++i) {
                const auto& step=steps[i];
                auto* parent=types[step.parent];
                if (parent || (body && steps[step.parent].dependent)) {
                    const auto& value=*steps[step.parent].value;
                    if (value.kind==ExprKind::Call) {
                        // Siblings are contiguous and in source order.
                        if (!step.slot) fields=resolver.returned_inputs(value,parent,storage,&step,body);
                        if (step.slot<fields.size() && fields[step.slot]) {
                            matched=true;
                            types[i]=fields[step.slot];
                        }
                    } else if (parent) types[i]=aggregate_element(value,*parent,step.slot);
                }
            }
            for (const auto& [slot,positions]:leaves) {
                auto* first=types[positions.front()];
                if (first && std::all_of(positions.begin()+1,positions.end(),[&](auto index) {
                    return types[index] && *types[index]==*first;
                })) accept(slot,*first);
            }
            return matched;
        }
        // A nested consumer needs only the requested argument.
        const Type* project(Resolver& resolver,std::size_t slot,const Type* result,ProjectionTypes& storage) const {
            if (!result) return nullptr;
            const Type* agreed=nullptr;
            std::vector<std::size_t> path;
            for (auto leaf:leaves.at(slot)) {
                for (auto i=leaf;i;i=steps[i].parent) path.push_back(i);
                auto* type=result;
                while (!path.empty()) {
                    const auto& step=steps[path.back()];
                    path.pop_back();
                    const auto& value=*steps[step.parent].value;
                    if (value.kind==ExprKind::Call) {
                        auto fields=resolver.returned_inputs(value,type,storage);
                        if (step.slot>=fields.size()) return nullptr;
                        type=fields[step.slot];
                    } else type=aggregate_element(value,*type,step.slot);
                    if (!type) return nullptr;
                }
                if (agreed && *agreed!=*type) return nullptr;
                agreed=type;
            }
            return agreed;
        }
    };
    // A passing site shares its lexical environment between all callbacks.
    // An argument name introduced after the lambda must not be read from
    // the resolver's (earlier) environment.
    struct HintNode {
        const Expr* expression{};
        HintNode* parent{};
        bool contains_callback{};
        const ReturnedParameters* returned{};
        bool returns(std::size_t slot) const {
            return returned && returned->leaves.contains(slot);
        }
        const Type* peer_item{};
        std::size_t parent_slot{},callee_depth{};
        const Type* expected{};
        struct Argument {
            const Expr* value;
            std::size_t depth;
            const Expr* source;
            std::size_t source_depth;
            const Type* annotation;
        };
        std::vector<Argument> args;
    };
    struct CallbackSite {
        const HintNode* source;
        std::optional<std::size_t> position; // absent for a whole call result
        std::size_t depth;
    };
    struct LambdaUses {
        std::vector<LambdaArgument> direct;
        std::vector<std::pair<std::size_t,const Expr*>> producers;
        std::vector<CallbackSite> passed,forwarded;
        ReturnedParameters returned;
        std::optional<Type> result_hint;
        struct Context {
            const Type* type;
            const Expr* root;
            std::size_t depth;
        };
        std::vector<Context> contextual;
    };
    using LambdaCalls=std::map<const Stmt*,LambdaUses>;
    // Each binding has a position on the active lexical path. Positions
    // are comparable across nested blocks, including siblings after unwind.
    struct LambdaIndex {
        // Copies of an immutable function share its use list. Keep the
        // original depth for inference and the actual binding for lookup.
        struct Origin {
            const Expr* lambda{};
            LambdaUses* uses{};
            std::size_t depth{};
        };
        struct Binding {
            const Stmt* declaration{};
            std::size_t depth{},source_depth{};
            const MatchPattern* capture{};
            Origin origin{};
        };
        struct Assignment {
            const Stmt* statement;
            Binding target;
        };
        std::map<const Expr*,Assignment> assignments;
        LambdaCalls calls;
        const Type* local_result(const Stmt* decl) const {
            auto it=calls.find(decl);
            return it!=calls.end() && it->second.result_hint?&*it->second.result_hint:nullptr;
        }
        // A val can have many uses. Keep their paths separate from AST
        // parent edges. Plain aliases share one set of consumers.
        struct ResultUses {
            std::size_t order{};
            LambdaUses consumers;
        };
        std::map<const HintNode*,ResultUses> results;
        std::map<const Stmt*,const HintNode*> aliases;
        LambdaUses* consumers(const Binding& local) {
            if (local.capture) return nullptr;
            auto it=aliases.find(local.declaration);
            return it==aliases.end()?nullptr:&results.at(it->second).consumers;
        }
        // Nested producers need the same lexical snapshot as the consumer.
        // Map nodes keep passing-site pointers stable while indexing the block.
        std::map<const Expr*,HintNode> producers;
        std::vector<HintNode*> sites;
        std::deque<Type> peer_items;
        std::map<std::string_view,std::vector<Binding>> bindings;
        std::vector<std::string_view> path;
        std::vector<std::pair<const Expr*,const Expr*>> pending;

        Binding lookup(std::string_view name) const {
            auto it=bindings.find(name);
            return it==bindings.end()?Binding{}:it->second.back();
        }
        void bind(std::string_view name,const Stmt* declaration,std::size_t source_depth=0,
                  const MatchPattern* capture=nullptr,Origin origin={nullptr,nullptr,0}) {
            if (name.empty() || name=="_") return;
            path.push_back(name);
            bindings[name].push_back({declaration,path.size(),source_depth,capture,origin});
        }
        void restore(std::size_t depth) {
            while (path.size()>depth) {
                auto it=bindings.find(path.back());
                it->second.pop_back();
                if (it->second.empty()) bindings.erase(it);
                path.pop_back();
            }
        }
        // Each leaf has a distinct name within its declaration. Store
        // projected types in stable nodes shared by calls and captures.
        using Fields=std::map<std::string,std::optional<Type>,std::less<>>;
        std::map<const Stmt*,Fields> fields;
        void pattern(const BindingPattern& p,const Stmt* decl=nullptr,const Type* type=nullptr) {
            bind(p.name,decl);
            if (decl && !p.name.empty() && p.name!="_") {
                auto& field=fields[decl][p.name];
                if (type) field=*type;
            }
            if (p.elements.empty()) return;
            if (p.constructor.empty()) {
                bool tuple=type && type->is_tuple() && type->elements.size()==p.elements.size();
                for (std::size_t i=0;i<p.elements.size();++i)
                    pattern(p.elements[i],decl,tuple?&type->elements[i]:nullptr);
                return;
            }
            // Only project visible fields of the actual constructor. Even
            // without a hint each leaf shadows its previous lexical binding.
            auto root=p.constructor.substr(0,p.constructor.find('.'));
            bool known=type && type->kind==TypeKind::Struct &&
                       (p.labels.empty() || (p.labels.size()==p.elements.size() &&
                                             p.label_spans.size()==p.elements.size())) &&
                       type->fields.size()==type->elements.size() &&
                       !lookup(root).depth && !resolver.bindings_.contains(root) &&
                       resolver.visible_name(p.constructor,p.span)==type->nominal;
            for (std::size_t i=0;i<p.elements.size();++i) {
                const Type* field=nullptr;
                if (known) {
                    auto index=i;
                    if (i<p.labels.size() && !p.labels[i].empty())
                        index=field_position(type->fields,p.labels[i]);
                    if (index<type->fields.size()) {
                        resolver.binding_access(p,*type,i,index);
                        field=&type->elements[index];
                    }
                }
                pattern(p.elements[i],decl,field);
            }
        }
        void captures(const MatchPattern& p) {
            if (p.kind==PatternKind::Capture || p.kind==PatternKind::Sequence) bind(p.name,nullptr);
            for (const auto& child:p.children) captures(child);
        }
        void arm_bindings(const Stmt& stmt,const MatchPattern& p) {
            // A whole subject or a single positional payload has a direct
            // source type. More complex patterns still shadow outer names.
            if (stmt.expressions.size()==1) {
                const auto& subject=stmt.expressions.front();
                auto depth=subject.kind==ExprKind::Name?lookup(subject.name).depth:0;
                if (p.kind==PatternKind::Capture) {
                    bind(p.name,&stmt,depth,&p);
                    return;
                }
                if (p.kind==PatternKind::Constructor && p.children.size()==1 &&
                    p.children.front().kind==PatternKind::Capture && !p.rest &&
                    (p.labels.empty() || (p.labels.size()==1 && p.labels.front().empty()))) {
                    bind(p.children.front().name,&stmt,depth,&p);
                    return;
                }
            }
            captures(p);
        }
        // A later range may bind its endpoints to names that were not yet
        // visible at the declaration. Never substitute an outer namesake.
        std::size_t source_depth(const Expr& expression) const {
            const auto& source=hint_stage(expression);
            auto depth=lookup(std::string_view(source.name).substr(0,source.name.find('.'))).depth;
            if (source.kind==ExprKind::Call && source.name=="range") {
                for (std::size_t i=0;i<source.args.size();++i) {
                    const auto& arg=hint_argument(expression,i);
                    if (arg.kind==ExprKind::Name) depth=std::max(depth,lookup(arg.name).depth);
                }
            }
            return depth;
        }
        static bool aggregate(ExprKind kind) {
            return kind==ExprKind::Tuple || kind==ExprKind::Record ||
                   kind==ExprKind::List || kind==ExprKind::Array;
        }
        // The parser represents m.Enum.Tag(...) and m.Type.try_create(...) as member calls. Keep
        // just the call header for argument ordering and diagnostics. All
        // value evidence still comes from the original expressions.
        std::map<const Expr*,Expr> module_constructors;
        template<class Shadowed>
        const Expr* module_constructor(const Expr& input,Shadowed shadowed) {
            if (input.args.empty()) return nullptr;
            const auto& base=input.args.front();
            auto path=resolver.namespace_path(base);
            if (!path || !path->first_member || shadowed(path->name.substr(0,path->name.find('.'))))
                return nullptr;
            auto spelling=path->name+"."+input.name;
            auto key=resolver.visible_name(spelling,*path->first_member);
            auto it=resolver.signatures_.find(key);
            if (it==resolver.signatures_.end() || (!it->second.variant && !it->second.fallible_constructor)) return nullptr;
            Expr header{ExprKind::Call,{},std::move(spelling),{},input.span};
            header.module_member_begin=path->first_member->begin;
            header.specialization=input.specialization;
            header.owner_specialization=base.specialization;
            if (!input.labels.empty()) header.labels.assign(input.labels.begin()+1,input.labels.end());
            if (!input.label_spans.empty()) header.label_spans.assign(input.label_spans.begin()+1,input.label_spans.end());
            for (std::size_t i=1;i<input.args.size();++i)
                header.args.push_back({input.args[i].kind,{},{},{},input.args[i].span});
            return &module_constructors.emplace(&input,std::move(header)).first->second;
        }
        void callbacks(const Expr& input,const Expr* pipe) {
            if (calls.empty()) return;
            const bool member=input.kind==ExprKind::MemberCall;
            const auto* header=member?module_constructor(input,[&](const auto& root) {
                return lookup(root).depth;
            }):&input;
            if (!header) return;
            const auto& call=*header;
            const bool literal=aggregate(call.kind);
            auto root=std::string_view(call.name).substr(0,call.name.find('.'));
            auto target=literal?Binding{}:lookup(root);
            auto argument=[&](const Expr& arg){return arg.kind==ExprKind::PipeInput?pipe:&arg;};
            auto& source=producers[&input];
            source.expression=&call;
            if (literal && call.target) source.expected=&*call.target;
            source.callee_depth=target.depth;
            // Only calls need sibling type snapshots. A large literal
            // needs just a parent link for each relevant child.
            if (!literal) source.args.reserve(call.args.size());
            for (std::size_t i=0;i<call.args.size();++i) {
                auto* arg=argument(input.args[i+member]);
                if (!arg) return;
                // Link only actual argument expressions. Following a name
                // back to its initializer would cross a statement boundary.
                const auto& child=hint_stage(*arg);
                if (child.kind==ExprKind::Call || child.kind==ExprKind::MemberCall || aggregate(child.kind)) {
                    auto& nested=producers[&child];
                    nested.parent=&source;
                    nested.parent_slot=i;
                }
                auto local=arg->kind==ExprKind::Name?lookup(arg->name):Binding{};
                auto* decl=local.declaration;
                if (auto origin=local.origin;origin.uses && target.depth<origin.depth) {
                    origin.uses->passed.push_back({&source,i,origin.depth});
                    sites.push_back(&source);
                }
                if (auto* uses=consumers(local)) {
                    uses->passed.push_back({&source,i,0});
                    sites.push_back(&source);
                }
                if (literal) continue;
                auto* type=decl && !local.capture?binding_hint(*decl,arg->name):nullptr;
                const Expr* init=arg;
                if (decl && !decl->pattern && !local.capture && (decl->kind==StmtKind::Val || decl->kind==StmtKind::Var) &&
                    decl->expressions.size()==1) init=&decl->expressions.front();
                source.args.push_back({arg,local.depth,init,init==arg?source_depth(*arg):local.source_depth,type});
            }
        }
        // A later initializer must use its own bindings even if a use
        // occurs in another arm or after the callee has been shadowed.
        std::map<const Expr*,const Stmt*> references;
        // Deferred argument queries can run after additional locals have
        // been bound. Remember the original local ID, never a vector address.
        std::map<const Expr*,LocalId> outer_locals;
        std::map<std::pair<const Stmt*,std::string>,LocalId> checked;
        std::map<const Stmt*,Expression> prepared;
        std::map<const Stmt*,CaptureSlots> pending_captures;
        mutable std::map<const Stmt*,std::optional<Type>> initializers;
        void remember(const Stmt& declaration,const Statement& typed) {
            auto record=[&](LocalId local) {
                checked.emplace(std::make_pair(&declaration,resolver.output_.locals[local].name),local);
            };
            if (typed.local) record(*typed.local);
            if (typed.pattern) {
                std::vector<const ResolvedPattern*> scan{&*typed.pattern};
                while (!scan.empty()) {
                    auto* item=scan.back();
                    scan.pop_back();
                    if (item->local) record(*item->local);
                    for (const auto& child:item->elements) scan.push_back(&child);
                }
            }
            // An initializer examined during indexing (including a failed
            // lookup) may now have a concrete local signature to use.
            initializers.clear();
        }
        void reference(const Expr& value) {
            auto name=value.name.substr(0,value.name.find('.'));
            auto local=lookup(name);
            if (local.depth) references.emplace(&value,local.capture?nullptr:local.declaration);
            else if (auto it=resolver.bindings_.find(name);it!=resolver.bindings_.end() && !it->second.empty()) {
                if (name==value.name) outer_locals.emplace(&value,it->second.back());
                else references.emplace(&value,nullptr);
            }
        }
        void expression(const Expr& root) {
            pending.emplace_back(&root,nullptr);
            while (!pending.empty()) {
                auto [e,pipe]=pending.back();pending.pop_back();
                if (e->kind==ExprKind::Lambda || e->kind==ExprKind::TaskScope) continue;
                if (e->kind==ExprKind::Pipe && e->args.size()==2) {
                    pending.emplace_back(&e->args[1],&e->args[0]);
                    pending.emplace_back(&e->args[0],nullptr);
                    continue;
                }
                for (auto it=e->args.rbegin();it!=e->args.rend();++it)
                    pending.emplace_back(&*it,e->kind==ExprKind::Propagate?pipe:nullptr);
                if (e->kind==ExprKind::Name || e->kind==ExprKind::Call) reference(*e);
                if (e->kind==ExprKind::Call || e->kind==ExprKind::MemberCall || aggregate(e->kind)) callbacks(*e,pipe);
                if (e->kind!=ExprKind::Call) continue;
                auto callee=lookup(e->name).origin;
                if (!callee.uses) continue;
                const auto& params=callee.lambda->lambda_parameters;
                if (params.size()!=e->args.size()) continue;
                if (!callee.uses->returned.leaves.empty() || callee.uses->returned.has_call) {
                    auto& node=producers.at(e);
                    node.returned=&callee.uses->returned;
                    callee.uses->forwarded.push_back({&node,std::nullopt,callee.depth});
                    sites.push_back(&node);
                }
                for (std::size_t i=0;i<params.size();++i) {
                    if (params[i].annotation) continue;
                    auto* arg=e->args[i].kind==ExprKind::PipeInput?pipe:&e->args[i];
                    if (!arg) continue;
                    Binding later;
                    if (arg->kind==ExprKind::Name) {
                        auto local=lookup(arg->name);
                        if (!local.depth || (local.declaration && !local.capture && declares_in_block(*local.declaration)))
                            callee.uses->producers.emplace_back(i,arg);
                        if (local.depth>=callee.depth) {
                            if (!local.declaration) continue;
                            if (local.source_depth>=callee.depth) continue;
                            later=local;
                        }
                    } else if (hint_stage(*arg).kind==ExprKind::Call || hint_stage(*arg).kind==ExprKind::MemberCall ||
                               arg->kind==ExprKind::Field || aggregate(arg->kind)) {
                        callee.uses->producers.emplace_back(i,arg);
                    }
                    callee.uses->direct.push_back({i,arg,later.declaration,later.capture});
                }
            }
            if (!sites.empty()) collection_peers();
        }
        // A peer can fill a hole, but cannot override explicit context or
        // a type supplied by the callback's own arguments.
        struct Peers {
            std::optional<Type> type;
            bool conflict{};
            void add(Type value) {
                if (symbolic(value) || pending_result(value)) return;
                if (!type) type=std::move(value);
                else if (*type!=value) conflict=true;
            }
        };
        Resolver& resolver;
        explicit LambdaIndex(Resolver& owner):resolver(owner) {}
        std::map<const Stmt*,Peers> groups;
        std::map<const Stmt*,std::optional<Type>> subjects;
        std::map<const Expr*,const Peers*> peers;
        // The expression stored on a match is its subject. Only the
        // annotation or the independently known arm results describe the
        // new binding, and only after all arm scopes have been restored.
        const Type* binding_hint(const Stmt& decl,std::string_view name={}) const {
            if (decl.pattern && !name.empty()) {
                auto it=fields.find(&decl);
                if (it==fields.end()) return nullptr;
                auto field=it->second.find(name);
                if (field==it->second.end() || !field->second) return nullptr;
                return &*field->second;
            }
            if (decl.annotation) return &*decl.annotation;
            if (decl.kind!=StmtKind::Match) return nullptr;
            auto it=groups.find(&decl);
            if (it==groups.end() || it->second.conflict || !it->second.type) return nullptr;
            return &*it->second.type;
        }
        const Type* peer(const Expr* root) const {
            auto it=peers.find(root);
            if (it==peers.end() || it->second->conflict || !it->second->type) return nullptr;
            return &*it->second->type;
        }
        // An empty binding means a shadowing declaration without usable
        // evidence. Only a missing entry permits a global lookup.
        struct LexicalType {
            const Type* type{};
            const Stmt* pending{};
            const Type* callee(const Expr& call) const {
                if (!type || !type->is_callable() || type->parameter_count()!=call.args.size() ||
                    !call.specialization.empty() || !call.owner_specialization.empty()) return nullptr;
                return type;
            }
        };
        std::map<const Expr*,const Type*> parameter_calls;
        std::optional<LexicalType> lexical_type(const Expr& value) const {
            auto local=[&](LocalId id) -> LexicalType {
                if (resolver.aliases_.contains(id)) return {};
                return {&resolver.output_.locals[id].type};
            };
            if (auto it=parameter_calls.find(&value);it!=parameter_calls.end()) return LexicalType{it->second};
            if (auto it=outer_locals.find(&value);it!=outer_locals.end()) return local(it->second);
            auto ref=references.find(&value);
            if (ref==references.end()) return {};
            auto* decl=ref->second;
            if (!decl || (!decl->pattern && decl->name!=value.name) || !declares_in_block(*decl))
                return LexicalType{};
            if (auto it=checked.find({decl,value.name});it!=checked.end()) return local(it->second);
            if (auto* type=binding_hint(*decl,value.name)) return LexicalType{type};
            if (decl->pattern || decl->kind==StmtKind::Match || decl->expressions.size()!=1) return LexicalType{};
            if (auto it=prepared.find(decl);it!=prepared.end()) return LexicalType{&it->second.type};
            return LexicalType{nullptr,decl};
        }
        // Suspend the parent at the exact argument being queried. The
        // expression depth need not consume the compiler's native stack.
        struct EvidenceFrame {
            const Expr& value;
            std::optional<Type>* cache{};
            const Signature* signature{};
            std::string name;
            std::vector<std::size_t> positions;
            std::vector<InferenceSlot> slots;
            const Type* pattern{};
            std::size_t next{},nodes{};
            bool defaults{};
            std::vector<Type> fields;
            explicit EvidenceFrame(const Expr& expr):value(expr) {}
        };
        const Expr* advance(EvidenceFrame& frame,std::optional<Type>& result,
                            std::vector<const Stmt*>* waiting) const {
            const auto& value=frame.value;
            auto done=[&](std::optional<Type> type={}) -> const Expr* {
                result=std::move(type);
                return nullptr;
            };
            const auto& stage=hint_stage(value);
            auto member=stage.kind==ExprKind::MemberCall?module_constructors.find(&stage):module_constructors.end();
            const auto& call=member==module_constructors.end()?stage:member->second;
            // A cached initializer always describes the binding itself.
            // Project the result only at a call, including a pipeline stage.
            auto use=[&](const Type& type) -> const Expr* {
                if (call.kind!=ExprKind::Call) return done(type);
                if (!type.is_callable() || type.parameter_count()!=call.args.size() ||
                    !call.specialization.empty() || !call.owner_specialization.empty()) return done();
                return done(type.callable_result());
            };
            if (frame.cache) {
                *frame.cache=std::move(result);
                return *frame.cache?use(**frame.cache):done();
            }
            if (!frame.signature && !frame.next) {
                if (value.kind==ExprKind::Name || call.kind==ExprKind::Call) {
                    if (auto local=lexical_type(call)) {
                        if (local->type) return use(*local->type);
                        auto* decl=local->pending;
                        if (!decl) return done();
                        if (decl->expressions.front().kind==ExprKind::Lambda) {
                            if (waiting && (call.kind==ExprKind::Name ||
                                decl->expressions.front().lambda_parameters.size()==call.args.size()))
                                waiting->push_back(decl);
                            return done();
                        }
                        // The empty entry also breaks any cyclic dependency.
                        auto [it,inserted]=initializers.try_emplace(decl);
                        if (!inserted) return it->second?use(*it->second):done();
                        frame.cache=&it->second;
                        return &decl->expressions.front();
                    }
                }
                if (auto* type=resolver.lambda_local_type(value)) return done(*type);
                if (integer_expression_shape(value)) return done(Type::big_integer());
                if (float_literal_shape(value)) return done(Type::floating(64));
                if (value.kind==ExprKind::Name || value.kind==ExprKind::Field) {
                    // A nullary variant is a value. Never treat a payload
                    // constructor reference or a local field as that value.
                    const Expr* root=&value;
                    while (root->kind==ExprKind::Field && root->args.size()==1) root=&root->args.front();
                    if (root->kind!=ExprKind::Name || references.contains(root) || outer_locals.contains(root) ||
                        resolver.bindings_.contains(root->name) ||
                        resolver.signatures_.contains(constant_key(root->name))) return done();
                    Expr bare{ExprKind::Call,{},value.name,{},value.span};
                    bare.specialization=value.specialization;
                    if (value.kind==ExprKind::Field) {
                        if (auto path=resolver.namespace_path(value,true)) bare.name=std::move(path->name);
                        else if (root==&value.args.front()) bare.name=root->name+"."+value.name;
                        else return done();
                        if (bare.specialization.empty()) bare.specialization=value.args.front().specialization;
                    }
                    auto it=resolver.hint_callee(bare,nullptr);
                    if (it==resolver.signatures_.end() || !it->second.variant) return done();
                    resolver.consult(it->first,it->second,false);
                    const auto& sig=resolver.hint_signature(it->first,it->second,value.span);
                    if (!sig.parameters.empty() || sig.type_parameters.size()!=bare.specialization.size()) return done();
                    if (bare.specialization.empty()) return done(sig.result);
                    return done(instantiate(sig.result,bare.specialization.values(),resolver.limits_,value.span));
                }
                if (call.kind==ExprKind::Call) {
                    auto it=resolver.hint_callee(call,nullptr);
                    if (it==resolver.signatures_.end()) return done();
                    frame.name=it->first;
                    const auto& raw=it->second;
                    if (raw.receiver || raw.constant) return done();
                    resolver.consult(frame.name,raw,!call.labels.empty());
                    const auto& sig=resolver.hint_signature(frame.name,raw,call.span);
                    if (!symbolic(sig.result)) return done(sig.result);
                    if (sig.owner_parameters || pending_result(sig.result)) return done();
                    if (!resolver.hint_positions(call,sig,frame.positions)) return done();
                    frame.signature=&sig;
                    frame.slots.resize(sig.type_parameters.size());
                    resolver.bind_type_prefix(call,sig,frame.slots);
                } else {
                    if (!aggregate(value.kind)) return done();
                    if (value.target) return done(*value.target);
                }
            }
            if (frame.signature) {
                const auto& sig=*frame.signature;
                if (frame.pattern && result && !symbolic(*result) &&
                    !infer_type(*frame.pattern,*result,frame.slots)) return done();
                // Only the producer's own arguments can bind its slots.
                // Numeric literals follow typed inputs.
                for (;;) {
                    while (frame.next<call.args.size()) {
                        auto i=frame.next++;
                        const auto& pattern=sig.parameters[frame.positions.empty()?i:frame.positions[i]];
                        if (!symbolic(pattern)) continue;
                        const auto& arg=hint_argument(value,i+(member!=module_constructors.end()));
                        if (frame.defaults!=(integer_expression_shape(arg) || float_literal_shape(arg) ||
                            (aggregate(arg.kind) && numeric_context(arg)))) continue;
                        std::size_t nodes=0;
                        if (!symbolic(substitute(pattern,frame.slots,1,nodes,call.span))) continue;
                        frame.pattern=&pattern;
                        return &arg;
                    }
                    if (frame.defaults) break;
                    frame.defaults=true;
                    frame.next=0;
                }
                auto hint=resolver.finish_hint(call,sig,frame.name,sig.result,frame.slots,false);
                if (symbolic(hint) || pending_result(hint)) return done();
                return done(std::move(hint));
            }
            const bool sequence=value.kind==ExprKind::List || value.kind==ExprKind::Array;
            if (frame.next) {
                if (!result) return done();
                if (sequence && !frame.fields.empty()) {
                    if (frame.fields.front()!=*result) return done();
                } else {
                    measure_type(*result,2,frame.nodes,value.span);
                    check_substitution_size(frame.nodes,value.span);
                    frame.fields.push_back(std::move(*result));
                }
            }
            if (frame.next<value.args.size()) return &value.args[frame.next++];
            if (sequence) {
                if (frame.fields.empty() || value.args.size()>UINT32_MAX) return done();
                auto& item=frame.fields.front();
                return done(value.kind==ExprKind::List?Type::list(std::move(item)):
                    Type::array(std::move(item),static_cast<std::uint32_t>(value.args.size())));
            }
            if (value.kind==ExprKind::Tuple) return done(Type::tuple(std::move(frame.fields)));
            if (value.labels.size()!=frame.fields.size()) return done();
            return done(Type::record(value.labels,std::move(frame.fields)));
        }
        std::optional<Type> evidence(const Expr& value,std::vector<const Stmt*>* waiting=nullptr) const {
            std::vector<EvidenceFrame> stack;
            stack.emplace_back(value);
            std::optional<Type> result;
            while (!stack.empty()) {
                if (auto* child=advance(stack.back(),result,waiting)) {
                    result.reset();
                    stack.emplace_back(*child);
                } else stack.pop_back();
            }
            return result;
        }
        void collection_peers() {
            // Pipe edges are complete only after visiting the whole expression.
            // Mark shared paths once, even if every element uses a callback.
            std::vector<HintNode*> sequences;
            for (auto* site:sites) {
                for (auto* node=site;node && !node->contains_callback;node=node->parent) {
                    node->contains_callback=true;
                    const auto& value=*node->expression;
                    if ((value.kind==ExprKind::List || value.kind==ExprKind::Array) &&
                        !value.target && value.args.size()>1) sequences.push_back(node);
                }
            }
            sites.clear();
            for (auto* node:sequences) {
                Peers items;
                for (const auto& item:node->expression->args) {
                    // A subtree awaiting a callback input cannot also be its
                    // independent source. This keeps nested scans disjoint.
                    const auto& child=hint_stage(item);
                    if (aggregate(child.kind) && !child.target) {
                        auto found=producers.find(&child);
                        if (found!=producers.end() && found->second.contains_callback) continue;
                    }
                    if (auto type=evidence(item)) items.add(std::move(*type));
                    if (items.conflict) break;
                }
                if (!items.conflict && items.type)
                    node->peer_item=&peer_items.emplace_back(std::move(*items.type));
            }
        }
        struct Context {
            const Type* type{};
            std::optional<Assignment> write;
            Peers* peers{};
        };
        const Type boolean=Type::boolean();
        Context expected(const Stmt& stmt,const Type* result,const Context* tail) const {
            const bool match=stmt.kind==StmtKind::Match;
            if (tail && (stmt.kind==StmtKind::Evaluate || (match && stmt.match_mode==MatchMode::Statement)))
                return *tail;
            if (stmt.kind==StmtKind::Return || (match && stmt.match_mode==MatchMode::Return))
                return {result,{}};
            if (stmt.kind==StmtKind::Assert || (match && stmt.match_mode==MatchMode::Assert))
                return {&boolean,{}};
            if (stmt.kind==StmtKind::Val || stmt.kind==StmtKind::Var ||
                (match && (stmt.match_mode==MatchMode::Val || stmt.match_mode==MatchMode::Var)))
                return {stmt.annotation?&*stmt.annotation:nullptr,{}};
            auto kind=match && stmt.match_mode==MatchMode::Assign?stmt.match_assignment:stmt.kind;
            if (expects_target_type(kind,compound_operation(kind)))
                return {nullptr,Assignment{&stmt,lookup(stmt.name)}};
            return {};
        }
        void block(std::span<const Stmt> body,const Type* result,const Context* tail=nullptr) {
            auto base=path.size();
            for (const auto& stmt:body) {
                for (const auto& step:stmt.target_path) if (step.index) expression(*step.index);
                for (const auto& e:stmt.expressions) expression(e);
                // Resolve the destination before case captures or locals
                // can shadow it. Never apply the result to the match subject.
                auto* last=&stmt==&body.back()?tail:nullptr;
                auto context=expected(stmt,result,last);
                if (stmt.kind==StmtKind::Match && !stmt.annotation &&
                    (stmt.match_mode==MatchMode::Val || stmt.match_mode==MatchMode::Var))
                    context.peers=&groups[&stmt];
                if (context.peers && stmt.kind==StmtKind::Evaluate && stmt.expressions.size()==1) {
                    const auto& root=stmt.expressions.front();
                    auto* stage=&hint_stage(root);
                    peers.emplace(stage,context.peers);
                    if (auto type=evidence(root)) context.peers->add(std::move(*type));
                    if (root.kind==ExprKind::Name) {
                        auto local=lookup(root.name);
                        if (auto origin=local.origin;origin.uses)
                            origin.uses->contextual.push_back({nullptr,stage,origin.depth});
                        // A subject contributes only when a branch returns
                        // its capture. Resolve it once across all arms.
                        if (local.capture) {
                            auto [it,inserted]=subjects.try_emplace(local.declaration);
                            if (inserted) it->second=evidence(local.declaration->expressions.front());
                            if (it->second) {
                                auto* type=resolver.lambda_capture_type(&*it->second,*local.capture);
                                if (type) context.peers->add(*type);
                            }
                        }
                    }
                }
                if (stmt.kind!=StmtKind::Match && (context.type || context.write) &&
                    stmt.expressions.size()==1 && !calls.empty()) {
                    const auto& root=stmt.expressions.front();
                    const auto* stage=&hint_stage(root);
                    if (context.write) assignments.emplace(stage,*context.write);
                    if (root.kind==ExprKind::Name && (context.write || context.type->is_callable())) {
                        if (auto origin=lookup(root.name).origin;origin.uses)
                            origin.uses->contextual.push_back({context.type,stage,origin.depth});
                    } else if (context.type) {
                        if (auto it=producers.find(stage);it!=producers.end() && !it->second.expected)
                            it->second.expected=context.type;
                    }
                }
                if (stmt.kind!=StmtKind::Match && stmt.expressions.size()==1 && !calls.empty()) {
                    const auto& root=stmt.expressions.front();
                    const auto* stage=&hint_stage(root);
                    if (root.kind==ExprKind::Name && (context.type || context.write || context.peers))
                        if (auto* uses=consumers(lookup(root.name)))
                            uses->contextual.push_back({context.type,stage,0});
                    if (stmt.kind==StmtKind::Val && !stmt.pattern && !stmt.annotation) {
                        auto it=producers.find(stage);
                        if (it!=producers.end() && it->second.contains_callback) {
                            results[&it->second].order=results.size();
                            aliases.emplace(&stmt,&it->second);
                        } else if (root.kind==ExprKind::Name) {
                            auto local=lookup(root.name);
                            if (consumers(local)) aliases.emplace(&stmt,aliases.at(local.declaration));
                        }
                    }
                }
                if (!stmt.body.empty()) {
                    auto outer=path.size();
                    if (stmt.kind==StmtKind::For && stmt.pattern && !stmt.pattern->name.empty() &&
                        stmt.expressions.size()==1) {
                        // Resolve the source before binding the item (for x in x).
                        const auto& source=stmt.expressions.front();
                        bind(stmt.pattern->name,&stmt,source_depth(source));
                    } else if (stmt.kind==StmtKind::For || stmt.kind==StmtKind::Scope) {
                        if (stmt.pattern) pattern(*stmt.pattern);
                        else bind(stmt.name,nullptr);
                    }
                    const bool with_value=stmt.kind==StmtKind::Scope && (stmt.pattern || !stmt.name.empty());
                    block(stmt.body,stmt.kind==StmtKind::LocalBlock && stmt.annotation?&*stmt.annotation:result,
                          with_value?last:nullptr);
                    restore(outer);
                }
                if (!stmt.alternate.empty()) block(stmt.alternate,result);
                for (const auto& arm:stmt.cases) {
                    auto outer=path.size();
                    arm_bindings(stmt,arm.pattern);
                    if (arm.guard) expression(*arm.guard);
                    block(arm.body,result,&context);
                    restore(outer);
                }
                if (!declares_in_block(stmt)) continue;
                if (stmt.pattern) {
                    // Resolve the whole initializer before binding any leaf.
                    const Type* type=binding_hint(stmt);
                    std::optional<Type> inferred;
                    if (!type && stmt.kind!=StmtKind::Match && stmt.expressions.size()==1) {
                        inferred=evidence(stmt.expressions.front());
                        if (inferred) type=&*inferred;
                    }
                    pattern(*stmt.pattern,&stmt,type);
                } else {
                    auto depth=stmt.kind!=StmtKind::Match && !stmt.annotation && stmt.expressions.size()==1?
                        source_depth(stmt.expressions.front()):0;
                    Origin origin;
                    if (needs_lambda_inputs(stmt)) {
                        origin={&stmt.expressions.front(),&calls[&stmt],path.size()+1};
                        origin.uses->returned.index(*origin.lambda,[&](const Expr& call,const auto& names) -> const Expr* {
                            auto shadowed=[&](const std::string& root) {
                                return names.contains(root) || lookup(root).depth || resolver.bindings_.contains(root) ||
                                       resolver.signatures_.contains(constant_key(root));
                            };
                            if (call.kind==ExprKind::MemberCall) return module_constructor(call,shadowed);
                            if (auto param=names.find(call.name);param!=names.end()) {
                                const auto& type=origin.lambda->lambda_parameters[param->second].annotation;
                                if (!type) return nullptr;
                                parameter_calls.emplace(&call,&*type);
                                return &call;
                            }
                            if (shadowed(call.name.substr(0,call.name.find('.')))) {
                                if (call.name.find('.')!=std::string::npos) return nullptr;
                                reference(call);
                                if (!references.contains(&call) && !outer_locals.contains(&call)) return nullptr;
                            }
                            return &call;
                        },[&](const Expr& value){reference(value);});
                    } else if (stmt.kind==StmtKind::Val && !stmt.annotation && stmt.expressions.size()==1 &&
                             stmt.expressions.front().kind==ExprKind::Name)
                        origin=lookup(stmt.expressions.front().name).origin;
                    bind(stmt.name,&stmt,depth,nullptr,origin);
                }
            }
            restore(base);
        }
    };
    LambdaIndex* lambda_index_{};
    const Type* lambda_local_type(const Expr& arg) const {
        if (arg.kind==ExprKind::Cast && arg.target) return &*arg.target;
        if (arg.kind==ExprKind::Literal && arg.literal) return &arg.literal->type;
        if (arg.kind!=ExprKind::Name) return nullptr;
        auto found=bindings_.find(arg.name);
        return found==bindings_.end() || found->second.empty()?nullptr:&output_.locals[found->second.back()].type;
    }
    // Only use intrinsic iteration shapes whose inputs are visible at the
    // lambda declaration. The normal for resolver checks the actual protocol.
    std::optional<Type> lambda_item_type(const Expr& input) {
        const auto& source=hint_stage(input);
        if (const auto* type=lambda_local_type(source)) {
            if (type->is_collection() || type->is_blob()) return type->sequence_element();
            if (type->nominal=="Range" && type->type_arguments.size()==2) return type->type_arguments[0];
        }
        if ((source.kind==ExprKind::List || source.kind==ExprKind::Array) && !source.target &&
            !source.args.empty()) {
            // Signs are separate syntax nodes. Keep homogeneous numeric
            // literal lists usable as hints without evaluating expressions.
            if (std::all_of(source.args.begin(),source.args.end(),integer_literal_shape))
                return Type::big_integer();
            if (std::all_of(source.args.begin(),source.args.end(),[](const Expr& item) {
                    return float_literal_shape(item,false);
                })) return Type::floating(64);
            if (source.args.front().kind!=ExprKind::Literal || !source.args.front().literal) return {};
            const auto& type=source.args.front().literal->type;
            if (std::all_of(source.args.begin(),source.args.end(),[&](const Expr& item) {
                    return item.kind==ExprKind::Literal && item.literal && item.literal->type==type;
                })) return type;
        }
        if (source.kind!=ExprKind::Call || source.name!="range" || bindings_.contains(source.name) ||
            visible_callee(source)!="range" || source.args.empty() || source.args.size()>3) return {};
        auto it=signatures_.find("range");
        if (it==signatures_.end() || it->second.type_parameters.size()!=2 || it->second.result.nominal!="Range") return {};
        if (!source.specialization.empty()) return source.specialization.front();
        const Type* endpoint=nullptr;
        for (std::size_t i=0;i<source.args.size();++i) {
            bool named=i<source.labels.size() && !source.labels[i].empty();
            if (named?source.labels[i]=="step":i==2) continue;
            const auto& arg=hint_argument(input,i);
            if (integer_expression_shape(arg)) continue;
            auto* t=lambda_local_type(arg);
            if (!t || !t->is_integer()) return {};
            endpoint=t;
        }
        return endpoint?*endpoint:Type::big_integer();
    }
    // Build the source type, not just its element. Interface equations can
    // relate a user-defined source, cursor and item through several slots.
    using SourceHints=std::map<const Expr*,std::optional<Type>>;
    std::optional<Type> lambda_source_type(const Expr& input,std::size_t depth,
                                           SourceHints& hints,std::size_t nesting) {
        const auto& source=hint_stage(input);
        if (source.kind==ExprKind::List || source.kind==ExprKind::Array) {
            if (source.args.size()>UINT32_MAX) return {};
            auto item=lambda_item_type(source);
            if (!item) return {};
            return source.kind==ExprKind::List?Type::list(std::move(*item)):
                Type::array(std::move(*item),static_cast<std::uint32_t>(source.args.size()));
        }
        if (source.kind!=ExprKind::Call) return {};
        auto nested=[&]() -> std::optional<Type> {
            auto found=lambda_index_->producers.find(&source);
            if (found==lambda_index_->producers.end() || nesting>=limits_.nesting) return {};
            auto result=generic_call_hint(found->second,depth,std::nullopt,hints,nesting+1);
            if (!result || symbolic(*result)) return {};
            return result;
        };
        if (bindings_.contains(source.name.substr(0,source.name.find('.')))) return nested();
        auto found=hint_callee(source,nullptr);
        if (found==signatures_.end()) return {};
        const auto& name=found->first;
        const auto& sig=found->second;
        if (sig.receiver || sig.constant || pending_result(sig.result)) return {};
        if (!sig.enum_owner.empty()) return nested();
        if (sig.type_parameters.empty()) {
            consult(name,sig,false);
            return sig.result;
        }
        if (name!="range" || sig.type_parameters.size()!=2 || sig.result.nominal!="Range") return nested();
        auto endpoint=lambda_item_type(input);
        if (!endpoint) return {};
        // range(stop) and range(start, stop) have an implicit UInt[1] step.
        auto stride=Type::natural(1);
        for (std::size_t i=0;i<source.args.size();++i) {
            bool named=i<source.labels.size() && !source.labels[i].empty();
            if (named?source.labels[i]!="step":i!=2) continue;
            const auto& arg=hint_argument(input,i);
            if (source.specialization.size()>1) stride=source.specialization.at(1);
            else if (integer_expression_shape(arg)) stride=Type::big_integer();
            else if (auto* t=lambda_local_type(arg);t && t->is_integer()) stride=*t;
            else return {};
        }
        consult(name,sig,!source.labels.empty());
        return concrete_type(sig.result,std::vector<Type>{*endpoint,stride},limits_,source.span);
    }
    const Type* lambda_capture_type(const Type* type,const MatchPattern& pattern) {
        if (!type || pattern.kind==PatternKind::Capture) return type;
        if (!type->is_sum()) return nullptr;
        auto name=pattern.name==pull_some_pattern?"Some":visible_name(pattern.name,pattern.span);
        auto dot=name.rfind('.');
        if (dot!=std::string::npos) name.erase(0,dot+1);
        auto tag=std::find(type->fields.begin(),type->fields.end(),name);
        if (tag==type->fields.end()) return nullptr;
        const auto& payload=type->elements[tag-type->fields.begin()].elements;
        return payload.size()==1?&payload.front():nullptr;
    }
    // Use the same module aliases and contextual variant selection as a
    // checked call. Cache by the resolved key, never by the short spelling.
    Signatures::const_iterator hint_callee(const Expr& call,const Type* expected) {
        auto name=visible_callee(call);
        auto found=signatures_.find(name);
        if ((found==signatures_.end() || found->second.variant) &&
            (namespaces_ || (expected && expected->is_sum())))
            found=callable(name,expected,call.span);
        if (!call.owner_specialization.empty() &&
            (found==signatures_.end() || (!found->second.variant && !found->second.fallible_constructor) ||
             !call.specialization.empty()))
            return signatures_.end();
        return found;
    }
    // Generic constructors store their fields and result on the owner.
    // Keep expanded schemas stable while nested evidence frames are active.
    std::map<std::string,Signature> hint_constructors_;
    const Signature& hint_signature(const std::string& name,const Signature& raw,const Span& at) {
        if (raw.enum_owner.empty()) return raw;
        auto found=hint_constructors_.find(name);
        if (found!=hint_constructors_.end()) return found->second;
        return hint_constructors_.emplace(name,expand(raw,at)).first->second;
    }
    bool hint_positions(const Expr& call,const Signature& sig,std::vector<std::size_t>& positions) {
        if ((!call.labels.empty() && call.labels.size()!=call.args.size()) ||
            (!call.label_spans.empty() && call.label_spans.size()!=call.args.size())) return false;
        if (sig.constructor) {
            const auto& owner=sig.fallible_constructor?sig.result.type_arguments.at(0):sig.result;
            Expression order{};
            positions=checked_positions(call,sig.names,sig.parameters.size(),&owner,call.name,order);
            return true;
        }
        if (call.args.size()>sig.parameters.size()) return false;
        if (!call.labels.empty()) {
            Expression order{};
            positions=argument_positions(call,sig.names,sig.parameters.size(),order);
        }
        return true;
    }
    Type finish_hint(const Expr& call,const Signature& sig,const std::string& name,const Type& wanted,
                     std::vector<InferenceSlot>& slots,bool callback) {
        std::size_t nodes=0;
        auto hint=substitute(wanted,slots,1,nodes,call.span);
        // A consumer needs only the callback inputs. A producer must
        // supply its whole result type before it can guide another call.
        if (sig.constraints.empty()) return hint;
        bool open=callback?std::any_of(hint.elements.begin(),hint.elements.end()-1,symbolic):symbolic(hint);
        if (!open) return hint;
        infer_interface_arguments(sig,slots,call.span,name);
        nodes=0;
        return substitute(wanted,slots,1,nodes,call.span);
    }
    // Request either an argument's expected type or the producer's result.
    // Only signatures participate. Actual evaluation and checking of
    // arguments, modes and effects remain at the original call sites.
    std::optional<Type> generic_call_hint(const HintNode& input,std::size_t depth,
                                  std::optional<std::size_t> position,SourceHints& hints,std::size_t nesting,
                                  const Type* context=nullptr,bool callback=false) {
        if (!input.expression || input.callee_depth>=depth) return {};
        const auto& call=*input.expression;
        if (input.args.size()!=call.args.size()) return {};
        auto root=call.name.substr(0,call.name.find('.'));
        if (auto local=bindings_.find(root);local!=bindings_.end()) {
            if (root!=call.name || local->second.empty() || generic_alias(root)) return {};
            const auto& target=output_.locals[local->second.back()].type;
            if (!target.is_callable() || target.parameter_count()!=call.args.size()) return {};
            return position?target.elements[*position]:target.callable_result();
        }
        const auto* expected=input.expected?input.expected:context;
        auto found=hint_callee(call,expected);
        if (found==signatures_.end()) return {};
        const auto& name=found->first;
        const auto& raw=found->second;
        if (raw.receiver || raw.owner_parameters || raw.constant) return {};
        const auto& sig=hint_signature(name,raw,call.span);
        std::vector<std::size_t> positions;
        if (!hint_positions(call,sig,positions)) return {};
        auto parameter=[&](std::size_t i)->const Type& {
            return sig.parameters[positions.empty()?i:positions[i]];
        };
        const auto& wanted=position?parameter(*position):sig.result;
        // An identity-like adapter can carry the entire callable in T.
        if (callback && !wanted.is_callable() && wanted.kind!=TypeKind::GenericParam) return {};
        consult(name,raw,!call.labels.empty());
        if (!symbolic(wanted)) return wanted;
        std::vector<InferenceSlot> slots(sig.type_parameters.size());
        if (bind_type_prefix(call,sig,slots) && expected && !symbolic(*expected) &&
            !pending_result(*expected) && !pending_result(sig.result) &&
            !infer_type(sig.result,*expected,slots)) return {};
        if (callback && wanted.kind==TypeKind::GenericParam) {
            if (wanted.bits>=slots.size() || !slots[wanted.bits]) return {};
            return *slots[wanted.bits];
        }
        // Prefer known local types over numeric defaults. No speculative
        // expressions, specialization requests or new closure captures here.
        for (bool defaults:{false,true}) {
            for (std::size_t i=0;i<call.args.size();++i) {
                if (position==i || !symbolic(parameter(i))) continue;
                const auto& arg=input.args[i];
                const auto& pattern=parameter(i);
                if (!defaults) {
                    const auto* type=arg.depth>=depth?arg.annotation:lambda_local_type(*arg.value);
                    if (type && !integer_literal_shape(*arg.value) && !infer_type(pattern,*type,slots)) return {};
                    continue;
                }
                // Defaults fill only unbound slots. They must not override a
                // width supplied explicitly or by an earlier typed argument.
                auto fallback=[&](const Type& slot,const Type& type) {
                    if (slot.kind==TypeKind::GenericParam && slot.bits<slots.size() && !slots[slot.bits])
                        slots[slot.bits]=type;
                };
                const auto& source=arg.depth>=depth?*arg.source:*arg.value;
                if (arg.source_depth<depth && (source.kind==ExprKind::Call || source.kind==ExprKind::Pipe ||
                    source.kind==ExprKind::List || source.kind==ExprKind::Array)) {
                    auto [it,inserted]=hints.try_emplace(&source);
                    if (inserted) it->second=lambda_source_type(source,depth,hints,nesting);
                    if (it->second && pattern.kind==TypeKind::GenericParam) fallback(pattern,*it->second);
                    else if (it->second && source.kind!=ExprKind::List && source.kind!=ExprKind::Array &&
                             !infer_type(pattern,*it->second,slots)) return {};
                }
                if (pattern.is_list() && arg.value->kind==ExprKind::List) {
                    if (auto item=lambda_item_type(*arg.value)) fallback(pattern.elements.front(),*item);
                } else if (integer_expression_shape(*arg.value)) fallback(pattern,Type::big_integer());
                else if (float_literal_shape(*arg.value)) fallback(pattern,Type::floating(64));
            }
        }
        return finish_hint(call,sig,name,wanted,slots,callback);
    }
    // A write supplies only the type of its destination. resolve_target
    // remains the sole checker of mutability, visibility and index expressions.
    const Type* assignment_hint(const Expr* root,std::size_t depth,SourceHints& hints) {
        auto found=lambda_index_->assignments.find(root);
        if (found==lambda_index_->assignments.end()) return nullptr;
        const auto& [statement,binding]=found->second;
        if (statement->target_path.size()>limits_.nesting) return nullptr;
        const Type* type=nullptr;
        if (binding.depth<depth) {
            auto local=bindings_.find(statement->name);
            if (local==bindings_.end() || local->second.empty()) return nullptr;
            type=&output_.locals[local->second.back()].type;
        } else {
            // A later binding hides any namesake visible at the lambda.
            auto* decl=binding.declaration;
            if (!decl || binding.capture) return nullptr;
            if (decl->kind!=StmtKind::Var &&
                !(decl->kind==StmtKind::Match && decl->match_mode==MatchMode::Var && decl->annotation)) return nullptr;
            if (decl->pattern) type=lambda_index_->binding_hint(*decl,statement->name);
            else if (decl->annotation) type=&*decl->annotation;
            else if (decl->expressions.size()==1 && binding.source_depth<depth) {
                const auto& init=decl->expressions.front();
                type=lambda_local_type(init);
                if (!type && (init.kind==ExprKind::List || init.kind==ExprKind::Array) && init.target)
                    type=&*init.target;
                if (!type) {
                    auto [it,inserted]=hints.try_emplace(&init);
                    if (inserted) it->second=lambda_source_type(init,depth,hints,0);
                    if (it->second) type=&*it->second;
                }
            }
        }
        if (!type) return nullptr;
        for (const auto& step:statement->target_path) {
            if (step.index) {
                if (!type->is_collection()) return nullptr;
                type=&type->elements.at(0);
            } else {
                if (!type->is_named_product()) return nullptr;
                auto field=std::find(type->fields.begin(),type->fields.end(),step.field);
                if (field==type->fields.end()) return nullptr;
                type=&type->elements.at(field-type->fields.begin());
            }
        }
        return type;
    }
    using ResultHints=std::map<const HintNode*,Type>;
    std::optional<Type> callback_hint(const CallbackSite& site,SourceHints& hints,bool peer=false,
                                      const ResultHints* results=nullptr,bool callback_input=true) {
        // Walk the argument path once, then solve it outside in. At each
        // step generic_call_hint skips the child on that path. Its sibling
        // queries run bottom up only, so they cannot re-enter this walk.
        std::vector<const HintNode*> path;
        for (auto* child=site.source;child->parent && !child->expected;child=child->parent) {
            // Each edge goes to an enclosing AST node, including a pipe's
            // next stage. This iterative path is bounded by the indexed calls.
            if (child->parent->callee_depth>=site.depth &&
                !child->parent->returns(child->parent_slot)) break;
            path.push_back(child);
        }
        // A projected element borrows from the enclosing type. Keep the
        // latest substitution alive until the next call consumes it.
        std::optional<Type> owner;
        ProjectionTypes storage;
        const auto* root=path.empty()?site.source:path.back()->parent;
        const Type* context=peer?lambda_index_->peer(root->expression):
            root->expected?nullptr:assignment_hint(root->expression,site.depth,hints);
        if (!context && results && !root->expected) {
            auto it=results->find(root);
            if (it!=results->end()) context=&it->second;
        }
        if (peer && !context) {
            // Without a match result, start at the outermost collection
            // that has an independent element type.
            while (!path.empty() && !path.back()->parent->peer_item) path.pop_back();
            if (path.empty() && !site.source->peer_item) return {};
        }
        auto project=[&](const HintNode& node,std::size_t slot,bool callback) -> const Type* {
            if (!node.expression) return nullptr;
            const auto& value=*node.expression;
            if (!callback && node.returns(slot)) {
                // A checked closure can know more than the path through
                // its body, e.g. when another argument fixed the width.
                if (auto local=lambda_index_->lexical_type(value))
                    if (auto* type=local->callee(value);type && slot<type->parameter_count() &&
                        type->parameter_mode(slot)==ParameterMode::Value)
                        return &type->elements[slot];
                return node.returned->project(*this,slot,node.expected?node.expected:context,storage);
            }
            if (value.kind==ExprKind::Call) {
                owner=generic_call_hint(node,site.depth,slot,hints,0,context,callback);
                return owner && (callback || !symbolic(*owner))?&*owner:nullptr;
            }
            const auto* type=node.expected?node.expected:context;
            if (!type) return peer?node.peer_item:nullptr;
            return aggregate_element(value,*type,slot);
        };
        while (!path.empty()) {
            auto* child=path.back();
            path.pop_back();
            context=project(*child->parent,child->parent_slot,false);
        }
        auto* type=site.position?project(*site.source,*site.position,callback_input):
                   site.source->expected?site.source->expected:context;
        if (type && (!callback_input || type->is_callable())) {
            if (owner && type==&*owner) return owner;
            return *type;
        }
        return {};
    }
    // Only visit downstream consumers of this lambda. Each edge points to
    // a strictly later initializer, so reverse declaration order suffices
    // even for diamonds and long chains of generic calls.
    ResultHints result_hints(const LambdaUses& uses,SourceHints& hints) {
        const auto& results=lambda_index_->results;
        std::map<std::size_t,const HintNode*> reachable;
        std::vector<const HintNode*> work;
        const auto depth=(uses.passed.empty()?uses.forwarded:uses.passed).front().depth;
        auto enqueue=[&](const std::vector<CallbackSite>& sites) {
            for (const auto& site:sites) {
                auto* node=site.source;
                while (node->parent && !node->expected && (node->parent->callee_depth<depth ||
                       node->parent->returns(node->parent_slot)))
                    node=node->parent;
                auto it=results.find(node);
                if (it!=results.end() && reachable.emplace(it->second.order,node).second)
                    work.push_back(node);
            }
        };
        enqueue(uses.passed);
        enqueue(uses.forwarded);
        while (!work.empty()) {
            auto* node=work.back();
            work.pop_back();
            enqueue(results.at(node).consumers.passed);
        }
        ResultHints inferred;
        for (auto it=reachable.rbegin();it!=reachable.rend();++it) {
            const auto& consumers=results.at(it->second).consumers;
            LambdaIndex::Peers agreed;
            for (bool peer:{false,true}) {
                for (const auto& use:consumers.contextual) {
                    auto* type=peer?lambda_index_->peer(use.root):
                        use.type?use.type:assignment_hint(use.root,depth,hints);
                    if (type) agreed.add(*type);
                }
                for (auto site:consumers.passed) {
                    if (site.source->callee_depth>=depth && !site.source->returns(*site.position)) continue;
                    site.depth=depth;
                    if (auto type=callback_hint(site,hints,peer,&inferred,false))
                        agreed.add(std::move(*type));
                    if (agreed.conflict) break;
                }
                if (agreed.type) break;
            }
            if (agreed.type && !agreed.conflict) inferred.emplace(it->second,std::move(*agreed.type));
        }
        return inferred;
    }
    // Fill only open generic slots, after the result and explicit type
    // arguments. Typed siblings take precedence over numeric defaults.
    bool infer_body_arguments(const Expr& call,const Signature& sig,const std::vector<std::size_t>& positions,
                              std::vector<InferenceSlot>& slots,const ReturnedStep* children,const BodyHints& body) {
        for (bool defaults:{false,true}) {
            if (defaults && !body.defaults) break;
            for (std::size_t i=0;i<call.args.size();++i) {
                const auto& child=children[i];
                const Type* known=nullptr;
                if (child.dependent) {
                    if (!child.parameter) continue;
                    const auto& annotation=body.lambda.lambda_parameters[*child.parameter].annotation;
                    if (!annotation) continue;
                    known=&*annotation;
                }
                const auto& arg=call.args[i];
                if (defaults!=(!known && numeric_context(arg))) continue;
                const auto& pattern=sig.parameters[positions.empty()?i:positions[i]];
                if (!symbolic(pattern)) continue;
                std::size_t nodes=0;
                if (!symbolic(substitute(pattern,slots,1,nodes,call.span))) continue;
                std::optional<Type> inferred;
                if (!known) {
                    inferred=lambda_index_->evidence(arg,&body.waiting);
                    if (!inferred || symbolic(*inferred) || pending_result(*inferred)) continue;
                    known=&*inferred;
                }
                if (!infer_type(pattern,*known,slots)) return false;
            }
        }
        return true;
    }
    void infer_lambda_inputs(Expr& lambda,LambdaUses& uses,std::vector<const Stmt*>& waiting) {
        std::map<const Stmt*,std::optional<Type>> items;
        // A numeric literal can take a later concrete width. A local has
        // already acquired its type, even if initialized by the same literal.
        const auto integer=Type::big_integer(),floating=Type::floating(64);
        struct Hint { const Type* type{}; bool flexible{}; };
        std::vector<Hint> hints(lambda.lambda_parameters.size());
        for (const auto& [i,value,later,capture]:uses.direct) {
            auto& hint=hints[i];
            if (hint.type && !hint.flexible) continue;
            if (later && later->expressions.size()!=1) continue;
            const auto& arg=later?later->expressions.front():*value;
            const Type* type=nullptr;
            bool flexible=false;
            if (capture) {
                type=lambda_capture_type(lambda_local_type(arg),*capture);
                if (!type) continue;
            } else if (later && later->kind==StmtKind::For) {
                auto [it,inserted]=items.try_emplace(later);
                if (inserted) it->second=lambda_item_type(arg);
                if (!it->second) continue;
                type=&*it->second;
            } else if (later && later->pattern) {
                type=lambda_index_->binding_hint(*later,value->name);
                if (!type) continue;
            } else if (later && later->annotation) type=&*later->annotation;
            else if (later && later->kind==StmtKind::Match) continue;
            else if (arg.kind==ExprKind::Name) {
                type=lambda_local_type(arg);
                if (!type) continue;
            } else if (arg.kind==ExprKind::Cast && arg.target) type=&*arg.target;
            else if (arg.kind==ExprKind::Literal && arg.literal && !arg.literal->type.is_big_integer())
                type=&arg.literal->type;
            else {
                if (hint.type && !later) continue;
                if (integer_expression_shape(arg)) type=&integer;
                else if (float_literal_shape(arg)) type=&floating;
                else continue;
                flexible=!later;
            }
            if (hint.type && !(hint.type->is_integer()?type->is_integer():type->is_float())) continue;
            hint={type,flexible};
        }
        std::size_t missing=0;
        for (std::size_t i=0;i<hints.size();++i) {
            auto& annotation=lambda.lambda_parameters[i].annotation;
            if (hints[i].type && !hints[i].flexible) annotation=*hints[i].type;
            if (!annotation) ++missing;
        }
        LambdaIndex::Peers result,context;
        uses.result_hint.reset();
        auto apply=[&](const Type& target) {
            if (!target.is_callable() || target.parameter_count()!=hints.size()) return;
            if (uses.returned.has_call && !symbolic(target.callable_result()) &&
                !pending_result(target.callable_result()) &&
                uses.returned.project_all(*this,&target.callable_result(),[](std::size_t,const Type&){}))
                result.add(target.callable_result());
            for (std::size_t i=0;i<hints.size();++i) {
                auto& annotation=lambda.lambda_parameters[i].annotation;
                const auto& type=target.elements[i];
                if (annotation || symbolic(type) || target.parameter_mode(i)!=ParameterMode::Value) continue;
                if (auto* literal=hints[i].type;literal && !(literal->is_integer()?type.is_integer():type.is_float())) continue;
                annotation=type;
                --missing;
            }
        };
        SourceHints sources;
        for (const auto& [type,root,depth]:uses.contextual) {
            if (!missing && !uses.returned.has_call) break;
            if (auto* target=type?type:assignment_hint(root,depth,sources)) apply(*target);
        }
        for (const auto& site:uses.passed) {
            if (!missing && !uses.returned.has_call) break;
            if (auto target=callback_hint(site,sources))
                apply(*target);
        }
        if ((missing || (uses.returned.has_call && !result.type)) &&
            (!lambda_index_->peers.empty() || !lambda_index_->peer_items.empty())) {
            for (const auto& use:uses.contextual) {
                if (auto* type=lambda_index_->peer(use.root)) apply(*type);
                if (!missing) break;
            }
            for (const auto& site:uses.passed) {
                if (!missing) break;
                if (auto target=callback_hint(site,sources,true)) apply(*target);
            }
        }
        ResultHints results;
        if ((missing || uses.returned.has_call) && (!uses.passed.empty() || !uses.forwarded.empty()) && !lambda_index_->results.empty()) {
            results=result_hints(uses,sources);
            for (const auto& site:uses.passed) {
                if ((!missing && !uses.returned.has_call) || results.empty()) break;
                if (auto target=callback_hint(site,sources,false,&results)) apply(*target);
            }
        }
        // A result constraint can complete a partial constructor (Ok,
        // None, etc.) before numeric arguments acquire their default widths.
        if ((missing || uses.returned.has_call) && !uses.forwarded.empty()) {
            std::vector<LambdaIndex::Peers> by_parameter(hints.size());
            for (bool peer:{false,true}) {
                if (peer && !missing && (!uses.returned.has_call || result.type)) break;
                const bool need_result=!peer || !result.type;
                for (const auto& site:uses.forwarded) {
                    auto type=callback_hint(site,sources,peer,peer?nullptr:&results,false);
                    if (!type) continue;
                    bool matched=uses.returned.project_all(*this,&*type,[&](std::size_t slot,const Type& input) {
                        auto& agreed=by_parameter[slot];
                        if (!agreed.conflict && !lambda.lambda_parameters[slot].annotation)
                            agreed.add(input);
                    });
                    if (matched && need_result) result.add(std::move(*type));
                    else if (!matched && missing && need_result && uses.returned.has_call)
                        context.add(std::move(*type));
                }
                for (std::size_t i=0;i<hints.size();++i) {
                    auto& agreed=by_parameter[i];
                    auto& annotation=lambda.lambda_parameters[i].annotation;
                    if (annotation || !agreed.type || agreed.conflict) continue;
                    if (auto* literal=hints[i].type;literal &&
                        !(literal->is_integer()?agreed.type->is_integer():agreed.type->is_float())) continue;
                    annotation=std::move(*agreed.type);
                    --missing;
                }
            }
        }
        if (!result.conflict) uses.result_hint=std::move(result.type);
        auto from_body=[&](bool defaults) {
            if (!missing || !uses.returned.has_call || uses.returned.leaves.empty() ||
                result.conflict || (!uses.result_hint && context.conflict)) return;
            BodyHints body{lambda,waiting,defaults};
            const auto& expected=uses.result_hint?uses.result_hint:context.type;
            uses.returned.project_all(*this,expected?&*expected:nullptr,
                [&](std::size_t i,const Type& type) {
                    auto& annotation=lambda.lambda_parameters[i].annotation;
                    if (annotation || symbolic(type) || pending_result(type)) return;
                    if (auto* literal=hints[i].type;literal &&
                        !(literal->is_integer()?type.is_integer():type.is_float())) return;
                    annotation=type;
                    --missing;
                },&body);
        };
        from_body(false);
        // Only fill remaining holes. A generic producer or collection
        // can accept context from another call, so do not commit its
        // default element widths ahead of established constraints.
        for (const auto& [i,value]:uses.producers) {
            if (!missing) break;
            auto& annotation=lambda.lambda_parameters[i].annotation;
            if (annotation) continue;
            auto type=lambda_index_->evidence(*value,&waiting);
            if (!type || symbolic(*type) || pending_result(*type)) continue;
            if (auto* literal=hints[i].type;literal && !(literal->is_integer()?type->is_integer():type->is_float())) continue;
            annotation=std::move(*type);
            --missing;
        }
        // A producer can also have filled another parameter of this
        // lambda. Revisit siblings before committing numeric defaults.
        from_body(true);
        for (std::size_t i=0;i<hints.size();++i)
            if (hints[i].flexible && !lambda.lambda_parameters[i].annotation)
                lambda.lambda_parameters[i].annotation=*hints[i].type;
    }
    // Type-check independent producers on demand, but leave binding and
    // closure creation at the original statement. No provisional HIR is
    // emitted for a consumer whose inputs are still unknown.
    void compose_inputs(Expr& root,std::span<const Stmt> remaining,std::size_t nesting) {
        auto& index=*lambda_index_;
        auto complete=[](const Expr& e) {
            return std::all_of(e.lambda_parameters.begin(),e.lambda_parameters.end(),
                               [](const auto& p){return p.annotation.has_value();});
        };
        std::vector<const Stmt*> waiting;
        const auto* first=&remaining.front();
        // Peer discovery does not record dependencies. Revisit any cached
        // misses while collecting the declarations that could resolve them.
        index.initializers.clear();
        infer_lambda_inputs(root,index.calls.at(first),waiting);
        if (complete(root) || waiting.empty()) return;

        // Cross simple bindings without moving their initializers. Resolve
        // each free name against the declarations preceding its own lambda.
        std::map<std::string_view,const Stmt*> names;
        std::map<const Stmt*,std::map<std::string_view,const Stmt*>> captures;
        std::set<const Stmt*> eligible;
        auto scan_until=[&](const Stmt* target) {
            while (!remaining.empty() && !std::less<const Stmt*>{}(target,&remaining.front())) {
                const auto& stmt=remaining.front();
                remaining=remaining.subspan(1);
                // Scan declarations only. Do not visit either side of an
                // assignment or execute a branch to determine a capture.
                if (!declares_in_block(stmt)) continue;
                if (stmt.pattern) {
                    if (auto it=index.fields.find(&stmt);it!=index.fields.end())
                        for (const auto& [name,type]:it->second)
                            if (bindings_.contains(name) || !names.emplace(name,&stmt).second) remaining={};
                    continue;
                }
                if (stmt.expressions.size()!=1 || stmt.name.empty() || stmt.name=="_") {
                    remaining={};
                    break;
                }
                const auto& lambda=stmt.expressions.front();
                if (&stmt!=first && stmt.kind==StmtKind::Val && !stmt.annotation &&
                    lambda.kind==ExprKind::Lambda && !index.prepared.contains(&stmt)) {
                    std::vector<const Expr*> scan{&lambda};
                    bool independent=true;
                    while (independent && !scan.empty()) {
                        auto* e=scan.back();
                        scan.pop_back();
                        if (e->kind==ExprKind::Name || e->kind==ExprKind::Call) {
                            auto name=std::string_view(e->name).substr(0,e->name.find('.'));
                            if (auto it=names.find(name);it!=names.end() && std::none_of(lambda.lambda_parameters.begin(),
                                lambda.lambda_parameters.end(),[&](const auto& p){return p.name==name;})) {
                                const auto* binding=it->second;
                                if (binding->kind!=StmtKind::Match &&
                                    binding->expressions.front().kind==ExprKind::Lambda) independent=false;
                                else captures[&stmt].emplace(name,binding);
                            }
                        }
                        for (const auto& arg:e->args) scan.push_back(&arg);
                    }
                    if (independent) eligible.insert(&stmt);
                }
                if (bindings_.contains(stmt.name) || !names.emplace(stmt.name,&stmt).second) remaining={};
            }
        };

        // Every declaration is scheduled at most once. A back edge cannot
        // supply an input until another use independently fixes its type.
        struct Work {
            const Stmt* stmt;
            std::vector<const Stmt*> dependencies;
            std::size_t next{};
        };
        std::vector<Work> stack;
        stack.push_back({first,std::move(waiting)});
        while (!stack.empty()) {
            auto& current=stack.back();
            if (current.next<current.dependencies.size()) {
                auto* dependency=current.dependencies[current.next++];
                scan_until(dependency);
                if (eligible.erase(dependency)) stack.push_back({dependency,{}});
                continue;
            }
            auto* decl=current.stmt;
            Expr lambda=decl->expressions.front();
            std::vector<const Stmt*> dependencies;
            if (auto it=index.calls.find(decl);it!=index.calls.end()) {
                index.initializers.clear();
                infer_lambda_inputs(lambda,it->second,dependencies);
            }
            if (!complete(lambda)) {
                if (current.dependencies.empty() && !dependencies.empty()) {
                    current.dependencies=std::move(dependencies);
                    continue;
                }
            } else if (decl==first) {
                root=std::move(lambda);
            } else {
                FutureCaptures future{lambda,{},{}};
                bool known=true;
                for (const auto& [name,binding]:captures[decl]) {
                    std::optional<Type> type;
                    if (auto* hint=index.binding_hint(*binding,name)) type=*hint;
                    else if (!binding->pattern && binding->kind!=StmtKind::Match)
                        type=index.evidence(binding->expressions.front());
                    if (!type || symbolic(*type) || pending_result(*type)) {
                        known=false;
                        break;
                    }
                    future.types.emplace(name,std::make_pair(binding,std::move(*type)));
                }
                if (known) {
                    llvm::SaveAndRestore<FutureCaptures*> scope(future_captures_,&future);
                    llvm::SaveAndRestore<const Type*> result_scope(local_lambda_result_,index.local_result(decl));
                    index.prepared.emplace(decl,expr(lambda,nesting+1,nullptr));
                    if (!future.slots.empty()) index.pending_captures.emplace(decl,std::move(future.slots));
                    index.initializers.clear();
                }
            }
            stack.pop_back();
        }
    }
    static bool needs_peer_index(const Stmt& stmt) {
        if (stmt.kind!=StmtKind::Match || stmt.annotation ||
            (stmt.match_mode!=MatchMode::Val && stmt.match_mode!=MatchMode::Var)) return false;
        std::vector<const Stmt*> pending{&stmt};
        while (!pending.empty()) {
            auto* next=pending.back();
            pending.pop_back();
            for (const auto& arm:next->cases) {
                if (std::any_of(arm.body.begin(),arm.body.end(),needs_lambda_inputs)) return true;
                if (!arm.body.empty() && arm.body.back().kind==StmtKind::Match &&
                    arm.body.back().match_mode==MatchMode::Statement) pending.push_back(&arm.body.back());
            }
        }
        return false;
    }
    // Keep an immutable handle to the original Bytes even if the source
    // variable is rebound. Resolve all operands before shadowing its name.
    void byte_range(const Stmt& stmt,std::size_t nesting,std::vector<Statement>& body) {
        const auto& slice=stmt.expressions.front();
        const auto& at=slice.span;
        if (stmt.pattern || stmt.annotation || slice.slice_mask>3 ||
            slice.args.size()!=1u+std::popcount(slice.slice_mask))
            fail("E_ACCESS","expected a contiguous borrowed Bytes range",at);
        if (output_.cell_output && scopes_.size()==1)
            fail("E_REPL_STATE","a borrowed byte range cannot persist between REPL cells",at);
        const auto u64=Type::natural(64);
        // A child reuses the backing Bytes but all bounds are relative to
        // its immediate parent. Copy IDs before resolving operands or binding
        // temporaries, either of which can reallocate the locals vector.
        const auto& source=slice.args.front();
        auto parent=view_id(source);
        if (parent && output_.locals[*parent].type!=Type::bytes()) require_owned_binding(*parent,source.span);
        const auto bounds=parent?output_.locals[*parent].view:std::nullopt;
        auto owner=parent?local_value(*parent,source.span):expr(source,nesting+1);
        expect(owner.type,Type::bytes(),owner.span);
        auto bound=[&](std::size_t index) {
            auto value=expr(slice.args[index],nesting+1,&u64);
            expect(value.type,u64,value.span);
            return value;
        };
        auto begin=(slice.slice_mask&1)?bound(1):
            Expression{ExprKind::Literal,u64,{},{},{},Value::integer(u64,llvm::APInt(64,0)),at};
        std::optional<Expression> end;
        if (slice.slice_mask&2) end=bound(slice.args.size()-1);
        auto save=[&](const std::string& name,Expression value) {
            auto id=bind(name,value.type,false,stmt.span);
            body.push_back({StmtKind::Val,id,{std::move(value)},{},{},at});
            return id;
        };
        auto id=save(stmt.name,std::move(owner));
        auto length=[&] {
            if (bounds) return local_value(bounds->length,at);
            return Expression{ExprKind::ByteLength,u64,{local_value(id,at)},{},{},{},at};
        };
        auto first=save("<begin:"+stmt.name+">",std::move(begin));
        auto stop=save("<end:"+stmt.name+">",end?std::move(*end):length());
        auto guard=[&](LocalId left,Expression right,const char* message) {
            Expression valid{ExprKind::LessEqual,Type::boolean(),{local_value(left,at),std::move(right)},{},{},{},at};
            body.push_back({StmtKind::Assert,{},{std::move(valid)},{},{},at});
            body.back().diagnostic=message;
        };
        guard(first,local_value(stop,at),"borrowed byte range begins after its end");
        if (end) guard(stop,length(),bounds?"borrowed byte range exceeds parent length":
                                           "borrowed byte range exceeds source length");
        auto count=save("<length:"+stmt.name+">",
            {ExprKind::Sub,u64,{local_value(stop,at),local_value(first,at)},{},{},{},at});
        // Only translate after proving first <= stop <= parent length.
        // Count stays relative, including for empty ranges at the end.
        if (bounds) first=save("<offset:"+stmt.name+">",
            {ExprKind::Add,u64,{local_value(bounds->begin,at),local_value(first,at)},{},{},{},at});
        output_.locals[id].view=ViewBounds{first,count};
    }
    std::pair<std::vector<Statement>, bool> sequence(const std::vector<Stmt>& body, std::size_t nesting,bool split_tail=false,
                                                      const Type* tail_type=nullptr) {
        std::vector<Statement> result;
        bool falls = true;
        std::unique_ptr<LambdaIndex> index;
        llvm::SaveAndRestore<LambdaIndex*> scope(lambda_index_);
        for (const auto& stmt : body) {
            if (split_tail && &stmt==&body.back()) break;
            if (stmt.kind==StmtKind::Val && stmt.expressions.size()==1 &&
                stmt.expressions.front().kind==ExprKind::Slice &&
                stmt.expressions.front().argument_mode==ParameterMode::Borrow) {
                byte_range(stmt,nesting,result);
                continue;
            }
            auto prior_break=loop_has_break_;
            std::unique_ptr<Stmt> inferred;
            const bool local=needs_lambda_inputs(stmt);
            if (local || (needs_peer_index(stmt) && (!lambda_index_ || !lambda_index_->groups.contains(&stmt)))) {
                // An arm-local lambda can see a shadowing case binding.
                // Its tail receives the already resolved outer destination.
                if ((!index && tail_type) || !lambda_index_ || !lambda_index_->calls.contains(&stmt)) {
                    index=std::make_unique<LambdaIndex>(*this);
                    LambdaIndex::Context tail{tail_type,{}};
                    // Earlier statements already have checked types in bindings_.
                    index->block(std::span(body).subspan(&stmt-body.data()),&return_type(),tail_type?&tail:nullptr);
                    lambda_index_=index.get();
                }
            }
            if (local && !lambda_index_->prepared.contains(&stmt)) {
                inferred=std::make_unique<Stmt>(stmt);
                compose_inputs(inferred->expressions.front(),std::span(body).subspan(&stmt-body.data()),nesting);
            }
            llvm::SaveAndRestore<const Type*> result_scope(local_lambda_result_,
                inferred?lambda_index_->local_result(&stmt):nullptr);
            auto [typed, next_falls] = statement(inferred?*inferred:stmt, nesting);
            if (lambda_index_ && declares_in_block(stmt) && (typed.local || typed.pattern))
                lambda_index_->remember(stmt,typed);
            if (!falls) loop_has_break_=prior_break;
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
    std::uint32_t array_extent(const Expr& input,std::size_t nesting,const std::string& operation,const Type* array) {
        if (input.args.size()==1) {
            if (array) return array->extent;
            fail("E_INFER","cannot infer "+operation+" length, pass a length or specify the expected "+
                 (operation=="array.fill"?"Array[T, N]":"Option[Array[T, N]]")+" type",input.span);
        }
        auto count=expr(input.args[1],nesting+1);
        auto constant=constant_index(count,limits_.mir.bigint_bits);
        if (!constant) fail("E_TYPE",operation+" length must be a known compile-time integer",count.span);
        return checked_extent(*constant,operation,count.span);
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
    std::optional<Expression> open_context(const Stmt& input,Expression acquisition,std::vector<Statement>& prefix,std::size_t nesting) {
        const auto& s=input.span;
        const auto type=acquisition.type;
        auto provide=protocol_method(type,"provide",s);
        auto close=protocol_method(type,"close",s);
        // An infallible resource can be its own binding. A declared
        // provider always takes precedence, including fallible contexts.
        if (!provide && close && !input.pattern && protocol_result(*close,s)==Type::unit()) {
            auto marker=observe_signature(noncopyable_key(type.nominal));
            if (marker!=signatures_.end() && marker->second.resource_marker) {
                auto owner=bind(input.name,type,false,s);
                prefix.push_back({StmtKind::Val,owner,{std::move(acquisition)},{},{},s});
                auto finish=protocol_call(*close,local_value(owner,s),nesting+1,s,ParameterMode::Take);
                Statement cleanup{StmtKind::Defer,{},{},{},{},s};
                cleanup.body.push_back({StmtKind::Evaluate,{},{std::move(finish)},{},{},s});
                prefix.push_back(std::move(cleanup));
                return std::nullopt;
            }
        }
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
        std::optional<Statement> binding;
        if (provided) binding=bind_context(input,std::move(*provided),nesting);
        bool falls=scope_body(input,out,nesting,value,std::move(binding));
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
            auto loops=loop_has_break_;
            auto defers=defer_depth_;
            local_block_=&input;
            loop_has_break_.reset();defer_depth_=0;
            auto [body,falls]=scoped(input.body,nesting+1);
            local_block_=prior;
            loop_has_break_=loops;defer_depth_=defers;
            if (falls) fail("E_HIR","local block has no result",input.span);
            out.body=std::move(body);
            return {std::move(out),true};
        }
        if (!local_block_ && constant_initializer_ &&
            (input.kind==StmtKind::Return || (input.kind==StmtKind::Match && input.match_mode==MatchMode::Return)))
            fail("E_CONTROL","return cannot leave a constant initializer",input.span);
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
        if (input.kind==StmtKind::Val && !input.annotation && !input.pattern && input.expressions.size()==1 &&
            generic_binding(input))
            return {Statement{StmtKind::Scope,{},{},{},{},s},true};
        // Resolve the assignment target before the RHS, and the new binding
        // only after resolving its initializer.
        if (assignment) assignment_type=resolve_target(input,out,nesting);
        const Type* expected=nullptr;
        if (declaration && input.annotation) expected=&*input.annotation;
        else if (compound==ExprKind::Power && assignment_type.is_float() && input.expressions.size()==1 &&
                 float_literal_shape(input.expressions.front())) expected=&assignment_type;
        else if (expects_target_type(input.kind,compound)) expected=&assignment_type;
        else if (input.kind==StmtKind::Return) expected=&return_type();
        auto boolean=Type::boolean();
        if (input.kind==StmtKind::Assert) expected=&boolean;
        if (managed_scope && input.expressions.size()==1) {
            const auto& call=input.expressions.front();
            if (call.kind==ExprKind::Call && call.name=="enumerate" && !bindings_.contains(call.name) &&
                visible_callee(call)==call.name && !signatures_.contains(call.name)) {
                Signature missing;missing.missing=true;dependency(call.name,std::move(missing));
                if (input.pattern) fail("E_TYPE","scoped enumerate requires one name",s);
                return numbered_scope(input,nesting,scope_value);
            }
        }
        const Expr* enumeration=nullptr;
        for (const auto& operand : input.expressions) {
            if (lambda_index_ && operand.kind==ExprKind::Lambda) {
                auto prepared=lambda_index_->prepared.extract(&input);
                if (prepared) {
                    auto pending=lambda_index_->pending_captures.extract(&input);
                    if (pending) for (const auto& [slot,decl,name]:pending.mapped()) {
                        auto& capture=prepared.mapped().args.at(slot);
                        auto it=lambda_index_->checked.find({decl,name});
                        if (it==lambda_index_->checked.end() || lookup(name,capture.span)!=it->second)
                            fail("E_INFER","cannot resolve lambda capture '"+name+"'",capture.span);
                        expect(output_.locals[it->second].type,capture.type,capture.span);
                        capture.local=it->second;
                    }
                    // Recheck even captures bound before the first lambda:
                    // an intervening operation may have borrowed the source.
                    for (const auto& capture:prepared.mapped().args)
                        require_owned_binding(capture.local.value(),capture.span);
                    out.expressions.push_back(std::move(prepared.mapped()));
                    continue;
                }
            }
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
            if (input.kind==StmtKind::Val && out.local && type.is_fixed_integer()) {
                if (auto bits=bit_bound(out.expressions[0])) bit_bounds_.emplace(*out.local,*bits);
            }
            remember_origin(out,input.annotation.has_value());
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
            auto outer_loop=loop_has_break_;
            loop_has_break_=false;
            auto [body,body_falls]=sequence(input.body,nesting+1);
            loop_has_break_=outer_loop;pop_scope();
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
            auto outer_loop=loop_has_break_;
            loop_has_break_=false;
            auto [body, body_falls] = scoped(input.body, nesting+1);
            const auto& condition=out.expressions[0];
            out.endless_while=condition.kind==ExprKind::Literal && !condition.literal->bits.isZero()
                && !*loop_has_break_;
            loop_has_break_=outer_loop;
            falls=!out.endless_while;
            out.body = std::move(body);
            break;
        }
        case StmtKind::Defer: {
            arity(0);
            // Declaration is lexical, evaluation is deferred. A cleanup
            // may have its own loops, but may not target the registering
            // function's surrounding control flow.
            auto saved=loop_has_break_;
            loop_has_break_.reset();++defer_depth_;
            auto [body,ignored]=scoped(input.body,nesting+1);
            --defer_depth_;loop_has_break_=saved;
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
            if (!loop_has_break_) fail("E_CONTROL", "loop control used outside a loop", s);
            if (input.kind==StmtKind::Break) loop_has_break_=true;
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
void TypeResolver::finish_constant(Constant& decl) {
    if (decl.annotation) decl.annotation=type(*decl.annotation,decl.span,{});
    if (decl.block) {
        decl.block->annotation=decl.annotation;
        statement(*decl.block,1,{});
    } else expression(decl.initializer,1,{});
    Definition init{"<constant "+decl.name+">",{},Type::unit(),{},decl.span};
    ConstantCalls calls{constant_values_,constants_,prepared_constants_,constant_functions_};
    auto& environment=calls.program.signatures;
    llvm::SaveAndRestore<const Signatures*> active(active_values_,&environment);
    // A type bound may need a method before all other types are known.
    // Normalize only matching families, in isolation so a dependency retry
    // cannot leave a partial Self binding or interface traversal behind.
    std::unique_ptr<TypeResolver> partial;
    auto partial_resolver=[&]() -> TypeResolver& {
        if (!partial) {
            partial=std::make_unique<TypeResolver>(source_program_,limits_);
            partial->preparing_constant_=true;
            partial->extent_owner_=this;
            partial->active_values_=&environment;
            partial->resolved_=resolved_;
            partial->type_sources_=type_sources_;
        }
        return *partial;
    };
    auto install=[&](Signatures& schema) {
        for (const auto& [key,_]:schema) if (!environment.contains(key)) calls.schemas.push_back(key);
        environment.merge(schema);
    };
    if (!calls.ready) calls.prepare_variant=[&](const std::string& name,const Type* expected,const Span& at) {
        auto load=[&](const std::string& key) {
            if (environment.contains(key) || constant_functions_.contains(key)) return;
            auto i=variants_.find(key);
            if (i==variants_.end() || !i->second) return;
            const auto& ref=*i->second;
            if (!resolved_.contains(ref.owner)) throw RequiredDeclaration{ref.owner,at};
            Signatures schema;
            if (!environment.contains("<enum:"+ref.owner+">")) enum_schema(schema,ref.owner);
            schema.emplace(key,variant_signature(ref));
            install(schema);
        };
        if (name.find('.')==std::string::npos) {
            if (expected && expected->is_sum() && variants_.contains(expected->nominal+"."+name)) {
                load(expected->nominal+"."+name);
                return;
            }
            if (namespaces_) if (const auto* scope=namespaces_->file(at.file))
                load(variant_alias(scope->module,name));
        }
        load(name);
    };
    auto constraints=[&](const Definition& f) {
        for (const auto& param:f.generic_parameters) for (const auto& ref:param.constraints) {
            if (environment.contains(interface_key(ref.name))) continue;
            auto& stage=partial_resolver();
            (void)stage.interface_shape(ref);
            MethodFamilies families;
            Signatures schema;
            stage.method_metadata(schema,families);
            install(schema);
        }
    };
    std::set<std::string> selected;
    if (!calls.ready) calls.prepare_method=[&](const Type& owner,const std::string& name) {
        auto key=nominal_family(owner)?family_method_key(owner,name):member_key(owner,name);
        if (!selected.insert(key).second) return;
        auto& stage=partial_resolver();
        std::vector<Definition> defs;
        std::vector<Impl> implementations;
        MethodFamilies families;
        stage.methods(source_program_,defs,implementations,families,calls.program.exported_inference,&owner,name);
        if (defs.empty()) return;
        stage.parameter_initializers(defs);
        auto schema=collect_signatures(defs,limits_);
        stage.method_metadata(schema,families);
        install(schema);
        for (auto& f:defs) {
            constraints(f);
            if (f.generic_parameters.empty()) calls.early_methods.emplace(f.name,std::move(f));
            else calls.program.templates.emplace(f.name,std::move(f));
        }
    };
    // Register the signature before resolving the body. Recursive calls
    // reuse it, while defaults enter the module only for omitted arguments.
    auto enqueue=[&](Definition& f) {
        constraints(f);
        auto sig=template_signature(f,limits_);
        if (!environment.emplace(f.name,std::move(sig)).second)
            fail("E_NAME","duplicate function '"+f.name+"'",f.span);
        if (f.generic_parameters.empty()) calls.enqueue(std::move(f));
        else calls.program.templates.emplace(f.name,std::move(f));
    };
    calls.request=[&](const std::string& name,const Span& at) {
        if (calls.ready) return;
        if (auto helper=calls.defaults.find(name);helper!=calls.defaults.end()) {
            auto& body=helper->second;
            if (!body.normalized) normalize(body.definition);
            enqueue(body.definition);
            calls.defaults.erase(helper);
            return;
        }
        auto structure=declarations_.find(name);
        auto alias=aliases_.find(name);
        if (structure!=declarations_.end() || (alias!=aliases_.end() && alias->second->distinct)) {
            if (!resolved_.contains(name)) throw RequiredDeclaration{name,at};
            const auto& t=*resolved_.at(name);
            Signatures schema;
            if (structure!=declarations_.end()) {
                const auto* decl=structure->second;
                structure_schema(schema,decl,t);
                std::map<std::string_view,std::size_t> indices;
                for (std::size_t i=0;i<decl->fields.size();++i) indices.emplace(decl->fields[i].name,i);
                for (std::size_t i=0;i<decl->fields.size();++i) {
                    const auto& field=decl->fields[i];
                    if (!field.initializer) continue;
                    auto key=initializer_key(name,field.name);
                    auto body=make_default(key,decl->fields,i,*field.initializer,decl->generic_parameters,"field",indices);
                    calls.defaults.emplace(key,ConstantCalls::DefaultBody{std::move(body),false});
                }
            } else constructors(schema,*alias->second,t,{"value"});
            install(schema);
            return;
        }
        auto source=constant_functions_.find(name);
        if (source==constant_functions_.end()) return;
        const auto& original=*source->second;
        if (original.cell_mutability || original.implicit_script)
            fail("E_CONST","constant call requires a module function",at);
        std::vector<Definition> defs{original};
        normalize(defs.front());
        if (pending_result(defs.front().result))
            fail("E_CONST","constant call requires a known result type",at);
        parameter_initializers(defs);
        enqueue(defs.front());
        for (std::size_t i=1;i<defs.size();++i)
            calls.defaults.try_emplace(defs[i].name,std::move(defs[i]),true);
    };
    auto value=[&] {
        try {
            return Resolver(init,environment,limits_,namespaces_).fold_constant(decl,calls);
        } catch (const NeedResult&) {
            fail("E_CONST","constant call requires a known result type",decl.span);
        }
    }();
    if (exported(decl.name)) exposed_type(value.type,decl.span);
    auto copyable=[&](auto&& self,const Type& t)->void {
        if (auto owner=declarations_.find(t.nominal);owner!=declarations_.end() &&
            (owner->second->noncopyable || owner->second->resource))
            fail("E_CONST","constant cannot contain a noncopyable value of type "+t.display(),decl.span);
        for (const auto& child:t.elements) self(self,child);
    };
    copyable(copyable,value.type);
    Signature sig{{},value.type};
    sig.constant=std::move(value);
    environment.emplace(constant_key(decl.name),std::move(sig));
    // Keep the declaration identity for subsequent references, but release
    // the normalized expression once its dependencies have been consumed.
    decl.initializer={};
    decl.block.reset();
}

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
    for (const auto& decl:prefix.constants) add(decl.name,decl.span);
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
        if (!def.implicit_script && !def.cell_mutability) {
            result.emplace(def.name,template_signature(def,limits));
            register_packed_default(result,def);
        }
    }
    return result;
}
static ResolvedFunction resolve_scoped(const Definition& def,const Signatures& signatures,Limits limits,
                                       const SourceNamespaces* namespaces,ArgumentMemo* memo=nullptr,
                                       const detail::CallbackBounds* bounds=nullptr) {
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
    return compiler_stack::run([&] {
        auto function=Resolver(def,signatures,limits,namespaces,nullptr,memo,bounds).run(def);
        check_access(function,signatures,function.dependencies);
        check_must_use(function,function.dependencies,def.resource_close);
        return function;
    });
}
ResolvedFunction resolve(const Definition& def,const Signatures& signatures,Limits limits) {
    return resolve_scoped(def,signatures,limits,nullptr);
}
static bool json_document(const Type& type) {
    return type.kind==TypeKind::Struct && type.nominal=="std::json::Document";
}

static bool json_map(const Type& type) {
    return type.kind==TypeKind::Struct && type.nominal=="std::collections::Map" &&
           type.type_arguments.size()==2;
}

static const Type& json_map_value(const Type& type,const Span& at) {
    if (!type.type_arguments[0].is_text())
        fail("E_DERIVE","JSON object keys must be Text, found "+type.type_arguments[0].display(),at);
    return type.type_arguments[1];
}

// Check concrete nested payloads at the first user request. Waiting until a
// helper specializes would point the user at the library's encode(item) call.
static void check_json_type(const Type& type,const SerializationSchemas& schemas,const Span& at) {
    if (type.is_integer() || type.is_float() || type.is_text() || type.is_char() || type==Type::boolean()) return;
    if (json_document(type)) return;
    if (json_map(type)) return check_json_type(json_map_value(type,at),schemas,at);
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
    def.derive_data=Definition::DataDerivation::None;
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
        // The array writer supplies its separator as the second parameter.
        // Include it in the same join, without changing ordinary encode(T).
        std::vector<Expr> parts;
        if (source.parameters.size()==2)
            parts.push_back({ExprKind::Name,{},source.parameters[1].name,{},site});
        auto scalar=[&](const Type& t,Expr item)->Expr {
            if (t.is_integer() || t==Type::boolean()) return item;
            if (t.is_text()) return call("quote",std::move(item));
            if (t.is_char()) return call("quote",join({std::move(item)}));
            return {ExprKind::Propagate,{call("encode",std::move(item))},{},{},site};
        };
        if (json_document(type)) {
            auto rendered=call("render_document",value);
            if (parts.empty()) return call("Ok",std::move(rendered));
            parts.push_back(std::move(rendered));
            return call("Ok",join(std::move(parts)));
        }
        if (json_map(type)) {
            auto encoded=call("encode_map",value);
            if (parts.empty()) return encoded;
            parts.push_back({ExprKind::Propagate,{std::move(encoded)},{},{},site});
            return call("Ok",join(std::move(parts)));
        }
        if (type.kind!=TypeKind::Struct) {
            if (parts.empty()) {
                if (type.is_float()) return call("encode_float",value);
                if (type.is_collection()) return call("encode_items",value);
                if (type.is_sum() && type.nominal=="Option") return call("encode_optional",value);
                if (type.is_text()) return call("Ok",call("quote",value));
            }
            parts.push_back(scalar(type,value));
            return call("Ok",join(std::move(parts)));
        }
        const auto& schema=schemas.at(type.nominal).fields;
        if (type.fields.empty()) parts.push_back(literal("{"));
        for (std::size_t i=0;i<type.fields.size();++i) {
            // Schema keys are fixed. Use the runtime's escaping rules once
            // during specialization, including renamed and control-byte keys.
            std::string key=i?",":"{";
            json_string::quote(schema.at(i).key,&key);
            key.push_back(':');
            parts.push_back(literal(std::move(key)));
            Expr field{ExprKind::Field,{value},type.fields[i],{},site};
            parts.push_back(scalar(type.elements[i],std::move(field)));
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

// Build calls to std.json's private node constructors. Only types validated
// against the serialization schema may supply a raw number or object key.
static Definition json_document_encoder(const Definition& source,const Type& type,
        const SerializationSchemas& schemas,const Span& at) {
    check_json_type(type,schemas,at);
    auto def=source;
    def.source_extent.reset();
    def.derive_data=Definition::DataDerivation::None;
    const auto site=source.span;
    auto call=[&](std::string name,Expr argument)->Expr {
        return {ExprKind::Call,{std::move(argument)},std::move(name),{},site};
    };
    Expr value{ExprKind::Name,{},source.parameters.at(0).name,{},site};
    auto generate=[&]()->Expr {
        if (json_document(type)) return call("Ok",value);
        if (type.is_integer() || type.is_float()) return call("number_document",value);
        if (type==Type::boolean()) return call("bool_document",value);
        if (type.is_text()) return call("string_document",value);
        if (type.is_char()) return call("string_document",{ExprKind::TextJoin,{value},{},{},site});
        if (type.is_collection()) return call("array_document",value);
        if (json_option(type)) return call("optional_document",value);
        if (json_map(type)) return call("map_document",value);
        const auto& schema=schemas.at(type.nominal).fields;
        Expr fields{ExprKind::List,{},{},{},site};
        for (std::size_t i=0;i<type.fields.size();++i) {
            Expr key{ExprKind::Literal,{},{},Value::blob(Type::text(),schema.at(i).key),site};
            Expr field{ExprKind::Field,{value},type.fields[i],{},site};
            Expr child{ExprKind::Propagate,{call("to_document",std::move(field))},{},{},site};
            fields.args.push_back({ExprKind::Tuple,{std::move(key),std::move(child)},{},{},site});
        }
        return call("object_document",std::move(fields));
    };
    def.body={{StmtKind::Return,{},{},{generate()},{},{},site}};
    return def;
}

static void check_json_target(const Type& type,const SerializationSchemas& schemas,const Span& at) {
    if (type.is_integer() || type.is_float() || type.is_char() || type.is_text() || type==Type::boolean()) return;
    if (json_document(type)) return;
    if (json_map(type)) return check_json_target(json_map_value(type,at),schemas,at);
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

static void check_csv_target(const Type& type,const SerializationSchemas& schemas,const Span& at,bool writing=false) {
    auto schema=schemas.find(type.nominal);
    const std::string action=writing?"CSV encoding":"CSV decoding";
    if (type.kind!=TypeKind::Struct || schema==schemas.end())
        fail("E_DERIVE",action+" of "+type.display()+" requires @derive("+
            (writing?"Serialize":"Deserialize")+") on a struct",at);
    if (writing && type.elements.empty())
        fail("E_DERIVE","CSV encoding requires at least one field",at);
    for (std::size_t i=0;i<type.elements.size();++i) {
        const auto& field=type.elements[i];
        const auto& wire=schema->second.fields.at(i);
        if (writing && wire.key.empty())
            fail("E_DERIVE","CSV encoding requires nonempty column names",wire.span);
        const auto& scalar=json_option(field)?field.type_arguments.front():field;
        if (!scalar.is_integer() && !scalar.is_float() && !scalar.is_text() &&
            !scalar.is_char() && scalar!=Type::boolean())
            fail("E_DERIVE",action+" is not defined for "+field.display(),wire.span);
    }
}

// Emit text cells only. The CSV library owns quoting, separators and record endings.
static Definition csv_encoder(const Definition& source,const Type& type,
        const SerializationSchemas& schemas,const Span& at) {
    check_csv_target(type,schemas,at,true);
    auto def=source;
    def.source_extent.reset();
    def.derive_data=Definition::DataDerivation::None;
    const auto site=source.span;
    const bool header=source.derive_data==Definition::DataDerivation::CsvNames;
    const auto& fields=schemas.at(type.nominal).fields;
    Expr cells{ExprKind::List,{},{},{},site};
    for (std::size_t i=0;i<fields.size();++i) {
        Expr name{ExprKind::Literal,{},{},Value::blob(Type::text(),fields[i].key),site};
        if (header) {
            cells.args.push_back(std::move(name));
            continue;
        }
        Expr value{ExprKind::Name,{},source.parameters.at(0).name,{},site};
        Expr item{ExprKind::Field,{std::move(value)},type.fields[i],{},site};
        if (json_option(type.elements[i])) {
            Expr optional{ExprKind::Call,{std::move(item),std::move(name)},"optional_text",{},site};
            cells.args.push_back({ExprKind::Propagate,{std::move(optional)},{},{},site});
        } else if (type.elements[i].is_text()) {
            cells.args.push_back(std::move(item));
        } else {
            cells.args.push_back({ExprKind::TextJoin,{std::move(item)},{},{},site});
        }
    }
    if (!header) cells=Expr{ExprKind::Call,{std::move(cells)},"Ok",{},site};
    def.body={{StmtKind::Return,{},{},{std::move(cells)},{},{},site}};
    return def;
}

// CSV and JSON share field order, wire names, lazy defaults and checked construction.
static Definition data_decoder(const Definition& source,const Type& type,
        const Signatures& signatures,const SerializationSchemas& schemas,const Span& at) {
    using Derive=Definition::DataDerivation;
    const bool csv=source.derive_data!=Derive::Decode;
    if (!csv) check_json_target(type,schemas,at);
    else if (source.derive_data!=Derive::CsvCell) check_csv_target(type,schemas,at);
    auto def=source;
    def.source_extent.reset();
    def.derive_data=Definition::DataDerivation::None;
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
        if (json_document(type)) return call("Ok",{doc});
        if (json_map(type)) return call("read_map",{doc},{type.type_arguments[1]});
        if (type.is_list()) return call("read_values",{doc},{type.elements.front()});
        if (type.is_array()) {
            Expr count{ExprKind::Literal,{},{},Value::integer(Type::natural(64),llvm::APInt(64,type.extent)),site};
            auto items=propagate(call("read_fixed_items",{doc,std::move(count)},{type.elements.front()}));
            Expr array{ExprKind::ListToArray,{std::move(items)},{},{},site,type};
            return call("Ok",{std::move(array)});
        }
        if (json_option(type)) return call("read_optional",{doc},{type.type_arguments.front()});
        const auto& schema=schemas.at(type.nominal);
        if (source.derive_data==Derive::CsvHeader) {
            Expr required{ExprKind::List,{},{},{},site},known{ExprKind::List,{},{},{},site};
            for (std::size_t i=0;i<type.elements.size();++i) {
                const bool needed=!json_option(type.elements[i]) &&
                    !signatures.contains(initializer_key(type.nominal,type.fields[i]));
                required.args.push_back({ExprKind::Literal,{},{},Value::boolean(needed),site});
                known.args.push_back({ExprKind::Literal,{},{},Value::blob(Type::text(),schema.fields.at(i).key),site});
            }
            Expr strict{ExprKind::Literal,{},{},Value::boolean(schema.strict),site};
            return call("validate_columns",{doc,std::move(required),std::move(known),std::move(strict)});
        }
        if (!csv) {
            auto validation=call("require_object",{doc});
            if (schema.strict) {
                Expr keys{ExprKind::List,{},{},{},site};
                for (const auto& field:schema.fields)
                    keys.args.push_back({ExprKind::Literal,{},{},Value::blob(Type::text(),field.key),site});
                validation=call("require_known_fields",{doc,std::move(keys)});
            }
            def.body.push_back({StmtKind::Evaluate,{},{},{propagate(std::move(validation))},{},{},site});
        }
        // Bind in declaration order when an initializer can borrow earlier
        // fields. The generated names cannot shadow user or library symbols.
        std::vector<Expr> fields;
        std::map<std::string,std::string> locals;
        const bool defaults=std::any_of(type.fields.begin(),type.fields.end(),[&](const auto& field) {
            return signatures.contains(initializer_key(type.nominal,field));
        });
        for (std::size_t i=0;i<type.elements.size();++i) {
            const auto& field=type.elements[i];
            const auto& key=schema.fields.at(i).key;
            // The CSV header plan is in declaration order. Retain the wire name
            // for diagnostics, but use the constant slot for every data row.
            std::vector<Expr> lookup_args{doc,{ExprKind::Literal,{},{},Value::blob(Type::text(),key),site}};
            if (csv) lookup_args.push_back({ExprKind::Literal,{},{},Value::integer(Type::natural(64),llvm::APInt(64,i)),site});
            const auto& name=type.fields[i];
            auto init=signatures.find(initializer_key(type.nominal,name));
            auto local="<decoded field "+name+">";
            if (init==signatures.end()) {
                bool optional=json_option(field);
                auto read=propagate(call(optional?"optional_field":"required_field",
                    std::move(lookup_args),{optional?field.type_arguments.front():field}));
                if (!defaults) {
                    fields.push_back(std::move(read));
                    continue;
                }
                def.body.push_back({StmtKind::Val,local,{},{std::move(read)},{},{},site});
            } else {
                // Missing and explicit null are distinct, including Option[T].
                // Only the missing arm invokes the normal constructor helper.
                auto lookup=call(csv?"field_cell":"field_document",std::move(lookup_args));
                Stmt select{StmtKind::Match,local,{},{std::move(lookup)},{},{},site};
                select.match_mode=MatchMode::Val;
                MatchPattern some{PatternKind::Constructor,"Some",{},{},{},{},false,true,site};
                some.children.push_back({PatternKind::Capture,"<decoded child>",{},{},{},{},false,false,site});
                Expr child{ExprKind::Name,{},"<decoded child>",{},site};
                auto read=propagate(call(csv?"from_cell":"from_document",{std::move(child)},{field}));
                Stmt present{StmtKind::Evaluate,{},{},{std::move(read)},{},{},site};
                select.cases.push_back({std::move(some),{},{std::move(present)},site});
                std::vector<Expr> args;
                for (const auto& prior:init->second.names)
                    args.push_back({ExprKind::Name,{},locals.at(prior),{},site});
                auto fallback=call(init->first,std::move(args),type.type_arguments);
                MatchPattern none{PatternKind::Constructor,"None",{},{},{},{},false,false,site};
                Stmt absent{StmtKind::Evaluate,{},{},{std::move(fallback)},{},{},site};
                select.cases.push_back({std::move(none),{},{std::move(absent)},site});
                def.body.push_back(std::move(select));
            }
            locals.emplace(name,local);
            fields.push_back({ExprKind::Name,{},std::move(local),{},site});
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

// Look up explicit type arguments before substitution. Never infer a
// symbolic dependency just because two concrete types happen to be equal.
template<class Visit>
static void template_statements(const Definition& caller,Visit visit) {
    std::vector<const Stmt*> statements;
    for (const auto& stmt:caller.body) statements.push_back(&stmt);
    while (!statements.empty()) {
        auto* stmt=statements.back();
        statements.pop_back();
        for (const auto& child:stmt->body) statements.push_back(&child);
        for (const auto& child:stmt->alternate) statements.push_back(&child);
        for (const auto& arm:stmt->cases)
            for (const auto& child:arm.body) statements.push_back(&child);
        visit(*stmt);
    }
}
static const Expr* explicit_call(const Definition& caller,const Span& at) {
    std::vector<const Expr*> expressions;
    template_statements(caller,[&](const Stmt& stmt) {
        for (const auto& expr:stmt.expressions) expressions.push_back(&expr);
    });
    const Expr* result=nullptr;
    while (!expressions.empty()) {
        auto* expr=expressions.back();
        expressions.pop_back();
        if (expr->kind==ExprKind::Call && expr->span==at && !expr->specialization.empty()) {
            if (result) return nullptr;
            result=expr;
        }
        for (const auto& child:expr->args) expressions.push_back(&child);
    }
    return result;
}

// Follow actual requests backwards. A parameter must return to the same
// slot through at least one proper type constructor. Swaps and resets to
// a concrete type therefore cannot establish growth.
static void check_specialization_growth(const PreparedProgram& program,const SpecializationRequest& request,
                                        std::string_view key,std::size_t work) {
    if (!request.caller || (!request.explicit_types && request.flows.empty())) return;
    auto prefix=specialization_prefix(request.function);
    auto first=program.instantiated.lower_bound(prefix);
    if (first==program.instantiated.end() || !first->first.starts_with(prefix)) return;
    // This is an optional proof. Dense parameter relations may cost more
    // than expansion itself. Fall back to the regular worklist in that case.
    struct Path { bool grows{}; const Span* initializer{}; };
    using Slots=std::map<std::pair<unsigned,unsigned>,Path>;
    Slots paths;
    for (unsigned i=0;i<request.arguments.size();++i) paths[{i,i}]={};
    auto* step=&request;
    while (step->caller && (step->explicit_types || !step->flows.empty()) && !paths.empty() && work) {
        auto previous=program.instantiated.find(*step->caller);
        if (previous==program.instantiated.end()) return;
        const auto& parent=previous->second;
        const auto& source=program.templates.at(parent.function);
        const auto& target=program.templates.at(step->function);
        if (source.owner_parameters || target.owner_parameters) return;
        Slots next;
        auto transfer=[&](unsigned slot,const Type& type,bool wrapped,const Span* initializer=nullptr) {
            llvm::SmallVector<const Type*,8> pending{&type};
            while (!pending.empty()) {
                if (!work) return;
                --work;
                auto* node=pending.pop_back_val();
                if (node->kind==TypeKind::GenericParam) {
                    for (auto it=paths.lower_bound({slot,0});it!=paths.end() && it->first.first==slot;++it) {
                        if (!work) return;
                        --work;
                        auto& path=next[{node->bits,it->first.second}];
                        path.grows|=it->second.grows || wrapped || node!=&type;
                        if (!path.initializer) path.initializer=initializer?initializer:it->second.initializer;
                    }
                }
                for (const auto& child:node->elements) pending.push_back(&child);
                for (const auto& child:node->type_arguments) pending.push_back(&child);
            }
        };
        if (step->explicit_types) {
            auto* call=explicit_call(source,step->span);
            if (!call || call->specialization.size()!=step->arguments.size()) return;
            for (unsigned i=0;i<call->specialization.size();++i)
                transfer(i,call->specialization[i],false);
        } else {
            using Site=std::tuple<std::string_view,std::uint64_t,std::uint64_t>;
            auto site=[](const Span& s)->Site{return {s.file,s.begin,s.end};};
            std::map<Site,const Type*> annotations;
            if (std::ranges::any_of(step->flows,[](const auto& flow){return !flow.local;}))
                template_statements(source,[&](const Stmt& stmt) {
                    if (!stmt.annotation || (stmt.kind!=StmtKind::Val && stmt.kind!=StmtKind::Var)) return;
                    auto [it,added]=annotations.emplace(site(stmt.span),&*stmt.annotation);
                    if (!added) it->second=nullptr;
                });
            for (const auto& flow:step->flows) {
                if (flow.parameter>=target.parameters.size()) continue;
                const auto& type=target.parameters[flow.parameter].type;
                if (type.kind!=TypeKind::GenericParam) continue;
                const auto* at=flow.initializer?&*flow.initializer:nullptr;
                if (flow.local) {
                    if (*flow.local<source.parameters.size())
                        transfer(type.bits,source.parameters[*flow.local].type,flow.wrapped,at);
                } else if (at) {
                    auto found=annotations.find(site(*at));
                    if (found!=annotations.end() && found->second)
                        transfer(type.bits,*found->second,flow.wrapped,
                                 found->second->kind==TypeKind::GenericParam?nullptr:at);
                }
            }
        }
        if (parent.function==request.function) {
            for (const auto& [slots,path]:next) {
                if (!path.grows || slots.first!=slots.second || slots.first>=source.generic_parameters.size()) continue;
                const auto& parameter=source.generic_parameters[slots.first];
                auto change="type parameter '"+parameter.name+"' grows on each cycle";
                // Keep a deeply nested specialization out of the diagnostic.
                if (key.size()<=128 && step->caller->size()<=128 &&
                    key.find("::[#")==std::string_view::npos && step->caller->find("::[#")==std::string::npos) {
                    const auto& from=parent.arguments.at(slots.first);
                    const auto& to=request.arguments.at(slots.first);
                    change+=" ("+from.display()+" to "+to.display()+")";
                }
                std::vector<RelatedSpan> notes{{"keep '"+parameter.name+"' stable across recursive calls",parameter.span}};
                if (path.initializer) notes.push_back({"the local type grows here",*path.initializer});
                if (step!=&request) notes.push_back({"recursive call chain starts here",step->span});
                notes.push_back({"earlier specialization requested here",parent.span});
                fail("E_LIMIT",change+", producing infinitely many distinct specializations of "+request.function,
                     request.span,std::move(notes));
            }
        }
        paths=std::move(next);
        step=&parent;
    }
}

void PreparedProgram::request(Specializations pending,const Limits& limits) {
    auto agree=[&](const TypeArguments& registered,const TypeArguments& supplied) {
        if (&registered.values()==&supplied.values()) return true;
        if (registered.size()!=supplied.size()) return false;
        // Remember only the most recent equal peer for each registered
        // list. Neither key nor value keeps discarded type trees alive.
        auto owner=registered.storage();
        auto prior=equal_arguments.find(owner);
        if (prior!=equal_arguments.end() && prior->second.lock().get()==&supplied.values()) return true;
        if (registered!=supplied) return false;
        equal_arguments.insert_or_assign(owner,supplied.storage());
        return true;
    };
    // Effect-bounded interfaces require proof for the concrete method even
    // if the generic body never calls it. Schedule that specialization
    // in the same bounded demand worklist, not recursive compilation.
    auto effect_proof=[&](const BoundMethod& method,EffectMask upper,const Span& span) {
        record_effect_proof(method,upper,span,effect_requirements,pending,limits);
    };
    while (!pending.empty()) {
        auto item=pending.extract(pending.begin());
        const auto& name=item.key();
        const auto& request=item.mapped();
        if (auto existing=instantiated.find(name);existing!=instantiated.end()) {
            if (existing->second.function!=request.function || !agree(existing->second.arguments,request.arguments))
                fail("E_HIR","inconsistent generic specialization identity",request.span);
            continue;
        }
        if (instantiated.size()>=limits.specializations)
            fail("E_LIMIT","generic function specialization count exceeds implementation budget",request.span);
        auto source=templates.find(request.function);
        if (source==templates.end() || source->second.generic_parameters.size()!=request.arguments.size() ||
            name!=specialization_name(request.function,request.arguments.values()) || signatures.contains(name))
            fail("E_HIR","invalid generic specialization request",request.span);
        for (const auto& arg:request.arguments) check_type(arg,limits,request.span);
        check_specialization_growth(*this,request,name,limits.specialization_nodes);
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
                std::vector<InferenceSlot> inferred(rule.parameters);
                bool matches=true;
                for (std::size_t i=0;i<request.arguments.size() && matches;++i)
                    matches=infer_type(rule.argument_patterns[i],request.arguments[i],inferred);
                if (matches && std::all_of(inferred.begin(),inferred.end(),[](const auto& arg){return arg.has_value();})) {
                    std::vector<Type> arguments;
                    for (auto& arg:inferred) arguments.push_back(arg.take());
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
                require_conformance(signatures,request.arguments[i],instantiate_interface(interface_type(constraint),request.arguments.values(),limits,request.span),limits,request.span,conformance_work,
                    [](const std::string&,const Signature&){},effect_proof);
        try {
            auto expansion=InstanceExpansion(request.arguments.values(),limits,specialization_nodes,request.span);
            const auto& pattern=source->second;
            auto def=[&] {
                if (pattern.derive_data==Definition::DataDerivation::Document)
                    return expansion.expand(json_document_encoder(pattern,request.arguments.at(0),serialized_fields,request.span),name);
                if (pattern.derive_data==Definition::DataDerivation::UpdateRequest) {
                    check_json_type(request.arguments.at(0),serialized_fields,request.span);
                    check_json_target(request.arguments.at(0),deserialized_fields,request.span);
                }
                if (pattern.derive_data==Definition::DataDerivation::Encode)
                    return expansion.expand(json_encoder(pattern,request.arguments.at(0),serialized_fields,request.span),name);
                // Validate wrappers at the user's call site, before forwarding
                // to encode, deserialize or from_document inside the library.
                if (pattern.derive_data==Definition::DataDerivation::EncodeRequest)
                    check_json_type(request.arguments.at(0),serialized_fields,request.span);
                if (pattern.derive_data==Definition::DataDerivation::DecodeRequest)
                    check_json_target(request.arguments.at(0),deserialized_fields,request.span);
                if (pattern.derive_data==Definition::DataDerivation::CsvWriteRequest)
                    check_csv_target(request.arguments.at(0),serialized_fields,request.span,true);
                if (pattern.derive_data==Definition::DataDerivation::CsvNames ||
                    pattern.derive_data==Definition::DataDerivation::CsvValues)
                    return expansion.expand(csv_encoder(pattern,request.arguments.at(0),serialized_fields,request.span),name);
                if (pattern.derive_data==Definition::DataDerivation::CsvRequest)
                    check_csv_target(request.arguments.at(0),deserialized_fields,request.span);
                if (pattern.derive_data==Definition::DataDerivation::Decode ||
                    pattern.derive_data==Definition::DataDerivation::CsvHeader ||
                    pattern.derive_data==Definition::DataDerivation::CsvRow ||
                    pattern.derive_data==Definition::DataDerivation::CsvCell)
                    return expansion.expand(data_decoder(pattern,request.arguments.at(0),signatures,deserialized_fields,request.span),name);
                if (!request.arguments.empty()) {
                    if (auto fast=indexed_skip_prefix(pattern,request.arguments.at(0)))
                        return expansion.expand(*fast,name);
                }
                return expansion.expand(pattern,name);
            }();
            signatures.emplace(name,signature(def,limits));
            functions.push_back(std::move(def));
            instantiated.emplace(name,request);
        } catch (const Diagnostic& d) {
            auto related=d.related;
            // On repeated expansion a fully printed type can bury the
            // responsible call under thousands of nested type names.
            std::size_t prior=0;
            if (d.code=="E_LIMIT")
                for (const auto& [_,instance]:instantiated)
                    if (instance.function==request.function && instance.span==request.span) ++prior;
            if (prior)
                related.push_back({std::to_string(prior)+" distinct specializations of "+request.function+
                    " already expanded at this call; check whether recursive calls keep changing type arguments",request.span});
            else related.push_back({"instantiation of "+instance_label(name),request.span});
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
// Follow the first demand for each instance in this build. A cached library
// body can be reused at another user site, so retain names, never that site.
static const Span* library_call_site(const PreparedProgram& program,const SpecializationRequest& first) {
    auto* step=&first;
    for (auto remaining=program.instantiated.size();remaining;--remaining) {
        if (!step->span.file.starts_with("<std."))
            return step->span.file.empty()?nullptr:&step->span;
        if (!step->caller) break;
        auto parent=program.instantiated.find(*step->caller);
        if (parent==program.instantiated.end()) break;
        step=&parent->second;
    }
    return nullptr;
}
static std::string iterator_result_hint(const Definition& definition) {
    if (!definition.parameters.empty()) {
        const auto& cursor=definition.parameters.front().type;
        const bool checked=cursor.nominal=="std::iter::TryScanCursor";
        if ((checked || cursor.nominal=="std::iter::ScanCursor") && cursor.type_arguments.size()>=3) {
            if (cursor.type_arguments[2].contains_result())
                return "an empty source can discard the initial Result; handle it before starting the scan";
            if (checked && cursor.type_arguments[0].contains_result())
                return "iter.try_scan stops at the first error and may discard pending input Results; "
                       "produce them lazily with iter.map or handle all inputs before scanning";
        }
    }
    return "this iteration may discard an unhandled Result; handle each Result before skipping or stopping early";
}
static std::string list_result_hint(const SpecializationRequest& request) {
    const auto& fn=request.function;
    // try_map can lose results in two places: the unvisited input and the
    // successful outputs accumulated before a later transform fails.
    if (fn=="std::list::try_map" && request.arguments.size()>1 && request.arguments[1].contains_result())
        return "if list.try_map fails, earlier outputs containing a Result are lost; "
               "handle the nested Result inside the transform";
    const bool limited=fn=="std::list::collect_up_to";
    if (limited || fn=="std::list::try_map" || fn=="std::list::try_fold" ||
        fn=="std::list::find" || fn=="std::list::any" || fn=="std::list::all") {
        auto hint="list."+fn.substr(fn.rfind("::")+2)+" may stop before handling all input Results";
        const auto item=limited?2u:0u; // collect_up_to[S, C, T] vs. list functions with T first
        if (request.arguments.size()>item && request.arguments[item].is_result())
            hint+="; use std.result.partition on the input to keep all values and errors";
        else
            hint+="; handle the Results in each input before stopping early";
        return hint;
    }
    return {};
}
static ResolvedFunction resolve_instance(const PreparedProgram& program,std::size_t index,Limits limits,ArgumentMemo* memo) {
    const auto& definition=program.functions.at(index);
    try {
        auto body=resolve_scoped(definition,program.signatures,limits,program.namespaces.get(),memo,&program.callback_bounds);
        if (definition.span.file.starts_with("<std.") && !body.specializations.empty()) {
            // Iterator protocol calls have no argument-flow proof, but they
            // still belong to the same diagnostic chain as ordinary calls.
            std::shared_ptr<const std::string> caller;
            for (auto& [_,request]:body.specializations) if (!request.caller) {
                if (!caller) caller=std::make_shared<const std::string>(definition.name);
                request.caller=caller;
            }
        }
        return body;
    } catch (const NeedResult&) {
        throw;
    } catch (const Diagnostic& d) {
        auto instance=program.instantiated.find(definition.name);
        if (instance==program.instantiated.end()) throw;
        auto related=d.related;
        if (d.code=="E_MUST_USE" && (d.span.file=="<std.iter>" || d.span.file=="<std.list>")) {
            const auto& request=instance->second;
            if (auto* site=library_call_site(program,request)) {
                auto hint=d.span.file=="<std.iter>"?iterator_result_hint(definition):list_result_hint(request);
                related.insert(related.begin(),{hint.empty()?"inside std.list":d.what(),d.span});
                if (site!=&request.span)
                    related.push_back({"iterator requested here",request.span});
                throw Diagnostic(d.code,hint.empty()?d.what():std::move(hint),*site,std::move(related));
            }
        }
        related.push_back({"instantiation of "+instance_label(definition.name),instance->second.span});
        throw Diagnostic(d.code,d.what(),d.span,std::move(related));
    }
}
ResolvedFunction resolve_instance(const PreparedProgram& program,std::size_t index,Limits limits) {
    return resolve_instance(program,index,limits,nullptr);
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
                body=resolve_instance(program,i,limits,&argument_memo);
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
                    exposed_children(type,found!=symbols.end(),[&](const Type& child){self(self,child);});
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
                                      std::vector<Local>* bindings,std::vector<CellAlias>* aliases) {
    if (auto node=deferred.extract(index);node) {
        auto& bundle=node.mapped();
        for (auto& fn:bundle.functions) output.push_back(std::move(fn));
        return std::move(bundle.inputs);
    }
    if (!root_body) root_body=resolve_instance(program,index,limits,&argument_memo);
    if (aliases && root_body->cell_output) *aliases=std::move(root_body->cell_output->aliases);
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
    return detail::infer_callbacks([&](const auto& bounds) {
        PreparedProgram ready{definitions,collect_signatures(definitions,limits)};
        ready.callback_bounds=bounds;
        return compile_prepared(std::move(ready),limits);
    });
}
std::string interface_help_type(const Type& type,const InterfaceDefinition& owner) {
    Signature labels;
    labels.type_parameters.push_back("Self");
    for (const auto& param:owner.generic_parameters) labels.type_parameters.push_back(param.name);
    return display_pattern(type,&labels,owner.span);
}
Type alias_help_type(const Type& resolved,const AliasDefinition& alias) {
    // Restore the source parameter names only for display. A help query
    // must not specialize a program or impose extra work on normal builds.
    std::vector<Type> labels;
    for (const auto& param:alias.generic_parameters) labels.push_back(Type::named(param.name));
    std::size_t nodes=0;
    return substitute(resolved,labels,1,nodes,alias.span);
}
PreparedProgram prepare(const Program& program,Limits limits,std::span<const Parameter> retained,ReplTypes* repl) {
    const auto capacity=compiler_stack::type_capacity();
    return compiler_stack::run([&]{
        compiler_stack::TypeScope scope(capacity);
        return TypeResolver(program,limits).run(program,retained,repl);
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
    auto verified=detail::infer_callbacks([&](const auto& bounds) {
        auto draft=api;
        auto ready=compiler_stack::run([&] {
            compiler_stack::TypeScope scope(capacity);
            auto scratch=api;
            auto prepared=TypeResolver(program,limits,&scratch).run(program);
            draft=std::move(scratch);
            return prepared;
        });
        ready.callback_bounds=bounds;
        auto result=compile_prepared(std::move(ready),limits,&draft);
        api=std::move(draft);
        return result;
    });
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
VerifiedModule compile_owned(Program program,Limits limits) {
    return compile(program,limits);
}
VerifiedModule compile(const Program& program,Limits limits) {
    return detail::infer_callbacks([&](const auto& bounds) {
        auto ready=prepare(program,limits);
        ready.callback_bounds=bounds;
        return compile_prepared(std::move(ready),limits);
    });
}
} // namespace lang::hir
