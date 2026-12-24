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
// in particular they cannot safely be grouped for simultaneous commits.
inline std::optional<std::uint64_t> literal_index(const Expression& e) {
    if (e.kind!=ExprKind::Literal || !e.literal || !e.type.is_integer() ||
        (e.type.is_signed() && e.literal->bits.isNegative()) || e.literal->bits.getActiveBits()>64)
        return {};
    return e.literal->bits.getZExtValue();
}
inline bool overlap(const Place& a,const Place& b) {
    if (a.root!=b.root) return false;
    for (std::size_t i=0;i<std::min(a.path.size(),b.path.size());++i) {
        const auto& x=a.path[i];const auto& y=b.path[i];
        if (x.field && y.field) {if (x.field!=y.field) return false;}
        else if (x.index && y.index) {
            auto xi=literal_index(*x.index),yi=literal_index(*y.index);
            if (!xi || !yi) return true;
            if (xi!=yi) return false;
        } else return true;
    }
    return true;
}
inline std::string noncopyable_key(const std::string& owner) {
    return "<noncopyable:"+owner+">";
}
void check_access(ResolvedFunction&,const Signatures&,Signatures& dependencies);
} // namespace lang::hir
