#include <llvm/ADT/SmallVector.h>
#include "access.hpp"
#include <algorithm>

namespace lang::hir {
namespace {
using Mode=ParameterMode;
class Checker {
    ResolvedFunction& fn_;
    const Signatures& signatures_;
    Signatures& dependencies_;
    struct Loan {Place place;Mode mode;bool root_reinit{};};
    // Pending reservations protect the logical identity through later
    // argument and RHS evaluation. Ordinary reads can snapshot the value.
    std::vector<Loan> reserved_;
    bool contract_{};
    std::size_t work_{};
    void tick(const Span& s,std::size_t count=1) {
        if (count>2000000-work_) throw Diagnostic("E_LIMIT","place access analysis budget exhausted",s);
        work_+=count;
    }
    bool marked(const std::string& name) {
        // Absence is a dependency too. A later annotation can invalidate a
        // cached body even when layout and all function signatures are equal.
        auto key=noncopyable_key(name);
        if (auto old=dependencies_.find(key);old!=dependencies_.end()) return !old->second.missing;
        auto found=signatures_.find(key);
        if (found!=signatures_.end()) {
            dependencies_.emplace(std::move(key),found->second);
            return true;
        }
        Signature missing;
        missing.missing=true;
        dependencies_.emplace(std::move(key),std::move(missing));
        return false;
    }
    bool noncopyable(const Type& type,const Span& at) {
        struct Field {const Type* type;bool inside_collection;};
        llvm::SmallVector<Field,16> fields{{&type,false}};
        bool restricted=false;
        while (!fields.empty()) {
            auto [current,inside]=fields.pop_back_val();
            tick(at);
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
    bool overlaps(const Place& a,const Place& b) {
        tick(a.span,1+std::min(a.path.size(),b.path.size()));
        return overlap(a,b);
    }
    [[noreturn]] void conflict(const Place& p,const Loan& old) {
        throw Diagnostic("E_ACCESS","exclusive access or ownership transfer overlaps a reserved place; use disjoint locations or separate the operations",
            p.span,{{"conflicting place reserved here",old.place.span}});
    }
    void writable(const Place& p) {
        const auto& local=fn_.locals.at(p.root);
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
    void note_write(const Place& p) {
        // Cell parameters are value snapshots, not ABI inout arguments.
        // Changes to them are visible in the editor after a successful cell.
        if (fn_.cell_output && p.root<fn_.signature.parameters.size())
            fn_.locals.at(p.root).cell_write=true;
    }
    void reserve(Place p,Mode mode,std::size_t call_start) {
        if (mode==Mode::Inout) {
            if (contract_) throw Diagnostic("E_CONTRACT","contracts cannot mutate an argument through inout",p.span);
            writable(p);
            note_write(p);
            for (const auto& old:reserved_) if (overlaps(p,old.place)) conflict(p,old);
        } else {
            // A nested read-only call may inspect an outer prepared write
            // before the exclusive call begins. But two overlapping
            // simultaneous argument loans (one exclusive) are forbidden.
            for (std::size_t i=call_start;i<reserved_.size();++i) {
                tick(p.span);
                if (reserved_[i].mode==Mode::Inout && overlaps(p,reserved_[i].place)) conflict(p,reserved_[i]);
            }
        }
        reserved_.push_back({std::move(p),mode});
    }
    void indices(const Place& p) {
        for (const auto& step:p.path) if (step.index) expression(*step.index);
    }
    void expression(const Expression& e,bool projection_base=false) {
        tick(e.span);
        const bool restricted=noncopyable(e.type,e.span);
        if (!projection_base && restricted && (e.kind==ExprKind::Name || e.kind==ExprKind::Project)) {
            if (auto p=expression_place(e); p && !fn_.locals.at(p->root).temporary) {
                const auto& local=fn_.locals.at(p->root);
                throw Diagnostic("E_COPY","cannot copy "+e.type.str()+" from '"+local.name+
                    "'; borrow it or transfer the whole binding with take",e.span,
                    {{"binding declared here",local.span}});
            }
        }
        if (e.kind==ExprKind::Project) {
            expression(e.args.front(),true);
            return;
        }
        if (e.kind==ExprKind::StreamPull || e.kind==ExprKind::StreamLinePull) {
            Place reader{*e.local,{},e.span};
            for (const auto& old:reserved_) if (overlaps(reader,old.place)) conflict(reader,old);
        }
        if (e.kind==ExprKind::Call || e.kind==ExprKind::IndirectCall || e.kind==ExprKind::ListAppendInout ||
            (e.kind==ExprKind::IdentityValue && e.mode(0)==Mode::Take)) {
            auto mark=reserved_.size();
            for (std::size_t i=0;i<e.args.size();++i) {
                const auto& arg=e.args[i];
                auto mode=e.mode(i);
                if (mode==Mode::Value || mode==Mode::Share) {expression(arg);continue;}
                auto p=expression_place(arg);
                if (mode==Mode::Take) {
                    if (contract_) throw Diagnostic("E_CONTRACT","contracts cannot consume an argument through take",arg.span);
                    if (!p) {expression(arg);continue;}
                    if (!p->path.empty())
                        throw Diagnostic("E_MOVE","take of a partial place is not supported; move its whole binding or explicitly copy the field first",arg.span);
                    auto parameter=p->root<fn_.signature.parameters.size()?fn_.signature.mode(p->root):Mode::Value;
                    if (parameter==Mode::Borrow || parameter==Mode::Inout)
                        throw Diagnostic("E_MOVE","cannot take a caller-owned borrow/inout parameter",arg.span,
                            {{"loan declared here",fn_.locals[p->root].span}});
                    for (const auto& old:reserved_)
                        if (overlaps(*p,old.place) && !old.root_reinit) conflict(*p,old);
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
            reserved_.resize(mark);
            return;
        }
        for (const auto& arg:e.args) expression(arg);
    }
    void statement(const Statement& s) {
        tick(s.span);
        auto mark=reserved_.size();
        if (s.kind==StmtKind::Assign || compound_operation(s.kind) ||
            (s.kind==StmtKind::Match && s.match_mode==MatchMode::Assign)) {
            auto p=statement_place(s);
            note_write(p);
            // Assignment itself accepts existing Result-bearing places:
            // must_use verifies overwrite obligations separately.
            for (const auto& old:reserved_) if (overlaps(p,old.place)) conflict(p,old);
            bool reinit=p.path.empty() && !s.match_compound && (s.kind==StmtKind::Assign ||
                (s.kind==StmtKind::Match && s.match_mode==MatchMode::Assign));
            reserved_.push_back({p,Mode::Inout,reinit});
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
        reserved_.resize(mark);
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
