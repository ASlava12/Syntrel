#include <llvm/ADT/SmallVector.h>
#include "access.hpp"
#include "compiler_stack.hpp"
#include <algorithm>

namespace lang::hir {
void require_writable(const Local& local,const Place& p) {
    if (!local.mutable_binding)
        throw Diagnostic("E_MUTABILITY","inout requires a mutable binding",p.span,{{"immutable binding declared here",local.span}});
    const Type* type=&local.type;
    for (const auto& step:p.path) {
        if (step.field) {
            if (type->kind!=TypeKind::Struct || !type->mutable_fields.at(*step.field))
                throw Diagnostic("E_MUTABILITY","inout cannot write through an immutable field",step.span);
            type=&type->elements.at(*step.field);
        } else {
            if (!type->is_collection())
                throw Diagnostic("E_MUTABILITY","inout index requires an Array or List",step.span);
            type=&type->elements.at(0);
        }
    }
    // Result-bearing collections carry one indivisible obligation.
    // The whole collection can be lent, but not an individual
    // Result-bearing indexed element until per-element tracking exists.
    if (type->contains_result() && std::any_of(p.path.begin(),p.path.end(),[](const auto& step){return step.index!=nullptr;}))
        throw Diagnostic("E_MUST_USE","inout of a Result-bearing indexed subplace requires per-element obligation tracking",p.span);
}

bool noncopyable_type(const Type& type,const Span& at,const Signatures& signatures,Signatures& dependencies) {
    auto marked=[&](const std::string& name) {
        // Absence is a dependency too. A later annotation can invalidate a
        // cached body even when layout and all function signatures are equal.
        auto key=noncopyable_key(name);
        if (auto old=dependencies.find(key);old!=dependencies.end()) return !old->second.missing;
        auto found=signatures.find(key);
        if (found!=signatures.end()) {
            dependencies.emplace(std::move(key),found->second);
            return true;
        }
        Signature missing;
        missing.missing=true;
        dependencies.emplace(std::move(key),std::move(missing));
        return false;
    };
    struct Field {const Type* type;bool inside_collection;};
    llvm::SmallVector<Field,16> fields{{&type,false}};
    bool restricted=false;
    while (!fields.empty()) {
        auto [current,inside]=fields.pop_back_val();
        // Callable signatures and phantom parameters are not stored
        // values. Check captures at closure construction.
        if (current->is_callable()) continue;
        if (current->kind==TypeKind::Struct && marked(current->nominal)) {
            if (inside) throw Diagnostic("E_COPY","collections and Shared require copyable elements",at);
            restricted=true;
        }
        inside|=current->is_collection() || current->is_shared();
        for (auto it=current->elements.rbegin();it!=current->elements.rend();++it)
            fields.push_back({&*it,inside});
    }
    return restricted;
}

namespace {
using Mode=ParameterMode;
class Checker {
    compiler_stack::Guard stack_;
    ResolvedFunction& fn_;
    const Signatures& signatures_;
    Signatures& dependencies_;
    struct Loan {Place place;Mode mode;bool root_reinit{};bool task_borrow{};};
    // Pending reservations protect the logical identity through later
    // argument and RHS evaluation. Ordinary reads can snapshot the value.
    std::vector<Loan> reserved_;
    bool contract_{};
    // The reservation index stops at the first dynamic subscript.
    // For a fixed root and prefix the type determines whether the next
    // component is a field or an index, so their numbers share one key.
    static std::optional<std::uint64_t> component(const PlaceStep& step) {
        if (step.field) return *step.field;
        return literal_index(*step.index);
    }
    struct Positions {
        llvm::SmallVector<std::size_t,1> all,writes;
        void push(std::size_t id,Mode mode) {
            all.push_back(id);
            if (mode==Mode::Inout) writes.push_back(id);
        }
        void pop(Mode mode) {
            all.pop_back();
            if (mode==Mode::Inout) writes.pop_back();
        }
    };
    struct Node {
        Positions here,subtree;
        std::map<std::uint64_t,Node> children;
    };
    std::map<LocalId,Node> roots_;
    void push(Place p,Mode mode,bool reinit=false) {
        auto id=reserved_.size();
        auto* node=&roots_[p.root];
        node->subtree.push(id,mode);
        for (const auto& step:p.path) {
            auto key=component(step);
            if (!key) break;
            node=&node->children[*key];
            node->subtree.push(id,mode);
        }
        node->here.push(id,mode);
        reserved_.push_back({std::move(p),mode,reinit});
    }
    void release(std::size_t mark) {
        while (reserved_.size()>mark) {
            const auto& p=reserved_.back().place;
            auto mode=reserved_.back().mode;
            auto* node=&roots_.at(p.root);
            node->subtree.pop(mode);
            if (node->subtree.all.empty()) roots_.erase(p.root);
            else {
                for (const auto& step:p.path) {
                    auto key=component(step);
                    if (!key) break;
                    auto* child=&node->children.at(*key);
                    child->subtree.pop(mode);
                    if (child->subtree.all.empty()) {
                        node->children.erase(*key);
                        node=nullptr;
                        break;
                    }
                    node=child;
                }
                if (node) node->here.pop(mode);
            }
            reserved_.pop_back();
        }
    }
    // Both paths share the static prefix. A distinct suffix is safe
    // even if every unresolved index turns out to be equal.
    static bool disjoint_suffix(const Place& p,const Loan& old,std::size_t depth) {
        const auto& other=old.place.path;
        for (auto i=depth;i<std::min(p.path.size(),other.size());++i) {
            auto a=component(p.path[i]),b=component(other[i]);
            if (a && b && *a!=*b) return true;
        }
        return false;
    }
    // Preserve the earliest actual conflict, even if a candidate in the
    // same subtree is only a borrow of a disjoint sibling.
    void check_conflict(const Place& p,Mode mode=Mode::Inout,std::size_t start=0) {
        const bool writes_only=mode==Mode::Borrow;
        auto root=roots_.find(p.root);
        if (root==roots_.end()) return;
        auto* node=&root->second;
        if (mode==Mode::Take && reserved_[node->subtree.all.front()].root_reinit)
            start=node->subtree.all.front()+1;
        std::size_t first=SIZE_MAX,depth=0;
        auto consider=[&](const Positions& positions) {
            const auto& ids=writes_only?positions.writes:positions.all;
            for (auto it=std::lower_bound(ids.begin(),ids.end(),start);it!=ids.end() && *it<first;++it) {
                if (disjoint_suffix(p,reserved_[*it],depth)) continue;
                first=*it;
                break;
            }
        };
        for (const auto& step:p.path) {
            auto key=component(step);
            if (!key) break;
            consider(node->here);
            auto child=node->children.find(*key);
            if (child==node->children.end()) {node=nullptr;break;}
            node=&child->second;
            ++depth;
        }
        if (node) consider(node->subtree);
        if (first!=SIZE_MAX) conflict(p,reserved_[first]);
    }
    bool noncopyable(const Type& type,const Span& at) {
        return noncopyable_type(type,at,signatures_,dependencies_);
    }
    [[noreturn]] void conflict(const Place& p,const Loan& old) {
        if (old.task_borrow)
            throw Diagnostic("E_ACCESS","another task borrows this value until the group finishes. "
                "Borrow it here too or move the operation after the task group",
                p.span,{{"conflicting place reserved here",old.place.span}});
        throw Diagnostic("E_ACCESS","exclusive access or ownership transfer overlaps a reserved place; use disjoint locations or separate the operations",
            p.span,{{"conflicting place reserved here",old.place.span}});
    }
    void note_write(const Place& p) {
        // Cell parameters are value snapshots, not ABI inout arguments.
        // Changes to them are visible in the editor after a successful cell.
        if (fn_.cell_output && p.root<fn_.signature.parameters.size())
            fn_.locals.at(p.root).cell_write=true;
    }
    void reserve(Place p,Mode mode,std::size_t call_start) {
        if (mode==Mode::Inout) {
            if (contract_) throw Diagnostic("E_CONTRACT","contracts cannot mutate an argument through inout",p.span);
            require_writable(fn_.locals.at(p.root),p);
            note_write(p);
            check_conflict(p);
        } else {
            // A nested read-only call may inspect an outer prepared write
            // before the exclusive call begins. But two overlapping
            // simultaneous argument loans (one exclusive) are forbidden.
            check_conflict(p,Mode::Borrow,call_start);
        }
        push(std::move(p),mode);
    }
    void indices(const Place& p) {
        for (const auto& step:p.path) if (step.index) expression(*step.index);
    }
    void expression(const Expression& e,const Expression* parent=nullptr) {
        stack_.check();
        const bool restricted=noncopyable(e.type,e.span);
        const bool projection_base=parent && parent->kind==ExprKind::Project;
        if (!projection_base && restricted && (e.kind==ExprKind::Name || e.kind==ExprKind::Project)) {
            if (auto p=expression_place(e); p && !fn_.locals.at(p->root).temporary) {
                const auto& local=fn_.locals.at(p->root);
                if (parent && parent->kind==ExprKind::ClosureCreate)
                    throw Diagnostic("E_COPY","closure cannot capture noncopyable "+e.type.str()+" from '"+local.name+
                        "'. Save the copyable data you need before creating the closure or pass the value as a parameter",e.span,
                        {{"closure created here",parent->span},{"binding declared here",local.span}});
                if (local.name.starts_with("<forward:"))
                    throw Diagnostic("E_COPY","cannot copy "+e.type.str()+" from callback argument "+
                        std::to_string(p->root+1)+". Use take in the callback type to transfer ownership",e.span);
                throw Diagnostic("E_COPY","cannot copy "+e.type.str()+" from '"+local.name+
                    "'; borrow it or transfer the whole binding with take",e.span,
                    {{"binding declared here",local.span}});
            }
        }
        if (e.kind==ExprKind::Project) {
            expression(e.args.front(),&e);
            return;
        }
        if (e.kind==ExprKind::TaskScope) {
            // All worker arguments are live together until the join barrier.
            auto mark=reserved_.size();
            for (const auto& job:e.args) expression(job,&e);
            release(mark);
            return;
        }
        if (e.kind==ExprKind::StreamPull || e.kind==ExprKind::StreamLinePull) {
            Place reader{*e.local,{},e.span};
            check_conflict(reader);
        }
        if (e.kind==ExprKind::Call || e.kind==ExprKind::IndirectCall || e.kind==ExprKind::ListAppendInout || e.kind==ExprKind::ListInsertInout || e.kind==ExprKind::ListRemoveInout ||
            (e.kind==ExprKind::IdentityValue && e.mode(0)==Mode::Take)) {
            auto mark=reserved_.size();
            for (std::size_t i=0;i<e.args.size();++i) {
                const auto& arg=e.args[i];
                auto mode=e.mode(i);
                if (mode==Mode::Value || mode==Mode::Share) {expression(arg);continue;}
                auto p=expression_place(arg);
                if (mode==Mode::Take) {
                    if (contract_) throw Diagnostic("E_CONTRACT","contracts cannot consume an argument through take",arg.span);
                    if (!p) {
                        auto* source=&arg;
                        while (source->kind==ExprKind::Propagate) source=&source->args.front();
                        if (source->kind==ExprKind::Project && expression_place(*source) &&
                            noncopyable(source->type,source->span))
                            throw Diagnostic("E_MOVE","cannot move a field through '?'. Transfer the whole binding and unpack its fields before propagation",source->span);
                        expression(arg);
                        continue;
                    }
                    if (!p->path.empty())
                        throw Diagnostic("E_MOVE","cannot move a partial place. Transfer the whole binding and unpack its fields first",arg.span);
                    auto parameter=p->root<fn_.signature.parameters.size()?fn_.signature.mode(p->root):Mode::Value;
                    if (parameter==Mode::Borrow || parameter==Mode::Inout) {
                        const auto& loan=fn_.locals.at(p->root);
                        const auto* mode_name=parameter==Mode::Borrow?"borrow":"inout";
                        throw Diagnostic("E_MOVE","cannot take '"+loan.name+"' because the caller owns this '"+mode_name+
                            "' parameter. If this function needs ownership, use 'take' at the declaration and call site",
                            arg.span,{{"loan declared here",loan.span}});
                    }
                    check_conflict(*p,Mode::Take);
                    // Move is an immediate state transition, not a loan
                    // held until invocation. Availability analysis checks
                    // all later uses, including later argument evaluation.
                    continue;
                }
                if (!p) {
                    if (mode==Mode::Inout)
                        throw Diagnostic("E_ACCESS","inout requires an existing mutable place, not a temporary value",arg.span);
                    expression(arg);continue;
                }
                reserve(*p,mode,mark);
                indices(*p);
            }
            if (!parent || parent->kind!=ExprKind::TaskScope) release(mark);
            else {
                // Only subsequent workers conflict with a sibling task.
                // Conflicts within this call retain ordinary argument diagnostics.
                for (auto i=mark;i<reserved_.size();++i)
                    reserved_[i].task_borrow=reserved_[i].mode==Mode::Borrow;
            }
            return;
        }
        for (const auto& arg:e.args) expression(arg,&e);
    }
    void statement(const Statement& s) {
        auto mark=reserved_.size();
        if (s.kind==StmtKind::Assign || compound_operation(s.kind) ||
            (s.kind==StmtKind::Match && s.match_mode==MatchMode::Assign)) {
            auto p=statement_place(s);
            note_write(p);
            // Assignment itself accepts existing Result-bearing places:
            // must_use verifies overwrite obligations separately.
            check_conflict(p);
            bool reinit=p.path.empty() && !s.match_compound && (s.kind==StmtKind::Assign ||
                (s.kind==StmtKind::Match && s.match_mode==MatchMode::Assign));
            push(p,Mode::Inout,reinit);
            indices(p);
            for (const auto& e:s.expressions) expression(e);
        } else {
            for (const auto& e:s.expressions) expression(e);
        }
        for (const auto& child:s.body) statement(child);
        for (const auto& child:s.alternate) statement(child);
        for (const auto& arm:s.cases) {
            if (arm.guard) {
                if (noncopyable(s.expressions.front().type,arm.span))
                    throw Diagnostic("E_COPY","guarded matching requires a copyable subject",arm.span);
                expression(*arm.guard);
            }
            for (const auto& child:arm.body) statement(child);
            if (arm.value) expression(*arm.value);
        }
        if (s.iterator_next) expression(*s.iterator_next);
        release(mark);
    }
public:
    Checker(ResolvedFunction& fn,const Signatures& signatures,Signatures& dependencies)
        :fn_(fn),signatures_(signatures),dependencies_(dependencies){}
    void run() {
        for (const auto& local:fn_.locals) noncopyable(local.type,local.span);
        noncopyable(fn_.signature.result,fn_.span);
        if (fn_.cell_output) for (auto id:fn_.cell_output->bindings) {
            const auto& local=fn_.locals.at(id);
            if (noncopyable(local.type,local.span))
                throw Diagnostic("E_REPL_STATE","noncopyable bindings cannot persist between REPL cells",local.span);
        }
        contract_=true;
        for (const auto* clauses:{&fn_.preconditions,&fn_.postconditions})
            for (const auto& clause:*clauses) expression(clause.condition);
        contract_=false;
        for (const auto& s:fn_.body) statement(s);
        if (fn_.cell_output && fn_.cell_output->display) expression(*fn_.cell_output->display);
    }
};
}
void check_access(ResolvedFunction& fn,const Signatures& signatures,Signatures& dependencies) {
    Checker(fn,signatures,dependencies).run();
}
}
