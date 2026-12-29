#pragma once
#include "lang/mir.hpp"
#include <string_view>
#include <set>

namespace lang {
// Largest suffix of a prefix marker that can also begin the suffix
// marker. Callers bound the comparison work or the marker lengths.
std::size_t marker_overlap(std::string_view head,std::string_view tail);

// Byte-producing proofs use symbolic sequence bounds, including generated
// headers whose nested fields are flattened into independent parameters.
inline constexpr unsigned max_byte_proof_inputs=32;

inline bool proof_list(const Type& type) {
    if (!type.is_list()) return false;
    const auto& item=type.sequence_element();
    if (item.is_integer()) return true;
    if (!item.is_product() || item.elements.empty() || item.elements.size()>16) return false;
    for (const auto& field:item.elements)
        if (!field.is_fixed_integer() || field.bits>4096) return false;
    return true;
}

// Constructed values only. Root parameters still require a symbolic domain.
inline bool proof_aggregate(const Type& type) {
    return type.is_product() || type.is_sum() ||
           (type.is_list() && (type.sequence_element().kind==TypeKind::Bytes ||
                               type.sequence_element().is_product()));
}

inline bool integer_option(const Type& type) {
    return type.type_arguments.size()==1 && type.type_arguments[0].is_fixed_integer() &&
           type==Type::option(type.type_arguments[0]);
}

inline bool integer_conversion_result(const Type& type) {
    return type.is_result() && type.type_arguments[0].is_fixed_integer() &&
           type.type_arguments[1]==Type::conversion_error();
}

enum class RangePredicate { None, All, Any };
RangePredicate range_predicate(const VerifiedModule& module,const Function& fn);
// Used exclusively by private header obligations. Each description
// maps the root parameters to (expected call arguments..., outcome).
struct HeaderCalls {
    const Function* child;
    std::vector<const Function*> descriptions;
};
// Request-local observations only. An unsuccessful symbolic attempt or
// a concrete proof must keep all byte-order dependencies.
struct ProofAccess {
    bool symbolic=false;
    std::set<const Instruction*> byte_order;
};
bool prove_induction(const VerifiedModule& module,const Function& fn,bool check_paths=false,
                     const HeaderCalls* calls=nullptr,std::vector<Value>* hint=nullptr,
                     ProofAccess* access=nullptr);
void prove_header_calls(const VerifiedModule& module,const Function& root,const HeaderCalls& calls,
                        ProofAccess* access=nullptr);

// Prove executable contracts of a single verified MIR function, or throw
// a diagnostic. No persisted proof state and no change to runtime checks.
std::string prove_contracts(const VerifiedModule& module,const Function& function,
                            ProofAccess* access=nullptr);

// Re-prove against this exact module and reverify the detached rewrite.
std::size_t elide_proven_ranges(VerifiedModule& module);
}
