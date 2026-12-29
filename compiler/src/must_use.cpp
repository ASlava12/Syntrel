#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/SaveAndRestore.h>
#include "lang/hir.hpp"
#include "access.hpp"
#include "compiler_stack.hpp"
#include <algorithm>
#include <deque>
#include <set>
#include <map>

namespace lang::hir {
namespace {
// A result obligation belongs to a value, independently of its machine
// representation. Products are tracked field by field; a sum whose active
// variant is unknown is tracked as a unit until an exhaustive match.
using Path=std::vector<std::uint32_t>;
using Obligation=std::pair<LocalId,Path>;
// None and unknown Option both require the propagation exit.
enum class SumTag {Unknown,Ok,Err,Some};
bool option_type(const Type& type) {
    return type.is_sum() && type.nominal=="Option" && type.type_arguments.size()==1;
}
// Two coupled path properties: pending result obligations and bindings
// possibly moved on at least one reachable incoming path.
struct State {
    std::set<Obligation> pending;
    // A definite tag is separate from the obligation to handle its payload.
    std::map<LocalId,SumTag> tags;
    SumTag tag(LocalId id) const {
        auto it=tags.find(id);
        return it==tags.end()?SumTag::Unknown:it->second;
    }
    void remember(std::optional<LocalId> id,SumTag value) {
        if (!id) return;
        tags.erase(*id);
        if (value==SumTag::Unknown) return;
        // Each tag has its own budget. Exhaustion loses precision,
        // never a pending obligation.
        if (tags.size()>=16 && std::count_if(tags.begin(),tags.end(),
            [&](const auto& entry){return entry.second==value;})>=16) return;
        tags.emplace(*id,value);
    }
    // Named left operands remain unhandled until equality completes.
    // Keep them separate from a fresh Result written back by the RHS.
    std::set<Obligation> comparing;
    void abandon_comparisons() {
        for (const auto& p:comparing) pending_when.erase(p);
        pending.merge(comparing);
        comparing.clear();
    }
    std::map<LocalId,Span> moved;
    // One sufficient discriminator per possible move or obligation. A guard
    // means the entry can exist only on paths with that flag value.
    using Flag=std::pair<LocalId,bool>;
    std::map<LocalId,bool> known;
    // One bounded group of equal, otherwise unknown flags during replay.
    // Testing a member materializes the values and discharges the relation.
    static constexpr unsigned flag_limit=16;
    using Group=std::vector<LocalId>;
    bool track_equality=false;
    Group equal;
    bool member(LocalId id) const {
        return std::binary_search(equal.begin(),equal.end(),id);
    }
    void copied(LocalId dest,LocalId source) {
        if (!member(source)) equal={source};
        if (equal.size()<flag_limit)
            equal.insert(std::lower_bound(equal.begin(),equal.end(),dest),dest);
    }
    void detach(LocalId id) {
        if (equal.empty()) return;
        std::erase(equal,id);
        if (equal.size()==1) equal.clear();
    }
    bool agrees(const Group& group) const {
        if (std::includes(equal.begin(),equal.end(),group.begin(),group.end())) return true;
        auto it=known.find(group.front());
        return it!=known.end() && std::all_of(group.begin(),group.end(),
            [&](auto id){return knows({id,it->second});});
    }
    Group common_equality(const State& other) const {
        if (!equal.empty() && other.agrees(equal)) return equal;
        if (!other.equal.empty() && agrees(other.equal)) return other.equal;
        // Flags true together on one side and false together on the
        // other still agree after their individual values are lost.
        Group groups[2];
        for (auto [id,value]:known)
            if (other.knows({id,!value})) groups[value].push_back(id);
        auto& largest=groups[groups[1].size()>groups[0].size()];
        if (largest.size()<2) return {};
        return std::move(largest);
    }
    std::map<LocalId,Flag> moved_when;
    std::map<Obligation,Flag> pending_when;
    bool knows(Flag fact) const {
        auto it=known.find(fact.first);
        return it!=known.end() && it->second==fact.second;
    }
    void forget(LocalId id) {
        detach(id);
        known.erase(id);
        auto depends=[&](const auto& item){return item.second.first==id;};
        std::erase_if(moved_when,depends);
        std::erase_if(pending_when,depends);
    }
    void invert(LocalId id) {
        detach(id);
        if (auto it=known.find(id);it!=known.end()) it->second=!it->second;
        auto flip=[&](auto& guards) {
            for (auto& [key,fact]:guards)
                if (fact.first==id) fact.second=!fact.second;
        };
        flip(moved_when);
        flip(pending_when);
    }
    void reset(LocalId id) {
        tags.erase(id);
        moved.erase(id);
        moved_when.erase(id);
        forget(id);
    }
    void assume(LocalId id,bool value) {
        refine_flag(id,value);
        if (member(id)) {
            for (auto peer:equal) if (peer!=id) refine_flag(peer,value);
            equal.clear();
        }
    }
    void refine_flag(LocalId id,bool value) {
        // Bound path information on long chains without limiting user code.
        if (known.size()<flag_limit) known.emplace(id,value);
        auto refine=[&](auto& guards,auto& entries) {
            std::erase_if(guards,[&](const auto& item) {
                if (item.second.first!=id) return false;
                if (item.second.second!=value) entries.erase(item.first);
                return true;
            });
        };
        refine(moved_when,moved);
        refine(pending_when,pending);
    }
    void merge(const State& other) {
        std::erase_if(tags,[&](auto item){return other.tag(item.first)!=item.second;});
        auto distinct=[](const State& a,const State& b)->std::optional<Flag> {
            for (auto fact:a.known) if (!b.knows(fact)) return fact;
            return {};
        };
        auto left=distinct(*this,other),right=distinct(other,*this);
        auto combine=[&](auto& guards,const auto& incoming,const auto& a,const auto& b,auto key) {
            // Shared entries keep a condition only if both paths imply it.
            std::erase_if(guards,[&](const auto& item) {
                if (!b.contains(item.first) || other.knows(item.second)) return false;
                auto it=incoming.find(item.first);
                return it==incoming.end() || it->second!=item.second;
            });
            for (const auto& [id,fact]:incoming)
                if (!a.contains(id) || knows(fact)) guards.try_emplace(id,fact);
            if (left) for (const auto& entry:a)
                if (!b.contains(key(entry))) guards.try_emplace(key(entry),*left);
            if (right) for (const auto& entry:b)
                if (!a.contains(key(entry))) guards.try_emplace(key(entry),*right);
        };
        combine(moved_when,other.moved_when,moved,other.moved,[](const auto& pair){return pair.first;});
        combine(pending_when,other.pending_when,pending,other.pending,[](const auto& p)->const auto& {return p;});
        if (track_equality) equal=common_equality(other);
        std::erase_if(known,[&](const auto& fact){return !other.knows(fact);});
        pending.insert(other.pending.begin(),other.pending.end());
        comparing.insert(other.comparing.begin(),other.comparing.end());
        for (const auto& [id,span]:other.moved) moved.try_emplace(id,span);
    }
    friend bool operator==(const State&,const State&)=default;
};
using Maybe=std::optional<State>;
struct Flow { Maybe normal, breaks, continues; };
bool prefix(const Path& a,const Path& b) {
    return a.size()<=b.size() && std::equal(a.begin(),a.end(),b.begin());
}
void join(Maybe& into,const Maybe& from) {
    if (!from) return;
    if (!into) into=from;
    else into->merge(*from);
}
void join(Maybe& into,Maybe&& from) {
    if (!into) into=std::move(from);
    else if (from) into->merge(*from);
}
void join(Flow& into,const Flow& from) {
    join(into.normal,from.normal); join(into.breaks,from.breaks); join(into.continues,from.continues);
}
// Keep true and false exits separate until the consumer joins them.
// A missing exit means short-circuit evaluation cannot reach it.
struct Condition {
    Maybe yes, no;
    State combined() && {
        if (!yes) return std::move(*no);
        if (no) yes->merge(*no);
        return std::move(*yes);
    }
};
std::optional<Obligation> place(const Expression& e) {
    if (e.kind==ExprKind::Name && e.local) return Obligation{*e.local,{}};
    if ((e.kind==ExprKind::Project || e.kind==ExprKind::Field) && e.index && e.args.size()==1)
        if (auto p=place(e.args[0])) { p->second.push_back(*e.index); return p; }
    return {};
}
// Consume a fresh high bit for each independent choice. A run that
// reads only a prefix covers all suffixes, so skip them together.
struct Replay {
    static constexpr unsigned limit=8;
    unsigned bits;
    unsigned stride=limit;
    void split(State& state,LocalId id) {
        if (stride==1) return; // leave all further values unconstrained
        stride>>=1;
        state.assume(id,(bits&stride)!=0);
    }
};
class Checker {
    compiler_stack::Guard stack_;
    const ResolvedFunction& fn_;
    const Signatures& dependencies_;
    bool closing_;
    Replay* replay_;
    bool split_writes_=false;
    bool resource(const Type& type) const {
        if (type.kind!=TypeKind::Struct) return false;
        auto found=dependencies_.find(noncopyable_key(type.nominal));
        return found!=dependencies_.end() && found->second.resource_marker;
    }
    bool owns(const Type& type) const {
        llvm::SmallVector<const Type*,16> fields{&type};
        while (!fields.empty()) {
            auto* current=fields.pop_back_val();
            if (current->is_callable()) continue;
            if (resource(*current)) return true;
            for (auto it=current->elements.rbegin();it!=current->elements.rend();++it)
                fields.push_back(&*it);
        }
        return false;
    }
    bool obligated(const Type& type) const {return type.contains_result() || owns(type);}
    void no_discard(const Type& type,const Span& at) const {
        if (owns(type)) throw Diagnostic("E_RESOURCE","cannot discard an owned resource; close or transfer it",at);
    }
    void check_pattern(const TypedPattern& p) const {
        if (!owns(p.type) || p.kind==PatternKind::Capture) return;
        if (p.kind==PatternKind::Alternative) {
            for (const auto& child:p.children) check_pattern(child);
            return;
        }
        if (resource(p.type) || (p.kind!=PatternKind::Product && p.kind!=PatternKind::Constructor))
            throw Diagnostic("E_RESOURCE","bind the resource to a name for cleanup or transfer",p.span);
        const auto& fields=p.variant?p.type.elements.at(*p.variant).elements:p.type.elements;
        std::vector<bool> covered(fields.size());
        for (std::size_t i=0;i<p.children.size();++i) {
            covered.at(p.indices.at(i))=true;
            check_pattern(p.children[i]);
        }
        for (std::size_t i=0;i<fields.size();++i) if (!covered[i]) no_discard(fields[i],p.span);
    }
    // A loop may be revisited while an enclosing loop reaches its fixed
    // point. For a larger entry state the previous least fixed point is a
    // lower bound, never a completed answer. Replay the body even on a hit
    // so returns, cleanup and local do exits reach the current destinations.
    struct LoopSeed {State entry,header;};
    std::map<const Statement*,LoopSeed> loop_seeds_;
    State loop_header(const Statement& loop,const State& entry) const {
        auto header=entry;
        auto found=loop_seeds_.find(&loop);
        if (found==loop_seeds_.end()) return header;
        const auto& prior=found->second.entry;
        if (!std::includes(entry.pending.begin(),entry.pending.end(),prior.pending.begin(),prior.pending.end()))
            return header;
        for (const auto& [id,origin]:prior.moved) {
            auto now=entry.moved.find(id);
            if (now==entry.moved.end() || now->second!=origin) return header;
        }
        header.merge(found->second.header);
        return header;
    }
    void remember_loop(const Statement& loop,const State& entry,const State& header) {
        // The enclosing fixed point is the only consumer of these seeds.
        // Do not retain snapshots across independent top-level loops.
        if (loop_tails_.empty()) loop_seeds_.clear();
        else if (entry!=header) loop_seeds_.insert_or_assign(&loop,LoopSeed{entry,header});
    }
    // Cache one successful transfer per active lexical frame. The input
    // includes pending obligations and the exact origins of moved values.
    struct ExitCleanup {std::size_t actions; State before,after;};
    std::size_t cleanup_work_{},cleanup_nesting_{};
    std::vector<std::optional<LocalId>> loop_tails_;
    std::vector<std::size_t> loop_cleanup_depth_;
    struct CleanupScope {
        std::vector<LocalId> locals;
        std::vector<const Statement*> defers;
        std::optional<ExitCleanup> transfer{};
    };
    std::deque<CleanupScope> cleanup_;
    struct LocalExit {std::size_t depth,loops; Maybe paths; const Type& result; SumTag tag=SumTag::Unknown;};
    const Expression* evaluated_{};
    LocalExit* local_exit_{};
    struct ExitSite { const Span* span; const char* reason; };
    ExitSite exit_site_{};
    static SumTag sum_tag(const Expression& value,const State& state) {
        const bool option=option_type(value.type);
        if (!option && !value.type.is_result()) return SumTag::Unknown;
        auto* source=&value;
        while (source->kind==ExprKind::IdentityValue) source=&source->args.front();
        if (source->kind==ExprKind::VariantConstruct) {
            if (option) return source->index==1?SumTag::Some:SumTag::Unknown;
            if (source->index==0) return SumTag::Ok;
            if (source->index==1) return SumTag::Err;
        }
        if (source->kind==ExprKind::Name && source->local) return state.tag(*source->local);
        return SumTag::Unknown;
    }
    SumTag check_handoff(const Expression& value,const State& state) const {
        auto tag=sum_tag(value,state);
        if (tag==SumTag::Err || !value.type.is_result()) return tag;
        const bool protected_value=obligated(value.type.type_arguments[0]);
        if (!protected_value && !local_exit_) return tag;
        const auto depth=local_exit_?local_exit_->depth:0;
        for (auto i=cleanup_.size();i>depth;--i)
            for (const auto* action:cleanup_[i-1].defers)
                if (action->fallible_cleanup) {
                    if (protected_value)
                        throw Diagnostic("E_RESOURCE","close failure could discard an owned resource or unhandled Result in the success value",
                            value.span,{{"finish this context before preparing the success value",action->span}});
                    // A local return can arrive as Err after unwinding.
                    return SumTag::Unknown;
                }
        return tag;
    }
    void return_path(State& state,const Span& at,SumTag tag,std::optional<std::size_t> end={},const char* reason=nullptr) {
        // Only a loss at the exit itself gets this explanation. Diagnostics
        // inside a cleanup body still refer to that body's own operations.
        llvm::SaveAndRestore site(exit_site_,ExitSite{&at,reason});
        if (auto* exit=local_exit_) {
            unwind(state,exit->depth,at,true,end);
            // Scope cleanup checked lexical locals. Only loops entered
            // inside this boundary lose their unvisited elements.
            for (auto i=exit->loops;i<loop_tails_.size();++i) if (loop_tails_[i]) {
                Obligation tail{*loop_tails_[i],{}};
                if (state.pending.contains(tail)) lost(tail,at,"unhandled result on local return");
            }
            exit->tag=exit->paths && exit->tag!=tag?SumTag::Unknown:tag;
            join(exit->paths,Maybe{state});
        } else {
            unwind(state,0,at,true,end);
            postconditions(state);
            empty(state,at);
        }
    }
    void cleanup_tick(const Span& s) {
        // Deferred bodies can expand at every exit. Ordinary source visits
        // and fixed-point iteration no longer spend the expansion budget.
        if (cleanup_nesting_ && ++cleanup_work_>2000000)
            throw Diagnostic("E_LIMIT","defer cleanup expansion exceeds result analysis budget",s);
    }
    [[noreturn]] void lost(const Obligation& p,const Span& at,std::string message) const {
        const auto& local=fn_.locals.at(p.first);
        if (local.iteration_tail) {
            std::string reason="early exit may discard unvisited Result-bearing elements; complete the traversal";
            if (local.type.is_collection() && local.type.elements.front().is_result())
                reason+=" or use std.result.partition to keep all values and errors";
            throw Diagnostic("E_MUST_USE",std::move(reason),at,{{"Result-bearing iteration begins here",local.span}});
        }
        auto name=local.name;
        const Type* type=&local.type;
        for (auto i:p.second) {
            name+="."+(type->is_named_product()?type->fields.at(i):std::to_string(i));
            type=&type->elements.at(i);
        }
        if (owns(*type)) {
            if (local.name.starts_with("<block result ") && exit_site_.reason && exit_site_.span==&at)
                throw Diagnostic("E_RESOURCE",std::string("the resource produced by this block may be lost if ")+
                    exit_site_.reason+". Create the resource after the context closes",at);
            auto reason="resource '"+name+"' may be lost";
            if (exit_site_.reason && exit_site_.span==&at)
                reason+=std::string(" if ")+exit_site_.reason+
                    ". Use 'with' or register cleanup with 'defer' before this operation";
            else reason+="; use with, close it or transfer ownership";
            throw Diagnostic("E_RESOURCE",std::move(reason),at,{{"ownership acquired here",local.span}});
        }
        throw Diagnostic("E_MUST_USE",std::move(message)+": '"+name+"'; handle, transfer, or explicitly ignore the Result",
                         at,{{"result-bearing binding declared here",local.span}});
    }
    void available(const State& state,LocalId id,const Span& at) const {
        if (auto it=state.moved.find(id);it!=state.moved.end()) {
            const auto& name=fn_.locals.at(id).name;
            throw Diagnostic("E_MOVE","binding '"+name+"' may have been moved; initialize it before reading or lending it",at,
                {{"ownership transferred here",it->second},{"binding declared here",fn_.locals.at(id).span}});
        }
    }
    void empty(const State& state,const Span& at) const {
        for (const auto& pending:state.pending) {
            // The caller regains the final value of an inout place on
            // every ordinary return, including propagated Err.
            if (pending.first<fn_.signature.parameters.size() && fn_.signature.mode(pending.first)==ParameterMode::Inout)
                continue;
            lost(pending,at,"unhandled result on function exit");
        }
    }
    void clear(State& state,const Obligation& p) {
        auto erase=[&](auto& obligations) {
            auto it=obligations.lower_bound(p);
            while (it!=obligations.end() && it->first==p.first && prefix(p.second,it->second))
                it=obligations.erase(it);
        };
        auto it=state.pending_when.lower_bound(p);
        while (it!=state.pending_when.end() && it->first.first==p.first && prefix(p.second,it->first.second))
            it=state.pending_when.erase(it);
        erase(state.pending);
        if (!state.comparing.empty()) erase(state.comparing);
    }
    void add(State& state,LocalId id,const Type& type,Path& path) {
        if (!state.pending_when.empty()) state.pending_when.erase({id,path});
        if (resource(type)) state.pending.emplace(id,path);
        if (type.is_result() || ((type.is_sum() || type.is_distinct() || type.is_collection()) && obligated(type))) {
            state.pending.emplace(id,path);
        } else if (type.is_product()) {
            for (std::uint32_t i=0;i<type.elements.size();++i) {
                path.push_back(i); add(state,id,type.elements[i],path); path.pop_back();
            }
        }
    }
    void add(State& state,LocalId id) {
        state.reset(id);
        const auto& local=fn_.locals.at(id);
        if (local.iteration_tail) {state.pending.emplace(id,Path{});return;}
        // A named rest uses its backing array type even when every matching
        // alternative leaves an empty view. Only explicit elements own results.
        if (local.view && local.type.is_array() && !local.view->extents.empty() &&
            std::all_of(local.view->extents.begin(),local.view->extents.end(),[](auto n){return n==0;})) return;
        Path path; add(state,id,local.type,path);
    }
    void add(State& state,const ResolvedPattern& p) {
        if (p.local) add(state,*p.local);
        else if (p.elements.empty()) no_discard(p.type,p.span);
        for (const auto& child:p.elements) add(state,child);
    }
    std::optional<BoolCopy> call_copy(const Expression& e) const {
        if (!replay_ || e.kind!=ExprKind::Call) return {};
        auto it=dependencies_.find(e.callee);
        if (it==dependencies_.end() || !it->second.bool_copy) return {};
        auto copy=*it->second.bool_copy;
        if (!e.order.empty()) {
            copy.destination=e.order.at(copy.destination);
            copy.source=e.order.at(copy.source);
        }
        const auto& dest=e.args.at(copy.destination);
        if (dest.kind!=ExprKind::Name || !dest.local || e.mode(copy.destination)!=ParameterMode::Inout) return {};
        return copy;
    }
    static std::optional<bool> known_bool(const State& state,const Expression& rhs) {
        if (rhs.type!=Type::boolean()) return {};
        if (rhs.kind==ExprKind::Literal) return !rhs.literal->bits.isZero();
        if (rhs.kind!=ExprKind::Name || !rhs.local) return {};
        auto it=state.known.find(*rhs.local);
        if (it==state.known.end()) return {};
        return it->second;
    }
    void copy_bool(State& state,std::optional<LocalId> dest,const Expression& rhs) {
        if (!replay_ || !dest || rhs.type!=Type::boolean()) return;
        if (auto bit=known_bool(state,rhs)) state.assume(*dest,*bit);
        else if (rhs.kind==ExprKind::Name && rhs.local && rhs.local!=dest)
            state.copied(*dest,*rhs.local);
    }
    void bind(State& state,const Statement& s) {
        if (s.pattern) add(state,*s.pattern);
        else if (s.local) add(state,*s.local);
    }
    void assign(State& state,const Statement& s) {
        if (s.target_path.empty()) state.reset(*s.local);
        Obligation p{*s.local,{}};
        const auto* type=&fn_.locals.at(p.first).type;
        const Type* aggregate=nullptr;
        for (const auto& step:s.target_path) {
            if (step.index) {
                // Array obligations are tracked as an indivisible whole.
                if (!aggregate) aggregate=type;
                type=&type->elements.at(0);
            } else {
                if (!aggregate) p.second.push_back(*step.field);
                type=&type->elements.at(*step.field);
            }
        }
        // Editing a result-free leaf does not discard other Result fields.
        if (!obligated(*type)) return;
        auto it=state.pending.lower_bound(p);
        if (it!=state.pending.end() && it->first==p.first && prefix(p.second,it->second))
            lost(*it,s.span,"assignment would overwrite an unhandled result");
        add(state,p.first,aggregate?*aggregate:*type,p.second);
    }
    void fresh(const Expression& e,bool consume) const {
        if (!consume) no_discard(e.type,e.span);
        if (!consume && e.type.contains_result()) {
            std::string message="result-producing expression must be handled, transferred, or explicitly ignored";
            if (&e==evaluated_ && e.type.is_result()) {
                const auto& target=local_exit_?local_exit_->result:fn_.signature.result;
                const auto& error=e.type.type_arguments[1];
                const bool inferred=!local_exit_ && (fn_.implicit_script || fn_.cell_output);
                if (!cleanup_nesting_ && e.type.type_arguments[0]==Type::unit() &&
                    (inferred || (target.is_result() && target.type_arguments[1]==error)))
                    message+=". Append ? to propagate errors of type "+error.display()+" or handle them with match";
                else message+=". Handle Ok and Err with match";
            }
            throw Diagnostic("E_MUST_USE",std::move(message),e.span);
        }
    }
    // Arguments are evaluated in source order. A prepared value belongs to
    // the pending call/product until its last argument completes. Nested
    // calls inherit that obligation but cannot clear it on return.
    enum class Prepared { Argument, Comparison, List, Guard };
    struct Pending {
        const Expression* value{};
        Prepared kind{};
    } pending_argument_;
    void remember_argument(const Expression& arg) {
        if (owns(arg.type) || (!pending_argument_.value && arg.type.contains_result()))
            pending_argument_={&arg,Prepared::Argument};
    }
    void check_pending_argument(const Span& at) const {
        const auto [value,kind]=pending_argument_;
        if (!value) return;
        if (kind==Prepared::Comparison)
            throw Diagnostic("E_MUST_USE","a later '?' could discard the left Result before comparison",
                             at,{{"evaluate the fallible step before this Result",value->span}});
        if (kind==Prepared::List)
            throw Diagnostic("E_MUST_USE","separate result-bearing operands from a later '?' into explicitly handled steps",at);
        if (kind==Prepared::Guard)
            throw Diagnostic("E_MUST_USE","propagation in a guarded result match may discard the unmatched subject; handle it in the case body",at);
        if (owns(value->type))
            throw Diagnostic("E_RESOURCE","a later '?' could abandon an already transferred resource; evaluate the fallible argument first",
                             at,{{"ownership transferred here",value->span}});
        throw Diagnostic("E_MUST_USE","separate result-bearing arguments from a later '?' into explicitly handled steps",at,
                         {{"result prepared here",value->span}});
    }
    Condition condition(const Expression& e,State state) {
        stack_.check();
        if (e.kind==ExprKind::Name && e.local) {
            expression(e,state,false);
            auto id=*e.local;
            if (state.knows({id,true})) return {std::move(state),{}};
            if (state.knows({id,false})) return {{},std::move(state)};
            auto yes=state;
            yes.assume(id,true);
            state.assume(id,false);
            return {std::move(yes),std::move(state)};
        }
        if (e.kind==ExprKind::Literal) {
            cleanup_tick(e.span);
            if (e.literal->bits.isZero()) return {{},std::move(state)};
            return {std::move(state),{}};
        }
        if (e.kind==ExprKind::Not || e.kind==ExprKind::PrefixChain) {
            cleanup_tick(e.span);
            auto out=condition(e.args.front(),std::move(state));
            if (e.kind==ExprKind::Not || e.steps.size()%2) std::swap(out.yes,out.no);
            return out;
        }
        if ((e.kind==ExprKind::Equal || e.kind==ExprKind::NotEqual) &&
            e.args[0].type==Type::boolean() && e.args[1].type==Type::boolean()) {
            // A literal has no effects. Preserve both exits of the other
            // operand without evaluating it twice or reordering two calls.
            for (std::size_t i=0;i<2;++i) {
                const auto& literal=e.args[i];
                if (literal.kind!=ExprKind::Literal) continue;
                cleanup_tick(e.span);
                cleanup_tick(literal.span);
                auto out=condition(e.args[1-i],std::move(state));
                if (literal.literal->bits.isZero() != (e.kind==ExprKind::NotEqual))
                    std::swap(out.yes,out.no);
                return out;
            }
        }
        if (e.kind==ExprKind::Chain || e.kind==ExprKind::And || e.kind==ExprKind::Or) {
            cleanup_tick(e.span);
            const bool is_or=(e.kind==ExprKind::Chain?e.steps.front().kind:e.kind)==ExprKind::Or;
            Maybe next=std::move(state), stopped;
            for (const auto& term:e.args) {
                auto out=condition(term,std::move(*next));
                join(stopped,is_or?out.yes:out.no);
                next=std::move(is_or?out.no:out.yes);
                if (!next) break;
            }
            if (is_or) return {std::move(stopped),std::move(next)};
            return {std::move(next),std::move(stopped)};
        }
        if (e.kind==ExprKind::If) {
            cleanup_tick(e.span);
            auto test=condition(e.args[0],std::move(state));
            if (!test.yes) return condition(e.args[2],std::move(*test.no));
            auto out=condition(e.args[1],std::move(*test.yes));
            if (test.no) {
                auto other=condition(e.args[2],std::move(*test.no));
                join(out.yes,other.yes);
                join(out.no,other.no);
            }
            return out;
        }
        // Calls and other opaque terms execute once and may yield either value.
        expression(e,state,false);
        return {state,std::move(state)};
    }
    void task_inputs(const Expression& group,State& state,State* failure=nullptr) {
        llvm::SaveAndRestore restore(pending_argument_);
        const Expression* first_checked=nullptr;
        for (std::size_t i=0;i<group.args.size();++i) {
            const auto& job=group.args[i];
            for (std::size_t j=0;j<job.args.size();++j) {
                const auto& input=job.args[j];
                if (job.mode(j)==ParameterMode::Take && (owns(input.type) || input.type.contains_reader()))
                    throw Diagnostic("E_RESOURCE","a task may be cancelled before it can close a transferred resource",input.span);
            }
            if (owns(job.type))
                throw Diagnostic("E_RESOURCE","cannot transfer a resource through a task group",job.span);
            expression(job,state,true);
            remember_argument(job);
            // Joins are ordered. Only workers through the first checked
            // join are guaranteed to finish before a propagated Err.
            // Worker inputs can discharge obligations but cannot write
            // new ones back to parent bindings (no inout).
            if (failure && !first_checked && group.joins.propagates(i)) {
                first_checked=&job;
                failure->pending=state.pending;
                failure->pending.insert(state.comparing.begin(),state.comparing.end());
            }
        }
        if (!failure) return;
        if (!first_checked) {
            *failure=state;
            return;
        }
        // Every transfer occurs before the workers start. Copies can
        // still be handled in parent cleanup, moved inputs cannot.
        failure->moved=state.moved;
        for (const auto& [id,path]:failure->pending) {
            auto moved=state.moved.find(id);
            if (moved!=state.moved.end())
                throw Diagnostic("E_MUST_USE","an earlier join with ? may cancel this task before it handles '"+
                    fn_.locals.at(id).name+"'; use plain joins and propagate after the group",moved->second,
                    {{"earlier task with a checked join",first_checked->span},
                     {"result-bearing binding declared here",fn_.locals.at(id).span}});
        }
    }
    void expression(const Expression& e,State& state,bool consume) {
        stack_.check();
        if ((e.kind==ExprKind::Chain && e.type==Type::boolean()) ||
            e.kind==ExprKind::And || e.kind==ExprKind::Or) {
            state=condition(e,std::move(state)).combined();
            return;
        }
        cleanup_tick(e.span);
        if (auto p=place(e)) {
            available(state,p->first,e.span);
            if (consume) clear(state,*p);
            return;
        }
        if (auto p=expression_place(e)) {
            available(state,p->root,e.span);
            // Indexing copies an element, not the aggregate obligation.
            // Reading a result-free field below an indexed product does
            // not implicitly materialize a new pending Result.
            for (const auto& step:p->path) if (step.index) expression(*step.index,state,false);
            fresh(e,consume);return;
        }
        if ((e.kind==ExprKind::Add || e.kind==ExprKind::Chain) && e.type.is_list()) {
            expression(e.args[0],state,true);
            llvm::SaveAndRestore restore(pending_argument_);
            if (!pending_argument_.value && e.args[0].type.contains_result())
                pending_argument_={&e.args[0],Prepared::List};
            for (std::size_t i=1;i<e.args.size();++i) expression(e.args[i],state,true);
            fresh(e,consume);return;
        }
        switch (e.kind) {
        case ExprKind::Equal: case ExprKind::NotEqual: {
            const auto& left=e.args[0];
            const auto& right=e.args[1];
            // Comparing the complete outcome handles a plain Result. Equality
            // can short-circuit before examining nested errors or resources.
            const auto& type=left.type;
            const bool handles=type.is_result() && !owns(type) &&
                !type.type_arguments[0].contains_result() && !type.type_arguments[1].contains_result();
            // A later ? can exit before the comparison. Keep named places
            // pending on that path and reject an abandoned temporary.
            // An explicit Ok/Err constructs the expected outcome locally.
            auto named=handles?place(left):std::nullopt;
            expression(left,state,handles && !named);
            llvm::SaveAndRestore restore(pending_argument_);
            if (named) {
                state.pending_when.erase(*named);
                if (state.pending.erase(*named)) state.comparing.insert(*named);
            } else if (handles && left.kind!=ExprKind::VariantConstruct && !pending_argument_.value) {
                pending_argument_={&left,Prepared::Comparison};
            }
            expression(right,state,handles);
            if (named) state.comparing.erase(*named);
            return;
        }
        case ExprKind::CheckedEntry:
            expression(e.args[0],state,consume);return;
        case ExprKind::If: {
            auto test=condition(e.args[0],std::move(state));
            if (test.yes) expression(e.args[1],*test.yes,consume);
            if (test.no) expression(e.args[2],*test.no,consume);
            state=std::move(test).combined();
            return;
        }
        case ExprKind::MapLiteral:
            // Each helper consumes the previous partial map, including any
            // Result-bearing values. Only the complete map escapes.
            expression(e.args.front(),state,true);
            for (std::size_t i=1;i<e.args.size();++i) {
                add(state,*e.local);
                expression(e.args[i],state,i+1<e.args.size() || consume);
                state.reset(*e.local);
            }
            return;
        case ExprKind::Pipe: {
            expression(e.args[0],state,true);
            add(state,*e.local);
            expression(e.args[1],state,consume);
            auto pending=state.pending.lower_bound({*e.local,{}});
            if (pending!=state.pending.end() && pending->first==*e.local)
                lost(*pending,e.span,"pipeline stage did not handle its Result input");
            state.reset(*e.local);
            return;
        }
        case ExprKind::Propagate: {
            // A known Ok or Some removes only the outer failure edge. Its payload
            // can still move a binding, mutate a flag or propagate an error.
            const auto tag=sum_tag(e.args[0],state);
            if (tag==SumTag::Ok || tag==SumTag::Some) {
                expression(e.args[0],state,true);
                fresh(e,consume);
                return;
            }
            // Only reachable propagation edges can abandon prepared values.
            check_pending_argument(e.span);
            // A typed do returns to language code, where ownership can
            // still be transferred. A script or cell diagnostic cannot.
            if (!local_exit_ && (fn_.implicit_script || fn_.cell_output) && e.args[0].type.is_result()) {
                const auto& error=e.args[0].type.type_arguments[1];
                if (owns(error))
                    throw Diagnostic("E_RESOURCE","propagating "+error.str()+" would discard an owned resource; handle the error and close the resource",e.span);
            }
            // The Err or None edge executes currently registered cleanup. The
            // successful edge must not inherit those cleanup effects.
            State failure;
            if (e.args[0].kind==ExprKind::TaskScope) {
                cleanup_tick(e.args[0].span);
                task_inputs(e.args[0],state,&failure);
            } else {
                expression(e.args[0],state,true);
                failure=state;
            }
            failure.abandon_comparisons();
            return_path(failure,e.span,e.args[0].type.is_result()?SumTag::Err:SumTag::Unknown,{},"'?' exits here");
            fresh(e,consume);
            return;
        }
        case ExprKind::IdentityValue:
            if (e.mode(0)!=ParameterMode::Take) {expression(e.args[0],state,consume);return;}
            [[fallthrough]];
        case ExprKind::Call: case ExprKind::IndirectCall: case ExprKind::ListAppendInout: case ExprKind::ListInsertInout: case ExprKind::ListRemoveInout: {
            const auto copy=call_copy(e);
            std::optional<bool> snapshot;
            llvm::SaveAndRestore restore(pending_argument_);
            for (std::size_t i=0;i<e.args.size();++i) {
                const auto& arg=e.args[i];auto mode=e.mode(i);
                if (mode==ParameterMode::Take) {
                    // Preparation transfers ownership immediately. Even if
                    // a later argument propagates Err, cleanup sees this
                    // binding as moved, not restored by an uninvoked call.
                    expression(arg,state,true);
                    if (auto p=expression_place(arg)) {
                        if (!p->path.empty()) throw Diagnostic("E_INTERNAL","partial take passed access check",arg.span);
                        if (closing_ && p->root==0)
                            throw Diagnostic("E_RESOURCE","close cannot transfer its receiver again",arg.span);
                        state.moved.try_emplace(p->root,arg.span);
                    }
                } else if (mode!=ParameterMode::Value && mode!=ParameterMode::Share) {
                    if (auto p=expression_place(arg)) {
                        available(state,p->root,arg.span);
                        for (const auto& step:p->path) if (step.index) expression(*step.index,state,false);
                    } else expression(arg,state,false);
                } else expression(arg,state,true);
                // Snapshot the by-value input before later arguments can mutate it.
                if (copy && copy->source==i) snapshot=known_bool(state,arg);
                if (mode==ParameterMode::Value || mode==ParameterMode::Take) remember_argument(arg);
            }
            // Inout obligations remain at their source until invocation
            // actually happens. No early argument ? can silently lose one.
            // Without an interprocedural discharge summary the returned
            // value conservatively carries a fresh pending obligation.
            for (std::size_t i=0;i<e.args.size();++i) if (e.mode(i)==ParameterMode::Inout) {
                const auto& arg=e.args[i];
                if (arg.kind==ExprKind::Name && arg.local && arg.type==Type::boolean()) {
                    state.forget(*arg.local);
                    if (snapshot && copy->destination==i) state.assume(*arg.local,*snapshot);
                    else if (split_writes_ && !cleanup_nesting_) replay_->split(state,*arg.local);
                }
                // An inout Option can become None even if the payload
                // has no Result obligations to refresh below.
                if (arg.kind==ExprKind::Name && arg.local && option_type(arg.type))
                    state.tags.erase(*arg.local);
                if (!arg.type.contains_result()) continue;
                auto p=place(e.args[i]);
                if (!p) throw Diagnostic("E_MUST_USE","inout Result place is not statically trackable",e.args[i].span);
                state.tags.erase(p->first);
                add(state,p->first,e.args[i].type,p->second);
            }
            fresh(e,consume);return;
        }
        case ExprKind::TaskScope:
            task_inputs(e,state);
            break;
        case ExprKind::Construct: case ExprKind::VariantConstruct:
        case ExprKind::Tuple: case ExprKind::Record: case ExprKind::Array: case ExprKind::ArrayFill: case ExprKind::List: case ExprKind::ListAppend:
        case ExprKind::WrapDistinct: case ExprKind::UnwrapDistinct: case ExprKind::TryConstruct: {
            llvm::SaveAndRestore restore(pending_argument_);
            for (const auto& arg:e.args) {
                if (e.kind==ExprKind::TryConstruct && owns(arg.type))
                    throw Diagnostic("E_RESOURCE","cannot transfer a resource through a fallible constructor",arg.span);
                // A later ? could drop an already evaluated result temporary
                // before the enclosing call/product receives it.
                expression(arg,state,true);
                remember_argument(arg);
            }
            break;
        }
        default:
            for (const auto& arg:e.args) expression(arg,state,false);
            break;
        }
        fresh(e,consume);
    }
    static void pattern_ids(const ResolvedPattern& p,std::vector<LocalId>& ids) {
        if (p.local) ids.push_back(*p.local);
        for (const auto& child:p.elements) pattern_ids(child,ids);
    }
    static std::vector<LocalId> locals(const std::vector<Statement>& body) {
        std::vector<LocalId> ids;
        for (const auto& s:body) {
            if (s.scope_result) ids.push_back(*s.scope_result);
            if (s.kind==StmtKind::LocalBlock || s.kind==StmtKind::Val || s.kind==StmtKind::Var ||
                (s.kind==StmtKind::Match && (s.match_mode==MatchMode::Val || s.match_mode==MatchMode::Var))) {
                if (s.pattern) pattern_ids(*s.pattern,ids);
                else if (s.local) ids.push_back(*s.local);
            }
        }
        return ids;
    }
    Flow sequence(const std::vector<Statement>& body,State state) {
        Flow out{std::move(state),{},{}};
        for (const auto& s:body) {
            if (!out.normal) break;
            auto next=statement(s,std::move(*out.normal));
            out.normal=std::move(next.normal);
            join(out.breaks,next.breaks); join(out.continues,next.continues);
        }
        return out;
    }
    void enter_scope(const std::vector<Statement>& body,const std::vector<LocalId>& extras={}) {
        auto ids=locals(body);
        ids.insert(ids.end(),extras.begin(),extras.end());
        cleanup_.push_back({std::move(ids),{}});
    }
    void leave_scope(State& state,std::size_t index,const Span& span,bool capture_cell=false,
                     bool returning=false,bool normal=true) {
        auto& frame=cleanup_.at(index);
        const auto actions=frame.defers.size();
        // Break and continue apply the same transfer. The unvisited
        // Result tail is checked separately on every break. A fallible
        // close can start a new return on a loop edge, so replay it.
        const bool cache=!normal && actions && !local_exit_ && !capture_cell &&
            (returning || std::none_of(frame.defers.begin(),frame.defers.end(),
                [](const auto* stmt){return stmt->fallible_cleanup.has_value();}));
        if (cache && frame.transfer && frame.transfer->actions==actions && frame.transfer->before==state) {
            state=frame.transfer->after;
            return;
        }
        State before;
        if (cache) before=state;
        const Span* failure=nullptr;
        for (auto it=frame.defers.rbegin();it!=frame.defers.rend();++it) {
            ++cleanup_nesting_;
            cleanup_tick((*it)->span);
            if (const auto& action=(*it)->fallible_cleanup; action && !returning) {
                // A value-producing with has a pending value only on
                // normal completion, after the selected arm ran.
                if (normal && action->result) {
                    const auto id=*action->result;
                    if (state.tag(id)!=SumTag::Err) {
                        if (obligated(fn_.locals.at(id).type.type_arguments[0]))
                            throw Diagnostic("E_RESOURCE","close failure could discard an owned resource or unhandled Result in the success value",(*it)->span);
                        state.tags.erase(id); // close may replace a prepared Ok
                    }
                } else failure=&(*it)->span;
            }
            auto result=scoped((*it)->body,std::move(state),(*it)->span);
            --cleanup_nesting_;
            if (!result.normal)
                throw Diagnostic("E_INTERNAL","defer escaped its cleanup boundary",(*it)->span);
            state=std::move(*result.normal);
        }
        if (capture_cell)
            for (auto id:fn_.cell_output->bindings) available(state,id,span);
        for (auto id:frame.locals) {
            cleanup_tick(span);
            auto it=state.pending.lower_bound({id,{}});
            if (it!=state.pending.end() && it->first==id) lost(*it,span,"unhandled result leaving its scope");
            state.reset(id);
        }
        if (cache) frame.transfer=ExitCleanup{actions,std::move(before),state};
        if (failure) {
            auto failed=state;
            return_path(failed,*failure,SumTag::Err,index,"automatic close fails");
        }
    }
    void unwind(State& state,std::size_t depth,const Span& span,bool returning=false,std::optional<std::size_t> end={}) {
        for (auto i=end.value_or(cleanup_.size());i>depth;--i) leave_scope(state,i-1,span,false,returning,false);
    }
    Flow scoped(const std::vector<Statement>& body,State state,const Span& span,const std::vector<LocalId>& extras={},std::optional<LocalId> result={}) {
        enter_scope(body,extras);
        if (result) std::erase(cleanup_.back().locals,*result);
        auto out=sequence(body,std::move(state));
        if (out.normal) leave_scope(*out.normal,cleanup_.size()-1,span);
        // Break/continue already unwound every crossed scope at their
        // actual exit, before joining different control-flow paths.
        cleanup_.pop_back();
        return out;
    }
    void pattern_reads(const TypedPattern& pattern,const State& state) {
        cleanup_tick(pattern.span);
        if (pattern.kind==PatternKind::Value && pattern.local)
            available(state,*pattern.local,pattern.span);
        for (const auto& child:pattern.children) pattern_reads(child,state);
    }
    enum class Hit { Never, Maybe, Always };
    static Hit pattern_hit(const TypedPattern& p,bool value) {
        if (p.kind==PatternKind::Wildcard || p.kind==PatternKind::Capture) return Hit::Always;
        if (p.type!=Type::boolean()) return Hit::Maybe;
        if (p.kind==PatternKind::Literal)
            return (p.literal->bits.isZero()!=value)?Hit::Always:Hit::Never;
        if (p.kind==PatternKind::Alternative) {
            auto hit=Hit::Never;
            for (const auto& child:p.children) {
                auto choice=pattern_hit(child,value);
                if (choice==Hit::Always) return choice;
                if (choice==Hit::Maybe) hit=choice;
            }
            return hit;
        }
        // A value pattern (=local) depends on a runtime comparison.
        return Hit::Maybe;
    }
    Flow match(const Statement& s,State state) {
        const auto& subject=s.expressions[0];
        const bool result=subject.type.contains_result();
        if (owns(subject.type) && !s.exhaustive)
            throw Diagnostic("E_RESOURCE","a resource match must be exhaustive",s.span);
        if (s.match_mode==MatchMode::Ignore && s.match_result) no_discard(*s.match_result,s.span);
        if (result && !s.exhaustive)
            throw Diagnostic("E_MUST_USE","handling a result-bearing match subject requires an exhaustive match",s.span);
        // A Bool subject has two independent exits. Other types keep
        // one conservative state for all as-yet unmatched values.
        Maybe remaining[2];
        if (subject.type==Type::boolean()) {
            auto test=condition(subject,std::move(state));
            remaining[0]=std::move(test.no);
            remaining[1]=std::move(test.yes);
        } else {
            expression(subject,state,true);
            remaining[0]=std::move(state);
        }
        Flow out;
        auto tag=SumTag::Unknown;
        for (const auto& arm:s.cases) {
            if (!remaining[0] && !remaining[1]) break;
            check_pattern(arm.pattern);
            Maybe selected;
            enter_scope(arm.body,arm.captures);
            for (unsigned value=0;value<2;++value) {
                auto& pending=remaining[value];
                if (!pending) continue;
                auto hit=pattern_hit(arm.pattern,value!=0);
                if (hit==Hit::Never) continue;
                pattern_reads(arm.pattern,*pending);
                auto current=hit==Hit::Always?std::move(*pending):*pending;
                if (hit==Hit::Always) pending.reset();
                for (auto id:arm.captures) add(current,id);
                if (!arm.guard) {
                    join(selected,Maybe{std::move(current)});
                    continue;
                }
                llvm::SaveAndRestore restore(pending_argument_);
                if (result) pending_argument_={&subject,Prepared::Guard};
                auto test=condition(*arm.guard,std::move(current));
                // A failed guard retains outer moves only for subjects
                // which reached it. Tentative captures leave scope.
                if (test.no) {
                    for (auto id:arm.captures) {clear(*test.no,{id,{}});test.no->reset(id);}
                    join(pending,std::move(test.no));
                }
                join(selected,std::move(test.yes));
            }
            if (!selected) {
                cleanup_.pop_back();
                continue;
            }
            auto branch=sequence(arm.body,std::move(*selected));
            if (branch.normal && arm.value) {
                expression(*arm.value,*branch.normal,true);
                if (s.match_mode==MatchMode::Return) {
                    return_path(*branch.normal,arm.value->span,check_handoff(*arm.value,*branch.normal));
                    branch.normal.reset();
                }
            }
            if (branch.normal) {
                const auto next=arm.value?sum_tag(*arm.value,*branch.normal):SumTag::Unknown;
                tag=out.normal && tag!=next?SumTag::Unknown:next;
                leave_scope(*branch.normal,cleanup_.size()-1,arm.span);
            }
            cleanup_.pop_back();
            join(out,branch);
        }
        if (!s.exhaustive) for (auto& pending:remaining) join(out.normal,std::move(pending));
        if (out.normal) {
            if (s.match_mode==MatchMode::Val || s.match_mode==MatchMode::Var) bind(*out.normal,s);
            else if (s.match_mode==MatchMode::Assign) assign(*out.normal,s);
            if (s.exhaustive && s.target_path.empty() && (s.match_mode==MatchMode::Val ||
                s.match_mode==MatchMode::Var || s.match_mode==MatchMode::Assign))
                out.normal->remember(s.pattern?s.pattern->local:s.local,tag);
        }
        return out;
    }
    Flow statement(const Statement& s,State state) {
        cleanup_tick(s.span);
        if (s.local && (!s.target_path.empty() || compound_operation(s.kind) || s.match_compound))
            available(state,*s.local,s.span);
        for (const auto& step:s.target_path)
            if (step.index) expression(*step.index,state,false);
        switch (s.kind) {
        case StmtKind::Match: return match(s,std::move(state));
        case StmtKind::Val: case StmtKind::Var:
            expression(s.expressions[0],state,true);
            bind(state,s);
            state.remember(s.pattern?s.pattern->local:s.local,sum_tag(s.expressions[0],state));
            copy_bool(state,s.pattern?s.pattern->local:s.local,s.expressions[0]);
            break;
        case StmtKind::Assign: {
            const auto& rhs=s.expressions[0];
            expression(rhs,state,true);
            // Reading the same Bool and negating it has no intervening
            // effects. All other writes invalidate the old discriminator.
            if (s.target_path.empty() && rhs.kind==ExprKind::Not &&
                rhs.args[0].kind==ExprKind::Name && rhs.args[0].local==s.local)
                state.invert(*s.local);
            else {
                const auto tag=sum_tag(rhs,state);
                assign(state,s);
                if (s.target_path.empty()) {
                    state.remember(s.local,tag);
                    copy_bool(state,s.local,rhs);
                }
            }
            break;
        }
        case StmtKind::Ignore:
            no_discard(s.expressions[0].type,s.span);
            expression(s.expressions[0],state,true); break;
        case StmtKind::Evaluate: {
            // A postfix ? can repair the whole statement, but inserting one
            // in a nested operand could change a required argument type.
            auto previous=evaluated_;
            evaluated_=&s.expressions[0];
            expression(s.expressions[0],state,false);
            fresh(s.expressions[0],false);
            evaluated_=previous;
            break;
        }
        case StmtKind::Return:
            if (!s.expressions.empty()) {
                expression(s.expressions[0],state,true);
                return_path(state,s.span,check_handoff(s.expressions[0],state));
            } else return_path(state,s.span,SumTag::Unknown);
            return {};
        case StmtKind::Defer:
            cleanup_.back().defers.push_back(&s); break;
        case StmtKind::Break:
            unwind(state,loop_cleanup_depth_.back(),s.span);
            if (!loop_tails_.empty() && loop_tails_.back()) {
                Obligation tail{*loop_tails_.back(),{}};
                if (state.pending.contains(tail)) lost(tail,s.span,"break would discard unvisited Result-bearing elements");
            }
            return {{},std::move(state),{}};
        case StmtKind::Continue:
            unwind(state,loop_cleanup_depth_.back(),s.span);
            return {{},{},std::move(state)};
        case StmtKind::LocalBlock: {
            LocalExit exit{cleanup_.size(),loop_tails_.size(),{},fn_.locals.at(*s.local).type};
            auto previous=local_exit_;
            local_exit_=&exit;
            auto body=scoped(s.body,std::move(state),s.span);
            local_exit_=previous;
            if (body.normal || body.breaks || body.continues)
                throw Diagnostic("E_INTERNAL","invalid local block exit",s.span);
            if (exit.paths) {
                add(*exit.paths,*s.local);
                if (exit.result.is_result() || option_type(exit.result)) exit.paths->remember(s.local,exit.tag);
            }
            return {std::move(exit.paths),{},{}};
        }
        case StmtKind::Scope:
            for (const auto& source:s.expressions) expression(source,state,false);
            return scoped(s.body,std::move(state),s.span,{},s.scope_result);
        case StmtKind::If: {
            auto test=condition(s.expressions[0],std::move(state));
            Flow out{};
            if (test.yes) out=scoped(s.body,std::move(*test.yes),s.span);
            if (test.no) join(out,scoped(s.alternate,std::move(*test.no),s.span));
            return out;
        }
        case StmtKind::For: {
            // Fixed-point evaluation can represent many dynamic writes,
            // including the next pull. Never assign one bit to all of them.
            llvm::SaveAndRestore repeat(split_writes_,false);
            const auto& source=s.expressions[0];
            if (owns(source.type))
                throw Diagnostic("E_RESOURCE","a resource cannot be consumed implicitly as an iterator",s.span);
            // The iterator owns the source's obligations. A hidden marker
            // prevents return/? from discarding an unvisited Result tail.
            expression(source,state,true);
            if (s.expressions.size()>1) {
                // A propagating start expression cannot lose the entire source.
                if (s.remaining) add(state,*s.remaining);
                for (std::size_t i=1;i<s.expressions.size();++i) expression(s.expressions[i],state,false);
                if (s.remaining) clear(state,{*s.remaining,{}});
            }
            if (source.type.is_array() && !source.type.extent) break;
            auto header=loop_header(s,state);
            std::vector<LocalId> binders;
            pattern_ids(*s.pattern,binders);
            for (;;) {
                auto entry=header;
                // The next pull needs its source even after a continue.
                if (s.iterator_next && !s.iterator_cursor) expression(*s.iterator_next,entry,true);
                if (s.remaining) add(entry,*s.remaining);
                add(entry,*s.pattern);
                loop_tails_.push_back(s.remaining);
                loop_cleanup_depth_.push_back(cleanup_.size());
                auto body=scoped(s.body,std::move(entry),s.span,binders);
                loop_cleanup_depth_.pop_back();
                loop_tails_.pop_back();
                if (s.remaining) {
                    Obligation tail{*s.remaining,{}};
                    if (body.breaks && body.breaks->pending.contains(tail))
                        lost(tail,s.span,"break would discard unvisited Result-bearing elements");
                    // Only normal or continue paths reach the next
                    // iteration; the marker is reintroduced at its entry.
                    if (body.normal) clear(*body.normal,tail);
                    if (body.continues) clear(*body.continues,tail);
                }
                auto next=header;
                if (body.normal) next.merge(*body.normal);
                if (body.continues) next.merge(*body.continues);
                if (next==header) {
                    remember_loop(s,state,header);
                    Flow out{std::move(header),{},{}};
                    join(out.normal,body.breaks);
                    return out;
                }
                header=std::move(next);
            }
        }
        case StmtKind::While: {
            llvm::SaveAndRestore repeat(split_writes_,false); // includes the guard
            // Least fixed point of possible pending obligations at the loop
            // header, including zero iterations and all continue edges.
            auto header=loop_header(s,state);
            for (;;) {
                auto test=condition(s.expressions[0],header);
                if (!test.yes) return {std::move(test.no),{},{}};
                loop_tails_.push_back(std::nullopt);
                loop_cleanup_depth_.push_back(cleanup_.size());
                auto body=scoped(s.body,std::move(*test.yes),s.span);
                loop_cleanup_depth_.pop_back();
                loop_tails_.pop_back();
                auto next=header;
                if (body.normal) next.merge(*body.normal);
                if (body.continues) next.merge(*body.continues);
                if (next==header) {
                    remember_loop(s,state,header);
                    Flow out{};
                    out.normal=std::move(test.no);
                    join(out.normal,body.breaks);
                    return out;
                }
                header=std::move(next);
            }
        }
        default:
            for (const auto& e:s.expressions) expression(e,state,false);
            break;
        }
        return {std::move(state),{},{}};
    }
    void postconditions(const State& state) {
        if (state.moved.empty()) return;
        for (const auto& clause:fn_.postconditions) {
            State observed;observed.moved=state.moved;
            expression(clause.condition,observed,false);
            empty(observed,clause.span);
        }
    }
public:
    Checker(const ResolvedFunction& fn,const Signatures& dependencies,bool closing,Replay* replay=nullptr)
        :fn_(fn),dependencies_(dependencies),closing_(closing),replay_(replay) {}
    void run() {
        // A named entry may return Err directly, without using ?.
        const auto& result=fn_.signature.result;
        if (fn_.entry_attribute && !fn_.imported_entry && result.is_result() && owns(result.type_arguments[1]))
            throw Diagnostic("E_RESOURCE","entry error type "+result.type_arguments[1].str()+
                " may discard an owned resource; handle the error before leaving the program",*fn_.entry_attribute);
        // Contract evaluation observes independent value copies. Handling a
        // Result in a clause cannot discharge the body's real obligation.
        for (const auto* clauses:{&fn_.preconditions,&fn_.postconditions})
            for (const auto& clause:*clauses) {
                State observed;
                expression(clause.condition,observed,false);
                empty(observed,clause.span);
            }
        State initial;
        for (LocalId i=0;i<fn_.signature.parameters.size();++i)
            if (fn_.signature.mode(i)!=ParameterMode::Borrow) add(initial,i);
        if (replay_) {
            for (LocalId i=0;i<fn_.signature.parameters.size();++i)
                if (fn_.locals.at(i).type==Type::boolean()) replay_->split(initial,i);
            initial.track_equality=true;
            split_writes_=true;
        }
        if (closing_) {
            // The implementation discharges the receiver itself. Independent
            // obligations inside its fields still require normal handling.
            initial.pending.erase({0,Path{}});
        }
        enter_scope(fn_.body);
        auto flow=sequence(fn_.body,std::move(initial));
        if (flow.normal) {
            if (fn_.cell_output && fn_.cell_output->display) {
                no_discard(fn_.cell_output->display->type,fn_.cell_output->display->span);
                expression(*fn_.cell_output->display,*flow.normal,true);
            }
            leave_scope(*flow.normal,0,fn_.span,fn_.cell_output.has_value());
        }
        cleanup_.pop_back();
        if (flow.normal) {postconditions(*flow.normal);empty(*flow.normal,fn_.span);}
    }
};
}
void check_must_use(const ResolvedFunction& fn,const Signatures& dependencies,bool resource_close) {
    try {
        Checker(fn,dependencies,resource_close).run();
    } catch (const Diagnostic& first) {
        if (first.code!="E_MOVE" && first.code!="E_MUST_USE" && first.code!="E_RESOURCE") throw;
        // A join can lose correlations between flags. Retry at most eight
        // valuations, leaving all other inputs unconstrained. Each run has
        // independent loop and cleanup state. Keep the original diagnostic
        // if even one valuation fails.
        if (std::none_of(fn.locals.begin(),fn.locals.end(),
            [](const auto& local){return local.type==Type::boolean();})) throw;
        try {
            for (unsigned bits=0;bits<Replay::limit;) {
                Replay replay{bits};
                Checker(fn,dependencies,resource_close,&replay).run();
                bits+=replay.stride;
            }
            return;
        } catch (const Diagnostic&) {
            // An inconclusive replay cannot override the original failure.
        }
        throw;
    }
}
}
