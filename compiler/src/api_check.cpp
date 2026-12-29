#include "symbol_display.hpp"
#include "public_api.hpp"
#include "return_inference.hpp"
#include <ostream>
#include <set>

namespace lang::hir {
namespace {
std::string describe_result(const Type& result) {
    if (pending_result(result))
        return "Result["+result.type_arguments.front().display()+", inferred per specialization]";
    return result.display();
}
std::string display(std::string name) {
    name=display_symbol(name);
    if (name.starts_with("<method:")) {
        auto end=name.find('>');
        if (end!=std::string::npos) return name.substr(8,end-8)+name.substr(end+1);
    }
    return name;
}
std::set<std::string> module_fields(const PublicApi::Item& item) {
    std::set<std::string> fields;
    for (const auto& attribute:item.attributes)
        if (attribute.starts_with("private ")) fields.insert(attribute.substr(8));
    return fields;
}
bool callable(const PublicApi::Item& item) {
    return item.kind=="specialization" || item.kind=="function" || item.kind=="method" || item.kind=="associated function" ||
           item.kind=="requirement";
}
}

// The direction is old client -> new library. A syntactic contract delta
// may need human review even when the new implementation is well typed.
int ApiComparison::finish(const PublicApi& before,const PublicApi& after,std::ostream& out) {
    if (before.exports.empty()) throw Diagnostic("E_API","baseline module has no public declarations");
    if (before.module!=after.module) {
        breaking=true;
        out<<"BREAK module changed from "<<before.module<<" to "<<after.module<<"\n";
        return 3;
    }
    compare_items(before,after,out,false);
    if (invalid) return 1;
    if (breaking) return 3;
    if (review) return 4;
    out<<"OK: checked "<<before.exports.size()<<" public declarations in "<<before.module<<"\n";
    return 0;
}

void ApiComparison::compare_client(const PublicApi& before,const PublicApi& after,std::ostream& out) {
    // Specialization names are local to this pair of client graphs. Clients
    // may use the same module and type names with different definitions.
    compare_items(before,after,out,true);
    for (const auto& key:before.exercised)
        if (after.exercised.contains(key)) exercised.insert(key);
    out<<"CLIENT checked "<<before.instances<<" baseline specializations and "<<after.instances<<" candidate specializations\n";
}

void ApiComparison::compare_items(const PublicApi& before,const PublicApi& after,std::ostream& out,bool instances) {
    for (const auto& [key,old]:before.items) {
        if ((old.kind=="specialization")!=instances) continue;
        auto issue=[&](bool definite,const std::string& reason) {
            if (definite) breaking=true;
            else review=true;
            out<<(definite?"BREAK ":"REVIEW ")<<display(key)<<"  "<<reason<<"\n";
        };
        auto found=after.items.find(key);
        if (found==after.items.end()) {
            issue(true,"removed public "+old.kind);
            continue;
        }
        const auto& next=found->second;
        if (old.kind!=next.kind) {
            issue(true,"changed declaration from "+old.kind+" to "+next.kind);
            continue;
        }
        const auto& a=old.signature;
        const auto& b=next.signature;
        if (a.type_parameters.size()!=b.type_parameters.size() || a.owner_parameters!=b.owner_parameters)
            issue(true,"changed generic arity");
        if (a.constraints!=b.constraints || old.parents!=next.parents || a.owner_target!=b.owner_target)
            issue(false,"changed generic constraints, owner or parent interfaces");
        // Visibility can change while the concrete type stays identical.
        const auto hidden_before=module_fields(old);
        const auto hidden_after=module_fields(next);
        for (const auto& field:hidden_after)
            if (!hidden_before.contains(field) && a.result.fields==b.result.fields)
                issue(true,"field "+field+" became module-only");
        if (a.result!=b.result) {
            const auto& left=a.result;
            const auto& right=b.result;
            if (old.kind=="struct" || old.kind=="enum") {
                const bool enumeration=old.kind=="enum";
                if (left.fields!=right.fields) {
                    issue(true,enumeration?"changed enum variants or their order":"changed struct fields or their order");
                } else {
                    for (std::size_t i=0;i<left.fields.size();++i) {
                        if (!enumeration && hidden_before.contains(left.fields[i]) && hidden_after.contains(left.fields[i])) {
                            if (left.elements[i]!=right.elements[i] || left.mutable_fields[i]!=right.mutable_fields[i])
                                issue(false,"changed module-only field representation");
                            continue;
                        }
                        auto label=(enumeration?"variant ":"field ")+left.fields[i];
                        if (left.elements[i]!=right.elements[i]) {
                            auto x=left.elements[i].display(),y=right.elements[i].display();
                            if (x==y) issue(false,label+" has a changed type definition");
                            else issue(true,label+" changed from "+x+" to "+y);
                        }
                        if (enumeration && left.variant_fields[i]!=right.variant_fields[i])
                            issue(true,label+" changed parameter names");
                        if (!enumeration && left.mutable_fields[i]!=right.mutable_fields[i])
                            issue(left.mutable_fields[i],label+" changed mutability");
                    }
                }
                if (left.invariants!=right.invariants) issue(false,"changed struct invariants");
            } else {
                auto from=describe_result(left),to=describe_result(right);
                if ((pending_result(left) || pending_result(right)) && left.is_result() && right.is_result() &&
                    left.type_arguments[0]==right.type_arguments[0]) issue(false,"result needs specialization comparison");
                else if (from==to) issue(false,"changed definition of "+from);
                else issue(true,(callable(old)?"result changed from ":"type changed from ")+from+" to "+to);
            }
        }
        if (old.kind=="constant" && a.constant!=b.constant) issue(false,"changed constant value");
        if (old.attributes!=next.attributes) issue(false,"changed ownership, visibility or serialization");
        if (old.defaults!=next.defaults) {
            bool removed=false;
            for (const auto& [field,_]:old.defaults) if (!next.defaults.contains(field)) {
                issue(true,std::string("removed default for ")+(callable(old)?"parameter ":"field ")+field);
                removed=true;
            }
            if (!removed) issue(false,callable(old)?"changed parameter defaults":"changed field defaults");
        }
        if (!callable(old)) continue;
        if (a.names.size()==b.names.size() && a.names!=b.names) issue(true,"changed parameter names");
        if (a.modes!=b.modes || a.receiver!=b.receiver) issue(true,"changed parameter passing modes");
        if (a.parameters.size()==b.parameters.size()) {
            for (std::size_t i=0;i<a.parameters.size();++i) if (a.parameters[i]!=b.parameters[i]) {
                auto from=a.parameters[i].display(),to=b.parameters[i].display();
                auto label="parameter "+std::to_string(i+1);
                if (from==to) issue(false,label+" has a changed type definition");
                else issue(true,label+" changed from "+from+" to "+to);
            }
        } else issue(true,"changed parameter count");
        if (a.preconditions!=b.preconditions || a.postconditions!=b.postconditions ||
            a.contract_domain!=b.contract_domain) issue(false,"changed requires or ensures");
        if (a.effect_upper!=b.effect_upper) {
            if (a.effect_upper && b.effect_upper && old.kind!="requirement") {
                if (*b.effect_upper & ~*a.effect_upper)
                    issue(true,"effects widened from "+effects_str(*a.effect_upper)+" to "+effects_str(*b.effect_upper));
                else out<<"NARROW "<<display(key)<<"  effects "<<effects_str(*b.effect_upper)<<"\n";
            } else issue(false,"changed effect contract");
        }
        if (old.kind!="requirement" && !a.type_parameters.empty() &&
            !exercised.contains(key) &&
            (!a.effect_upper || !b.effect_upper || pending_result(a.result) || pending_result(b.result)))
            issue(false,"generic result or effects depend on specialization");
    }
    for (const auto& [key,item]:after.items) if (!before.items.contains(key)) {
        if ((item.kind=="specialization")!=instances) continue;
        auto owner=key.substr(0,key.rfind('.'));
        if (item.kind=="requirement" && before.exports.contains(owner)) {
            breaking=true;
            out<<"BREAK "<<key<<"  added interface requirement\n";
        } else {
            if (!instances) added=true;
            out<<"ADD "<<display(key)<<"  "<<item.kind<<"\n";
        }
    }
}
}
