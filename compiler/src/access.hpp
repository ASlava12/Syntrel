#pragma once
#include "lang/hir.hpp"

namespace lang::hir {
// A logical place is an existing root binding plus field/index traversal.
// Index expressions are kept as pointers into the immutable resolved HIR.
struct PlaceStep {
    std::optional<std::uint32_t> field;
    const Expression* index{};
    Span span;
};
struct Place {
    LocalId root;
    std::vector<PlaceStep> path;
    Span span;
};
inline std::optional<Place> expression_place(const Expression& e) {
    if (e.kind==ExprKind::Name && e.local) return Place{*e.local,{},e.span};
    if ((e.kind==ExprKind::Project || e.kind==ExprKind::Index) && !e.args.empty()) {
        // Text/Bytes indexing is a value operation, not a writable place.
        if (e.kind==ExprKind::Index && !e.args[0].type.is_collection()) return {};
        if (auto p=expression_place(e.args[0])) {
            p->path.push_back({e.kind==ExprKind::Project?e.index:std::nullopt,
                e.kind==ExprKind::Index?&e.args[1]:nullptr,e.span});
            p->span=e.span;return p;
        }
    }
    return {};
}
inline Place statement_place(const Statement& s) {
    Place p{*s.local,{},s.span};
    for (const auto& step:s.target_path)
        p.path.push_back({step.field,step.index?&*step.index:nullptr,step.span});
    return p;
}
// Exact literal indices are sufficient for the first disjointness proof.
// Unknown index expressions must be assumed to alias at that level;
// joint writeback compares their normalized slots when required.
inline std::optional<std::uint64_t> literal_index(const Expression& e) {
    if (e.kind!=ExprKind::Literal || !e.literal || !e.type.is_integer() ||
        (e.type.is_signed() && e.literal->bits.isNegative()) || e.literal->bits.getActiveBits()>64)
        return {};
    return e.literal->bits.getZExtValue();
}
// Only nominal invariants can observe a partially rebuilt row. Walk
// the type without recursing on potentially deep generic arguments.
inline bool needs_joint_writeback(const Type& collection) {
    std::vector<const Type*> pending{&collection.elements.at(0)};
    while (!pending.empty()) {
        auto* type=pending.back();
        pending.pop_back();
        if (!type->invariants.empty()) return true;
        for (const auto& child:type->elements) pending.push_back(&child);
    }
    return false;
}
inline std::string noncopyable_key(const std::string& owner) {
    return "<noncopyable:"+owner+">";
}
bool noncopyable_type(const Type&,const Span&,const Signatures&,Signatures& dependencies);
void require_writable(const Local&,const Place&);
void check_access(ResolvedFunction&,const Signatures&,Signatures& dependencies);
} // namespace lang::hir
