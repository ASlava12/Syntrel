#pragma once
#include "array_bounds.hpp"
#include "iteration_site.hpp"
#include "search_visits.hpp"
#include "lang/numeric.hpp"
#include <algorithm>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
using ArgumentCeilings=std::unordered_map<Reg,std::uint64_t>;
struct LoopVisits {
    std::unordered_map<BlockId,std::uint64_t> total,per_entry;
    std::unordered_map<BlockId,BlockId> at_most; // visits of child <= visits of parent
};
// Sum ceil(distance / stride) for strictly positive distances in the
// progression. Reverse a decreasing progression and skip its empty prefix.
// The caller reserves space for products of two 64-bit counts and a stride.
inline llvm::APInt range_bodies(llvm::APInt distance,llvm::APInt delta,
                                llvm::APInt stride,std::uint64_t count) {
    const unsigned width=distance.getBitWidth();
    llvm::APInt n(width,count),sum(width,0);
    if (!count) return sum;
    if (delta.isNegative()) {
        distance+=delta*(n-1);
        delta=-delta;
    }
    if (!distance.isStrictlyPositive()) {
        if (delta.isZero()) return sum;
        auto skip=(-distance).udiv(delta)+1;
        if (skip.uge(n)) return sum;
        n-=skip;
        distance+=skip*delta;
    }
    // n + sum floor((delta*i + offset)/stride), 0 <= i < n.
    // After extracting whole multiples, transpose the remaining lattice
    // points. The next divisor is the previous remainder (Euclid).
    sum=n;
    auto offset=distance-1;
    for (;;) {
        if (delta.uge(stride)) {
            sum+=(n*(n-1)).lshr(1)*delta.udiv(stride);
            delta=delta.urem(stride);
        }
        if (offset.uge(stride)) {
            sum+=n*offset.udiv(stride);
            offset=offset.urem(stride);
        }
        const auto top=delta*n+offset;
        if (top.ult(stride)) return sum;
        n=top.udiv(stride);
        offset=top.urem(stride);
        std::swap(delta,stride);
    }
}

// A complete traversal executes each of these blocks once per range item.
struct StraightRange {
    BlockId header;
    std::uint64_t trips;
    std::vector<BlockId> body;
    std::optional<std::pair<Reg,std::size_t>> integer_payload{};
};

// Upper bounds including the final guard test.
// Analyze only single-entry cyclic components. An inner loop can restart
// on every outer iteration, so a local trip count is not a visit bound.
inline LoopVisits loop_visits(const Function& f,
        const std::unordered_map<std::string_view,const Function*>& functions,
        const ArgumentCeilings& ceilings,std::vector<StraightRange>* ranges=nullptr) {
    using U=std::uint64_t;
    struct Input { BlockId from; Reg value; std::size_t edge; };
    std::unordered_map<Reg,std::vector<Input>> inputs;
    std::unordered_map<Reg,BlockId> parameter_block;
    std::unordered_map<Reg,const Instruction*> defs;
    std::vector<std::vector<BlockId>> predecessors(f.blocks.size());
    std::vector<BlockId> order;
    std::vector<bool> seen(f.blocks.size());
    std::vector<std::pair<BlockId,std::size_t>> stack{{0,0}};
    seen[0]=true;
    while (!stack.empty()) {
        auto& [id,next]=stack.back();
        const auto& b=f.blocks[id];
        if (next==b.exit.edges.size()) {
            for (const auto& p:b.parameters) parameter_block.emplace(p.id,id);
            for (const auto& inst:b.instructions) defs.emplace(inst.result.id,&inst);
            order.push_back(id);
            stack.pop_back();
            continue;
        }
        const auto& e=b.exit.edges[next++];
        predecessors[e.target].push_back(id);
        const auto& params=f.blocks[e.target].parameters;
        for (std::size_t i=0;i<params.size();++i)
            inputs[params[i].id].push_back({id,e.arguments[i],next-1});
        if (!seen[e.target]) {
            seen[e.target]=true;
            stack.emplace_back(e.target,0);
        }
    }

    auto bits=[](const Value& v)->std::optional<U> {
        if (!v.type.is_integer() || v.bits.getBitWidth()>64) return {};
        if (v.type.is_big_integer()) return static_cast<U>(v.bits.getSExtValue());
        return v.bits.getZExtValue();
    };
    auto literal=[&](Reg r)->std::optional<U> {
        auto it=defs.find(r);
        if (it==defs.end()) return {};
        const auto& inst=*it->second;
        if (inst.op==Op::Constant) return bits(*inst.literal);
        if (inst.op==Op::Neg && inst.result.type.is_big_integer()) {
            auto arg=defs.find(inst.operands[0]);
            if (arg!=defs.end() && arg->second->op==Op::Constant) {
                auto value=bits(*arg->second->literal);
                if (value && *value!=(U{1}<<63)) return U{0}-*value;
            }
        }
        return {};
    };
    struct Progression { llvm::APInt start,step; };
    struct Loop {
        Reg counter;
        U start,step,last; // last is an inclusive bound in the direction of travel
        U trips;           // per-entry trip count for uniform progressions
        U starts,bodies;   // loop entries and body executions per function call
        bool up,uniform,arithmetic;
        std::optional<Progression> range{};
    };
    // A block argument may carry the outer counter through a diamond or
    // around the inner loop. Stop at the enclosing header, never follow
    // a different parameter back to a previous outer iteration.
    std::unordered_map<BlockId,Loop> loops;
    std::vector<std::optional<BlockId>> parent(f.blocks.size());
    std::vector<std::size_t> rank(f.blocks.size());
    for (std::size_t i=0;i<order.size();++i) rank[order[i]]=i;
    auto forwarded_source=[&](Reg value,BlockId outer)->std::optional<Reg> {
        std::unordered_set<Reg> visited;
        std::vector<Reg> work{value};
        std::optional<Reg> source;
        while (!work.empty()) {
            const auto r=work.back();
            work.pop_back();
            if (!visited.insert(r).second) continue;
            auto it=inputs.find(r);
            if (it==inputs.end() || parameter_block.at(r)==outer) {
                if (source && *source!=r) return {};
                source=r;
            } else {
                for (auto arg:it->second) work.push_back(arg.value);
            }
        }
        return source;
    };
    auto forwarded=[&](Reg value,BlockId outer) {
        return forwarded_source(value,outer)==loops.at(outer).counter;
    };
    // Use only final index facts when tracing the seeds of later loops.
    // Keep every structural edge for SCCs, progress proofs and step charges.
    std::optional<IndexFlow> flow;
    auto index_flow=[&]() -> const IndexFlow& {
        if (!flow) proven_array_indices(f,&flow.emplace());
        return *flow;
    };
    auto follow_inputs=[&](const std::vector<Input>& incoming,std::vector<Reg>& work) {
        const auto& facts=index_flow();
        for (auto arg:incoming)
            if (facts.possible(arg.from,arg.edge)) work.push_back(arg.value);
    };
    // Follow unsigned mask sources through forwarding, clearing and OR.
    // These operations cannot introduce a bit above every seed. Treat any
    // unrecognized producer as full width, including a dynamic new bit.
    auto mask_width=[&](Reg value,unsigned width)->U {
        // A right shift of the initial value can further reduce its width.
        unsigned cap=width;
        if (auto it=defs.find(value);it!=defs.end() && it->second->op==Op::Shr) {
            const auto& shift=*it->second;
            auto count=defs.find(shift.operands[1]);
            if (count!=defs.end() && count->second->op==Op::Constant)
                if (auto b=numeric::shift_bound(shift.result.type,*count->second->literal)) cap=b->bits;
        }
        std::unordered_set<Reg> visited;
        std::vector<Reg> work{value};
        unsigned high=0;
        while (!work.empty()) {
            const auto r=work.back();
            work.pop_back();
            if (!visited.insert(r).second) continue;
            if (auto it=inputs.find(r);it!=inputs.end()) {
                follow_inputs(it->second,work);
                continue;
            }
            if (!defs.contains(r)) return cap;
            const auto& inst=*defs.at(r);
            const auto& args=inst.operands;
            if (inst.op==Op::Constant) high=std::max(high,inst.literal->bits.getActiveBits());
            else if (inst.op==Op::BitOr) {
                work.push_back(args[0]);
                work.push_back(args[1]);
            } else if (inst.op==Op::BitAnd || inst.op==Op::Shr) {
                // A constant AND mask also limits an unknown input.
                work.push_back(inst.op==Op::BitAnd && literal(args[1])?args[1]:args[0]);
            } else if (inst.op==Op::Shl && defs.contains(args[0]) &&
                       defs.at(args[0])->op==Op::Constant) {
                const unsigned base=defs.at(args[0])->literal->bits.getActiveBits();
                auto shift=literal(args[1]);
                if (!shift && defs.contains(args[1])) {
                    const auto& index=*defs.at(args[1]);
                    if (index.op==Op::Shr && array_bounds::u64(index.result.type)) {
                        const auto by=literal(index.operands[1]);
                        const auto& bounds=index_flow().upper;
                        auto hi=bounds.find(index.operands[0]);
                        if (hi!=bounds.end() && by && *by<64) shift=hi->second>>*by;
                    }
                }
                if (!shift || *shift>=width-base) return cap;
                high=std::max(high,base+static_cast<unsigned>(*shift));
            } else return cap;
        }
        return std::min(cap,high);
    };
    auto population=[&](Reg value,U width) {
        auto cap=[&](Reg r) {
            auto it=defs.find(r);
            if (it!=defs.end() && it->second->op==Op::Constant)
                width=std::min<U>(width,it->second->literal->bits.popcount());
        };
        cap(value);
        auto it=defs.find(value);
        if (it!=defs.end() && it->second->op==Op::BitAnd)
            for (auto arg:it->second->operands) cap(arg);
        return width;
    };
    LoopVisits result;
    std::vector<std::optional<BlockId>> owner(f.blocks.size());
    using Origins=std::unordered_map<Reg,Reg>;
    // Number of successful comparisons plus room for the final test.
    // Avoid forming hi+1 or subtracting a reversed range.
    auto trip_count=[](U lo,U hi,U step,bool inclusive)->std::optional<U> {
        if (lo>hi || (lo==hi && !inclusive)) return 0;
        const U extra=(hi-lo-(inclusive?0:1))/step;
        if (extra>UINT64_MAX-2) return {};
        return extra+1;
    };
    auto signed_value=[](const Value& v) {
        const auto n=v.bits.getBitWidth()+1;
        return v.type.is_signed()?v.bits.sext(n):v.bits.zext(n);
    };
    auto range_constant=[&](Reg r)->std::optional<llvm::APInt> {
        if (!defs.contains(r)) return {};
        auto inst=defs.at(r);
        const bool neg=inst->op==Op::Neg && inst->result.type.is_big_integer();
        if (neg) {
            if (!defs.contains(inst->operands[0])) return {};
            inst=defs.at(inst->operands[0]);
        }
        if (inst->op!=Op::Constant || !inst->result.type.is_integer()) return {};
        auto value=signed_value(*inst->literal);
        return neg?-value:value;
    };
    // Peel checked additions, subtractions and negations. At each step
    // the original endpoint equals offset + sign * current. Checked
    // overflow aborts before the range can run, so counting that input
    // as if the operation succeeded is conservative. Wrapping and
    // saturating operations can change the distance in either direction.
    struct Endpoint { llvm::APInt first; int slope; };
    auto range_endpoint=[&](Reg r,BlockId header,const Loop& outer)->std::optional<Endpoint> {
        llvm::APInt offset(1,0);
        int sign=1;
        auto add=[&](const llvm::APInt& value,int direction) {
            const auto width=std::max(offset.getSignificantBits(),value.getSignificantBits())+1;
            offset=offset.sextOrTrunc(width);
            auto term=value.sextOrTrunc(width);
            offset+=direction>0?term:-term;
        };
        std::unordered_set<Reg> seen;
        for (;;) {
            auto source=forwarded_source(r,header);
            if (!source || !seen.insert(*source).second) return {};
            r=*source;
            if (r==outer.counter) {
                add(outer.range->start,sign);
                return Endpoint{std::move(offset),sign};
            }
            if (auto c=range_constant(r)) {
                add(*c,sign);
                return Endpoint{std::move(offset),0};
            }
            if (!defs.contains(r)) return {};
            const auto& inst=*defs.at(r);
            const auto& type=inst.result.type;
            if (!type.is_integer() || type.overflow!=OverflowPolicy::Checked) return {};
            const auto& args=inst.operands;
            if (inst.op==Op::Neg) {
                sign=-sign;
                r=args[0];
                continue;
            }
            if (inst.op!=Op::Add && inst.op!=Op::Sub) return {};
            const int right=inst.op==Op::Sub?-sign:sign;
            if (inst.literal) {
                add(signed_value(*inst.literal),right);
                r=args[0];
            } else if (auto c=range_constant(args[1])) {
                add(*c,right);
                r=args[0];
            } else if (auto left=range_constant(args[0])) {
                add(*left,sign);
                sign=right;
                r=args[1];
            } else return {};
        }
    };
    // Range.next clamps its successor to stop. Use the mathematical
    // distance even when the endpoints are wider than the step budget.
    auto range_count=[&](BlockId h,const Loop* outer,const Instruction& factory,
                         std::optional<Reg> item)->std::optional<Loop> {
        std::vector<llvm::APInt> values;
        unsigned width=1;
        int coefficient=0;
        bool dependent=false;
        for (auto r:factory.operands) {
            if (auto c=range_constant(r)) values.push_back(std::move(*c));
            else {
                if (values.size()==2 || !outer || !outer->range) return {};
                auto bound=range_endpoint(r,*parent[h],*outer);
                if (!bound) return {};
                dependent|=bound->slope!=0;
                coefficient+=values.empty()?-bound->slope:bound->slope;
                values.push_back(std::move(bound->first));
                width=std::max(width,outer->range->step.getBitWidth());
            }
            width=std::max(width,values.back().getBitWidth());
        }
        if (values[2].isZero()) return {};
        const U starts=outer?outer->bodies:1;
        Loop loop{item.value_or(0),0,0,0,0,starts,0,false,false,false};
        if (!dependent && item) loop.range=Progression{values[0],values[2]};
        // A signed difference needs one more bit. The sum also forms
        // products of two 64-bit counts with a stride, before division.
        width+=dependent?2*64+4:1;
        auto step=values[2].sext(width);
        auto distance=values[1].sext(width)-values[0].sext(width);
        if (step.isNegative()) { step=-step; distance=-distance; coefficient=-coefficient; }
        if (dependent) {
            // Opposite endpoint slopes can double the outer stride.
            const auto delta=outer->range->step.sext(width)*llvm::APInt(width,coefficient,true);
            const auto total=range_bodies(distance,delta,step,outer->trips);
            // The sum covers one complete outer range. Skipping individual
            // items or exiting early can only remove nonnegative terms.
            if (outer->starts) {
                if (total.ugt((UINT64_MAX-starts)/outer->starts)) return {};
                loop.bodies=total.getZExtValue()*outer->starts;
            }
            return loop;
        }
        if (distance.isStrictlyPositive()) {
            const auto extra=(distance-1).udiv(step);
            if (extra.getLimitedValue()>UINT64_MAX-2) return {};
            loop.trips=extra.getZExtValue()+1;
        }
        if (starts && loop.trips>(UINT64_MAX-starts)/starts) return {};
        loop.bodies=starts*loop.trips;
        return loop;
    };
    auto range_loop=[&](BlockId h,const Loop* outer,const Instruction& test)->std::optional<Loop> {
        if (test.op!=Op::IsVariant || test.index!=1) return {};
        auto core=[&](Reg r)->const Instruction* {
            auto it=defs.find(r);
            if (it==defs.end() || it->second->op!=Op::Call ||
                !iteration_core(*functions.at(it->second->callee))) return nullptr;
            return it->second;
        };
        auto next=core(test.operands[0]);
        if (!next || next->operands.size()!=1 || next->result.type.nominal!="Option") return {};
        const Reg cursor=next->operands[0];
        if (!parameter_block.contains(cursor) || parameter_block.at(cursor)!=h) return {};
        const auto& edge=f.blocks[h].exit.edges[0];
        if (predecessors[edge.target].size()!=1) return {};
        const auto& body=f.blocks[edge.target];
        // The Some payload on this edge contains (item, successor).
        // Accept only the successor of this exact call on every backedge.
        std::optional<Reg> item;
        std::unordered_set<Reg> payloads,successors;
        for (std::size_t j=0;j<body.parameters.size();++j)
            if (edge.arguments[j]==next->result.id) payloads.insert(body.parameters[j].id);
        for (const auto& inst:body.instructions) {
            if (inst.op!=Op::Project || !defs.contains(inst.operands[0])) continue;
            const auto& pair=*defs.at(inst.operands[0]);
            if (pair.op!=Op::VariantProject || pair.variant!=1 || pair.index!=0) continue;
            if (!payloads.contains(pair.operands[0])) continue;
            if (inst.index==0) item=inst.result.id;
            if (inst.index==1) successors.insert(inst.result.id);
        }
        std::optional<Loop> loop;
        std::vector<Reg> work;
        for (auto [from,value,_]:inputs.at(cursor)) {
            if (owner[from]==h) work.push_back(value);
            else {
                auto factory=core(value);
                if (loop || !factory || factory->result.type.nominal!="Range" ||
                    factory->operands.size()!=3) return {};
                loop=range_count(h,outer,*factory,item);
                if (!loop) return {};
            }
        }
        if (!loop) return {};
        std::unordered_set<Reg> visited;
        bool found=false;
        while (!work.empty()) {
            auto r=work.back();
            work.pop_back();
            if (successors.contains(r)) {found=true;continue;}
            if (!visited.insert(r).second) continue;
            if (!inputs.contains(r)) return {};
            for (auto [from,value,_]:inputs.at(r)) {
                if (owner[from]!=h) return {};
                work.push_back(value);
            }
        }
        if (!found) return {};
        return loop;
    };
    // Follow a UInt64 value and, when available, the condition on the
    // edge that forwarded it. Short-circuit guards join a comparison
    // and a boolean constant before branching on the joined parameter.
    // Always follow the two arguments on the SAME incoming edge.
    auto guarded_upper=[&](Reg value)->std::optional<U> {
        const auto& flow=index_flow();
        using Fact=std::tuple<Reg,std::optional<Reg>,bool>;
        std::vector<Fact> pending{{value,{},false}};
        std::set<Fact> seen;
        std::optional<U> high;
        while (!pending.empty()) {
            auto [r,condition,truth]=pending.back();
            pending.pop_back();
            if (!seen.emplace(r,condition,truth).second) continue;
            if (condition && defs.contains(*condition)) {
                const auto& cmp=*defs.at(*condition);
                if (cmp.op==Op::Constant && cmp.literal->bits.isZero()==truth) continue;
                if (is_ordering(cmp.op) && cmp.operands.size()==2) {
                    const bool reversed=cmp.op==Op::Greater || cmp.op==Op::GreaterEqual;
                    const bool strict=cmp.op==Op::Less || cmp.op==Op::Greater;
                    const unsigned side=reversed^!truth;
                    if (cmp.operands[side]==r) {
                        if (auto limit=literal(cmp.operands[1-side])) {
                            if (strict==truth && !*limit) continue;
                            high=std::max(high.value_or(0),*limit-(strict==truth));
                            continue;
                        }
                    }
                }
            }
            if (auto n=literal(r)) {
                high=std::max(high.value_or(0),*n);
                continue;
            }
            auto cap=flow.upper.find(r);
            if (cap!=flow.upper.end() && cap->second!=UINT64_MAX) {
                high=std::max(high.value_or(0),cap->second);
                continue;
            }
            if (auto arg=ceilings.find(r);arg!=ceilings.end()) {
                high=std::max(high.value_or(0),arg->second);
                continue;
            }
            if (!inputs.contains(r)) return {};
            const auto& args=inputs.at(r);
            const bool paired=condition && parameter_block.contains(*condition) &&
                              parameter_block.at(*condition)==parameter_block.at(r);
            for (std::size_t i=0;i<args.size();++i) {
                const auto arg=args[i];
                if (!flow.possible(arg.from,arg.edge)) continue;
                const auto& exit=f.blocks[arg.from].exit;
                if (paired) {
                    const auto flag=inputs.at(*condition)[i].value;
                    // A chain of short-circuit branches can forward the
                    // tested flag itself on its already-decided edge.
                    if (exit.kind==ExitKind::Branch && exit.value==flag && truth!=(arg.edge==0)) continue;
                    // In (guard or a) or b, b can be an unrelated
                    // forwarded parameter. The edge that evaluated b
                    // carries the useful condition (guard or a)==false.
                    if (exit.kind==ExitKind::Branch && !defs.contains(flag))
                        pending.emplace_back(arg.value,exit.value,arg.edge==0);
                    else pending.emplace_back(arg.value,flag,truth);
                } else if (exit.kind==ExitKind::Branch)
                    pending.emplace_back(arg.value,exit.value,arg.edge==0);
                else pending.emplace_back(arg.value,std::nullopt,false);
            }
        }
        return high;
    };
    // A scaled upper bound is useful for tables with a fixed number of
    // fields per record. Do not truncate a product to obtain a ceiling.
    auto checked_limit=[&](Reg r)->std::optional<U> {
        if (auto it=defs.find(r);it!=defs.end() && it->second->op==Op::Mul) {
            const auto& mul=*it->second;
            if (mul.operands.size()!=2 || !array_bounds::u64(mul.result.type) ||
                mul.result.type.overflow!=OverflowPolicy::Checked) return {};
            const unsigned side=literal(mul.operands[0])?0:1;
            const auto factor=literal(mul.operands[side]);
            const auto count=guarded_upper(mul.operands[1-side]);
            if (factor && count && *factor && *count<=UINT64_MAX/ *factor)
                return *factor * *count;
            return {};
        }
        return guarded_upper(r);
    };
    auto analyze=[&](BlockId h,const Loop* outer,const Instruction& test,
                     const Origins& origins,bool mask_loop)->std::optional<Loop> {
        const auto& header=f.blocks[h];
        bool reversed=false,ceiling=false;
        std::optional<U> limit;
        const bool nonzero=test.op==Op::NotEqual;
        if (mask_loop || nonzero) {
            // Only unsigned comparisons equivalent to a nonzero test.
            // For a checked countdown either spelling of x != 0 means x > 0.
            if (test.literal || (test.op!=Op::NotEqual && test.op!=Op::Greater && test.op!=Op::Less))
                return {};
            auto zero=[&](Reg r) {
                auto it=defs.find(r);
                return it!=defs.end() && it->second->op==Op::Constant &&
                       it->second->result.type.kind==TypeKind::Unsigned && it->second->literal->bits.isZero();
            };
            reversed=zero(test.operands[0]);
            if ((!reversed && !zero(test.operands[1])) ||
                (test.op!=Op::NotEqual && (test.op==Op::Less)!=reversed)) return {};
            limit=0;
        } else {
            if (!is_ordering(test.op)) return {};
            // Arbitrary Int can encode a right literal directly in the MIR.
            reversed=!test.literal && literal(test.operands[0]).has_value();
            limit=test.literal?bits(*test.literal):literal(test.operands[reversed?0:1]);
            if (!limit) {
                if (test.literal) return {};
                const bool nested=outer && outer->arithmetic;
                reversed=nested && forwarded(test.operands[0],*parent[h]);
                if (!reversed && !(nested && forwarded(test.operands[1],*parent[h]))) {
                    reversed=test.op==Op::Greater || test.op==Op::GreaterEqual;
                    limit=checked_limit(test.operands[reversed?0:1]);
                    if (!limit) return {};
                    ceiling=true;
                }
            }
        }
        const bool dependent=!limit;
        auto counter=test.operands[reversed?1:0];
        if (auto it=origins.find(counter);it!=origins.end()) counter=it->second;
        auto param=std::find_if(header.parameters.begin(),header.parameters.end(),
                               [&](const Binding& p){return p.id==counter;});
        if (param==header.parameters.end() || (!mask_loop && param->type.overflow!=OverflowPolicy::Checked)) return {};
        if (ceiling && !array_bounds::u64(param->type)) return {};
        const bool up=!mask_loop && !nonzero && ((test.op==Op::Less || test.op==Op::LessEqual)!=reversed);
        const bool inclusive=test.op==Op::LessEqual || test.op==Op::GreaterEqual;
        // Flip the sign bit to map signed comparisons to unsigned distances.
        const auto width=param->type.is_big_integer()?64:param->type.bits;
        if (!mask_loop && width>64) return {};
        const U sign=param->type.is_signed()?U{1}<<(width-1):0;
        std::optional<U> start,step;
        bool valid=true,uniform=!ceiling,clears=false;
        U ones=0;
        std::vector<std::pair<Reg,bool>> pending;
        for (auto [from,r,_]:inputs.at(counter)) {
            if (owner[from]==h) pending.emplace_back(r,false);
            else if (mask_loop && !start) {
                start=mask_width(r,width);
                ones=population(r,*start);
            }
            else if (auto c=literal(r);c && !start) start=*c^sign;
            else if (!start && !up && param->type.kind==TypeKind::Unsigned) {
                // A larger seed only lengthens a checked decrement loop.
                // This is a ceiling, not the exact sequence needed by
                // the triangular nested-loop formula below.
                const U domain=width<64?(U{1}<<width)-1:UINT64_MAX;
                start=guarded_upper(r).value_or(domain);
                uniform=false;
            } else valid=false;
        }
        if (!valid || !start) return {};
        // Trace every forwarded block argument, including parallel edges
        // and cycles that carry the outer counter through a nested loop.
        // Each path must lead to this header parameter through one update.
        std::unordered_set<Reg> visited[2];
        bool reached=false;
        while (valid && !pending.empty()) {
            const auto [r,updated]=pending.back();
            pending.pop_back();
            if (!visited[updated].insert(r).second) continue;
            if (r==counter) {
                reached=true;
                valid=updated;
            } else if (auto args=inputs.find(r);args!=inputs.end()) {
                for (auto [from,value,_]:args->second) {
                    if (owner[from]!=h) valid=false;
                    pending.emplace_back(value,updated);
                }
            } else if (mask_loop && !updated && defs.contains(r) && defs.at(r)->op==Op::BitAnd) {
                // Both operands must refer to the current header value.
                // For nonzero x, x & (x - 1) clears exactly one set bit.
                const auto& args=defs.at(r)->operands;
                auto decrement=[&](Reg arg) {
                    auto source=forwarded_source(arg,h);
                    if (!source || !defs.contains(*source)) return false;
                    const auto& sub=*defs.at(*source);
                    return sub.op==Op::Sub && !sub.literal && literal(sub.operands[1])==1 &&
                           forwarded_source(sub.operands[0],h)==counter;
                };
                const auto side=forwarded_source(args[0],h)==counter?0:1;
                if (!decrement(args[1-side])) return {};
                pending.emplace_back(args[side],true);
                clears=true;
            } else if (auto it=defs.find(r);!updated && it!=defs.end() &&
                       it->second->op==(mask_loop?Op::Shr:up?Op::Add:Op::Sub)) {
                const auto& inst=*it->second;
                const auto& args=inst.operands;
                const auto side=!inst.literal && up && literal(args[0])?0:1;
                auto delta=inst.literal?bits(*inst.literal):literal(args[side]);
                if (mask_loop) {
                    const auto it=defs.find(args[1]);
                    if (it==defs.end() || it->second->op!=Op::Constant) return {};
                    const auto shifted=numeric::shift_bound(param->type,*it->second->literal);
                    if (!shifted) return {};
                    delta=width-shifted->bits;
                }
                if (!delta || !*delta || (*delta&sign)) valid=false;
                else {
                    if (step && *step!=*delta) uniform=false;
                    step=std::min(step.value_or(*delta),*delta);
                    pending.emplace_back(args[1-side],true);
                }
            } else valid=false;
        }
        if (!valid || !reached) return {};
        if (clears) {
            // A shift may discard only zeroes. Charge every clear to the
            // initial population, and nonfinal shifts to the initial width.
            // If a shift ends the loop, at least one clear was unused.
            const U shifts=step && *start?(*start-1)/step.value():0;
            const U trips=ones+shifts;
            const U starts=outer?outer->bodies:1;
            if (starts>UINT64_MAX/(trips+1)) return {};
            return Loop{counter,0,0,0,trips,starts,starts*trips,false,false,false};
        }
        if (!step) return {};
        // A dependent upper (lower) limit can use the largest (smallest)
        // value reached by the outer counter, even with unequal advances.
        const U stop=dependent?(up==outer->up?outer->last:outer->start):(*limit^sign);
        const U lo=up?*start:stop,hi=up?stop:*start;
        const auto bound=trip_count(lo,hi,*step,inclusive);
        if (!bound) return {};
        const U trips=*bound;
        U last=*start;
        if (trips) {
            if (uniform) {
                const U distance=(trips-1) * *step; // at most hi-lo
                last=up?*start+distance:*start-distance;
            } else if (inclusive) last=stop;
            else last=up?stop-1:stop+1;
        }
        const U starts=outer?outer->bodies:1;
        // Count successful guard tests separately from final tests. When
        // both counters start together and advance in equal increments,
        // iteration k (zero-based) performs at most k or k+1 inner trips.
        U x=starts,y=trips,groups=1;
        if (dependent && uniform && outer->uniform && up==outer->up &&
            *start==outer->start && *step==outer->step && outer->trips) {
            x=outer->trips;
            y=inclusive?x+1:x-1;
            if (x%2==0) x/=2;
            else y/=2;
            groups=outer->starts;
        }
        if (x && y>UINT64_MAX/x) return {};
        const U count=x*y;
        if (groups && count>(UINT64_MAX-starts)/groups) return {};
        const U bodies=count*groups;
        return Loop{counter,*start,*step,last,trips,starts,bodies,up,uniform,!mask_loop};
    };
    // Upper endpoint of an unsigned range. Follow forwarding and checked
    // decreases to every seed, including paths around an enclosing loop.
    auto endpoint=[&](Reg value)->std::optional<U> {
        std::unordered_set<Reg> visited;
        std::vector<Reg> work{value};
        std::optional<U> high;
        while (!work.empty()) {
            const auto r=work.back();
            work.pop_back();
            if (!visited.insert(r).second) continue;
            if (auto c=literal(r)) high=std::max(high.value_or(0),*c);
            else if (auto it=inputs.find(r);it!=inputs.end()) {
                follow_inputs(it->second,work);
            } else if (auto it=defs.find(r);it!=defs.end()) {
                const auto& inst=*it->second;
                if (inst.op==Op::Sub) work.push_back(inst.operands[0]);
                else if (inst.op==Op::Add && array_bounds::u64(inst.result.type)) {
                    const auto delta=literal(inst.operands[1]);
                    const auto& bounds=index_flow().upper;
                    auto base=bounds.find(inst.operands[0]);
                    if (!delta || base==bounds.end() || *delta>UINT64_MAX-base->second) return {};
                    high=std::max(high.value_or(0),base->second+*delta);
                } else return {};
            } else return {};
        }
        return high;
    };
    auto shrinking=[&](BlockId h,const Loop* outer,const Instruction& test,
                       const Origins& origins)->std::optional<Loop> {
        if (!is_ordering(test.op) || test.literal) return {};
        auto a=test.operands[0],b=test.operands[1];
        if (test.op==Op::Greater || test.op==Op::GreaterEqual) std::swap(a,b);
        if (origins.contains(a)) a=origins.at(a);
        if (origins.contains(b)) b=origins.at(b);
        auto at=[&](Reg r,BlockId block) {
            return parameter_block.contains(r) && parameter_block.at(r)==block;
        };
        if (a==b || !at(a,h) || !at(b,h)) return {};
        const auto& params=f.blocks[h].parameters;
        const auto& t=std::find_if(params.begin(),params.end(),[&](const Binding& p){return p.id==a;})->type;
        if (!t.is_integer() || t.bits>64 || t.overflow!=OverflowPolicy::Checked) return {};
        const U sign=t.is_signed()?U{1}<<((t.is_big_integer()?64:t.bits)-1):0;

        // Walk the two SSA arguments together. Input vectors are populated
        // in edge order, so even parallel edges keep their original pairs.
        std::set<std::tuple<U,Reg,Reg>> work;
        std::set<std::pair<Reg,Reg>> visited;
        std::optional<U> low,high,step;
        const auto& left=inputs.at(a);
        const auto& right=inputs.at(b);
        for (std::size_t i=0;i<left.size();++i) {
            if (owner[left[i].from]==h) work.emplace(0,left[i].value,right[i].value);
            else {
                if (low) return {};
                low=literal(left[i].value);
                high=literal(right[i].value);
                if (!sign) {
                    if (!low) low=0;
                    if (!high) high=endpoint(right[i].value);
                }
                if (!low || !high) return {};
                *low^=sign;
                *high^=sign;
            }
        }
        if (!low) return {};
        // Nonnegative advances allow a shortest-path traversal. Still
        // inspect every reachable pair for resets and unsupported updates.
        while (!work.empty()) {
            auto [distance,l,r]=*work.begin();
            work.erase(work.begin());
            if (!visited.emplace(l,r).second) continue;
            if (l==a && r==b) {
                if (!distance) return {};
                step=distance;
                continue;
            }
            if (defs.contains(l) || defs.contains(r)) {
                const bool advance=defs.contains(l);
                const auto& inst=*defs.at(advance?l:r);
                if (inst.op!=(advance?Op::Add:Op::Sub)) return {};
                const auto& args=inst.operands;
                const auto side=!inst.literal && advance && literal(args[0])?0:1;
                const auto amount=inst.literal?bits(*inst.literal):literal(args[side]);
                if (!amount || (*amount&sign)) return {};
                const auto next=distance+std::min(*amount,UINT64_MAX-distance);
                work.emplace(next,advance?args[1-side]:l,advance?r:args[1-side]);
                continue;
            }
            if (!parameter_block.contains(l) || !at(r,parameter_block.at(l)) || at(l,h)) return {};
            const auto& xs=inputs.at(l);
            const auto& ys=inputs.at(r);
            for (std::size_t i=0;i<xs.size();++i) {
                if (owner[xs[i].from]!=h) return {};
                work.emplace(distance,xs[i].value,ys[i].value);
            }
        }
        if (!step) return {};
        const bool inclusive=test.op==Op::LessEqual || test.op==Op::GreaterEqual;
        const auto bound=trip_count(*low,*high,*step,inclusive);
        if (!bound) return {};
        const U trips=*bound;
        const U starts=outer?outer->bodies:1;
        if (starts>UINT64_MAX/(trips+1)) return {};
        // Neither endpoint alone is an induction variable for nested loops.
        return Loop{a,*low,*step,*high,trips,starts,starts*trips,true,false,false};
    };
    auto infer=[&](BlockId h,const Loop* outer,const Instruction& test,const Origins& origins) {
        auto loop=analyze(h,outer,test,origins,false);
        if (!loop) loop=analyze(h,outer,test,origins,true);
        if (!loop) loop=shrinking(h,outer,test,origins);
        return loop;
    };
    // A continuation condition can occur in the header or in the body
    // (an early break/return). Its failure must force every path out of
    // this component before any nested loop can even start.
    auto compound=[&](BlockId h,const Loop* outer,const std::vector<BlockId>& component)
            ->std::optional<Loop> {
        std::vector<BlockId> prefix;
        Origins origins;
        for (const auto& p:f.blocks[h].parameters) origins.emplace(p.id,p.id);
        for (auto id:component) {
            // Stop before any possible inner loop. Even its first visit
            // must be excluded when the outer comparison fails.
            if (id!=h && std::any_of(predecessors[id].begin(),predecessors[id].end(),
                    [&](BlockId pred){return rank[pred]<=rank[id];})) break;
            const auto& block=f.blocks[id];
            if (id!=h) for (const auto& p:block.parameters) {
                std::optional<Reg> source;
                for (auto arg:inputs.at(p.id)) {
                    const auto it=origins.find(arg.value);
                    if (it==origins.end() || (source && *source!=it->second)) {
                        source.reset();
                        break;
                    }
                    source=it->second;
                }
                if (source) origins.emplace(p.id,*source);
            }
            prefix.push_back(id);
        }
        auto forces_exit=[&](Reg comparison,bool assumed) {
            std::unordered_set<BlockId> reached{h};
            std::unordered_map<Reg,bool> known{{comparison,assumed}};
            for (auto id:prefix) {
                if (!reached.erase(id)) continue;
                const auto& block=f.blocks[id];
                for (const auto& inst:block.instructions) {
                    if (inst.result.type.kind!=TypeKind::Bool) continue;
                    if (inst.op==Op::Constant) known.emplace(inst.result.id,!inst.literal->bits.isZero());
                    if (inst.op==Op::Not && known.contains(inst.operands[0]))
                        known.emplace(inst.result.id,!known.at(inst.operands[0]));
                }
                const auto& exit=block.exit;
                for (std::size_t k=0;k<exit.edges.size();++k) {
                    const auto& edge=exit.edges[k];
                    if (owner[edge.target]!=h) continue;
                    if (exit.kind==ExitKind::Branch && known.contains(*exit.value) &&
                        known.at(*exit.value)!=(k==0)) continue;
                    if (rank[edge.target]>=rank[id]) return false;
                    // Keep a fact at a join only if all feasible incoming
                    // arguments agree, including parallel branch edges.
                    const bool first=reached.insert(edge.target).second;
                    const auto& params=f.blocks[edge.target].parameters;
                    for (std::size_t j=0;j<params.size();++j) {
                        if (params[j].type.kind!=TypeKind::Bool) continue;
                        const Reg arg=edge.arguments[j],dest=params[j].id;
                        std::optional<bool> fact;
                        if (exit.kind==ExitKind::Branch && exit.value==arg) fact=k==0;
                        else if (known.contains(arg)) fact=known.at(arg);
                        if (!fact || (!first && known.contains(dest) && known.at(dest)!=*fact))
                            known.erase(dest);
                        else if (first) known.emplace(dest,*fact);
                    }
                }
            }
            return reached.empty();
        };
        // Shortlist comparisons along the true path of an AND guard and
        // the false path of an OR exit. Only forces_exit certifies them.
        for (bool inverted:{false,true}) {
            BlockId next=h;
            for (auto id:prefix) {
                if (id!=next) continue;
                const auto& block=f.blocks[id];
                for (const auto& inst:block.instructions) {
                    if (!is_ordering(inst.op) && inst.op!=Op::NotEqual && inst.op!=Op::Equal) continue;
                    if (!inverted) {
                        auto loop=infer(h,outer,inst,origins);
                        if (loop && forces_exit(inst.result.id,false)) return loop;
                        continue;
                    }
                    // Integer order is total. Only integer induction
                    // variables can pass infer, including unsigned masks.
                    auto test=inst;
                    switch (inst.op) {
                    case Op::Less: test.op=Op::GreaterEqual; break;
                    case Op::LessEqual: test.op=Op::Greater; break;
                    case Op::Greater: test.op=Op::LessEqual; break;
                    case Op::GreaterEqual: test.op=Op::Less; break;
                    case Op::Equal: test.op=Op::NotEqual; break;
                    default: continue;
                    }
                    auto loop=infer(h,outer,test,origins);
                    if (loop && forces_exit(inst.result.id,true)) return loop;
                }
                const auto& edges=block.exit.edges;
                if (edges.empty()) break;
                next=(inverted?edges.back():edges.front()).target;
                if (owner[next]!=h) next=(inverted?edges.front():edges.back()).target;
            }
        }
        return {};
    };
    // A bitwise AND can preserve the entire mask. Require a comparison
    // of the actual value carried back to the header with its old value.
    // Follow the single return path backwards through forwarding blocks.
    auto mask_tail=[&](BlockId h,const Loop* outer)->std::optional<Loop> {
        const auto& params=f.blocks[h].parameters;
        std::vector<Reg> carried;
        for (const auto& p:params) carried.push_back(p.id);
        auto id=h;
        for (;;) {
            std::optional<BlockId> pred;
            for (auto from:predecessors[id]) if (owner[from]==h) {
                if (pred) return {};
                pred=from;
            }
            if (!pred || *pred==h) return {};
            const auto& exit=f.blocks[*pred].exit;
            const auto side=exit.edges.front().target==id?0:1;
            const auto& edge=exit.edges[side];
            std::unordered_map<Reg,Reg> substitutions;
            const auto& args=f.blocks[id].parameters;
            for (std::size_t j=0;j<args.size();++j) substitutions.emplace(args[j].id,edge.arguments[j]);
            for (auto& r:carried) if (substitutions.contains(r)) r=substitutions.at(r);
            id=*pred;
            if (exit.kind!=ExitKind::Branch) continue;
            if (owner[exit.edges[1-side].target]==h || !defs.contains(*exit.value)) return {};
            const auto& test=*defs.at(*exit.value);
            if (test.op!=(side?Op::Equal:Op::NotEqual) || test.literal) return {};
            for (std::size_t j=0;j<params.size();++j) {
                const auto& p=params[j];
                if (p.type.kind!=TypeKind::Unsigned) continue;
                const auto& cmp=test.operands;
                if (carried[j]!=cmp[0] && carried[j]!=cmp[1]) continue;
                const auto old=carried[j]==cmp[0]?cmp[1]:cmp[0];
                if (forwarded_source(old,h)!=p.id) continue;
                // At a join, every source must be the old mask or its
                // intersection with another value. No path may set a bit.
                std::vector<Reg> work{carried[j]};
                std::unordered_set<Reg> seen;
                bool cleared=false;
                while (!work.empty()) {
                    auto r=work.back();
                    work.pop_back();
                    if (r==p.id || !seen.insert(r).second) continue;
                    if (auto it=inputs.find(r);it!=inputs.end()) {
                        for (auto [from,value,_]:it->second) {
                            if (owner[from]!=h) return {};
                            work.push_back(value);
                        }
                    } else {
                        if (!defs.contains(r) || defs.at(r)->op!=Op::BitAnd) return {};
                        const auto& operands=defs.at(r)->operands;
                        if (forwarded_source(operands[0],h)!=p.id &&
                            forwarded_source(operands[1],h)!=p.id) return {};
                        cleared=true;
                    }
                }
                if (!cleared) return {};
                std::optional<U> trips;
                for (auto [from,value,_]:inputs.at(p.id)) if (owner[from]!=h) {
                    if (trips) return {};
                    trips=population(value,mask_width(value,p.type.bits));
                }
                const U starts=outer?outer->bodies:1;
                if (!trips || starts>UINT64_MAX/(*trips+1)) return {};
                return Loop{p.id,0,0,0,*trips,starts,starts * *trips,false,false,false};
            }
            return {};
        }
    };
    // A checked unsigned depth is shared by parent P and countdown H.
    // On reaching P, depth <= visits(P) - visits(H) - 1. On reaching H,
    // depth <= visits(P) - visits(H). The first P starts at zero.
    // P->P adds at most one, P->H copies the depth, H->H strictly
    // decreases it (already proved by analyze), H->P cannot increase it.
    auto shared_depth=[&](BlockId h,BlockId p,const Loop& loop) {
        if (!loop.arithmetic || loop.up || !loop.step) return false;
        const auto& params=f.blocks[h].parameters;
        auto it=std::find_if(params.begin(),params.end(),
                             [&](const Binding& b){return b.id==loop.counter;});
        if (it==params.end() || it->type.kind!=TypeKind::Unsigned ||
            it->type.overflow!=OverflowPolicy::Checked) return false;
        std::optional<Reg> depth;
        for (auto arg:inputs.at(loop.counter)) if (owner[arg.from]!=h) {
            auto source=forwarded_source(arg.value,p);
            if (!source || !parameter_block.contains(*source) || parameter_block.at(*source)!=p ||
                (depth && *source!=*depth)) return false;
            depth=source;
        }
        if (!depth) return false;
        // Follow every incoming value at P back to the last visit to
        // either header. In particular, a stale copy forwarded through
        // some other parameter of H cannot pay for a fresh countdown.
        std::vector<std::pair<Reg,bool>> work;
        for (auto arg:inputs.at(*depth)) work.emplace_back(arg.value,false);
        std::unordered_set<Reg> seen[2];
        bool zero=false;
        while (!work.empty()) {
            auto [r,added]=work.back();
            work.pop_back();
            if (!seen[added].insert(r).second || r==*depth) continue;
            if (r==loop.counter) {
                if (added) return false;
            } else if (auto block=parameter_block.find(r);block!=parameter_block.end()) {
                if (block->second==h || block->second==p) return false;
                for (auto arg:inputs.at(r)) work.emplace_back(arg.value,added);
            } else if (!added && literal(r)==0) zero=true;
            else if (auto def=defs.find(r);def!=defs.end()) {
                const auto& inst=*def->second;
                if (inst.op==Op::Sub) work.emplace_back(inst.operands[0],added);
                else if (!added && inst.op==Op::Add && literal(inst.operands[1])==1)
                    work.emplace_back(inst.operands[0],true);
                else return false;
            } else return false;
        }
        return zero;
    };
    auto search=[&](BlockId h,const Instruction& test)->std::optional<U> {
        if (test.op!=Op::Less || test.operands.size()!=2) return {};
        const auto levels=literal(test.operands[1]);
        if (!levels || !*levels) return {};
        auto checked=[](const Type& t) {
            return t.kind==TypeKind::Unsigned && t.overflow==OverflowPolicy::Checked && t.bits<=64;
        };
        const auto& params=f.blocks[h].parameters;
        auto d=std::find_if(params.begin(),params.end(),
                [&](const Binding& b){return b.id==test.operands[0];});
        if (d==params.end() || !checked(d->type) || !inputs.contains(d->id)) return {};
        bool seed=false;
        for (auto arg:inputs.at(d->id)) if (owner[arg.from]!=h) {
            if (literal(arg.value)!=0) return {};
            seed=true;
        }
        if (!seed) return {};
        std::size_t fuel=65536; // cap path-sensitive analysis across candidate arrays
        for (std::size_t i=0;i<params.size() && fuel;++i) {
            const auto& t=params[i].type;
            if (t.kind==TypeKind::Array && t.extent==*levels && checked(t.elements.front()))
                if (auto n=search_visits(f,h,owner,d-params.begin(),i,*levels,literal,fuel)) return n;
        }
        return {};
    };
    while (!order.empty()) {
        const auto h=order.back();
        order.pop_back();
        if (owner[h]) continue;
        std::vector<BlockId> component{h};
        owner[h]=h;
        bool single=true;
        for (std::size_t i=0;i<component.size();++i) {
            for (auto pred:predecessors[component[i]]) {
                if (!owner[pred]) {
                    owner[pred]=h;
                    component.push_back(pred);
                } else if (owner[pred]!=h && i!=0) single=false;
            }
        }
        const auto& exit=f.blocks[h].exit;
        // A constant true header can lower to a jump when the only
        // terminating path returns directly from the function.
        if (!single || std::none_of(exit.edges.begin(),exit.edges.end(),
                [&](const Edge& e){return owner[e.target]==h;})) continue;
        // Descending DFS finish order is topological before any backedge.
        std::sort(component.begin()+1,component.end(),[&](BlockId a,BlockId b){
            return rank[a]>rank[b];
        });
        const Loop* outer=parent[h] && loops.contains(*parent[h])?&loops.at(*parent[h]):nullptr;
        std::optional<Loop> loop;
        if (exit.kind==ExitKind::Branch && owner[exit.edges[1].target]!=h &&
            defs.contains(*exit.value)) {
            const auto& test=*defs.at(*exit.value);
            loop=test.op==Op::IsVariant?range_loop(h,outer,test):infer(h,outer,test,{});
        }
        // A visit ceiling is not a trip count. Only a constant top-level
        // range with an unconditional path back to the header is exact.
        if (ranges && loop && !parent[h] && defs.at(*exit.value)->op==Op::IsVariant) {
            StraightRange range{h,loop->trips,{}};
            // Canonical Int payload uses whole 64-bit words. Equal endpoint
            // widths suffice only when the progression cannot cross a
            // smaller representation near zero.
            if (loop->range && loop->trips) {
                const auto& [first,step]=*loop->range;
                auto width=std::max(first.getBitWidth(),step.getBitWidth())+65;
                auto last=first.sext(width)+step.sext(width)*(loop->trips-1);
                auto words=[](const llvm::APInt& x){return (x.getSignificantBits()+63)/64;};
                if (words(first)==words(last) && (words(first)==1 || first.isNegative()==last.isNegative()))
                    range.integer_payload=std::pair{loop->counter,std::size_t(words(first))*8};
            }
            auto body=exit.edges.front().target;
            while (body!=h && range.body.size()<component.size()) {
                const auto& jump=f.blocks[body].exit;
                if (owner[body]!=h || jump.kind!=ExitKind::Jump) break;
                range.body.push_back(body);
                body=jump.edges.front().target;
            }
            if (body==h && !range.body.empty()) ranges->push_back(std::move(range));
        }
        if (!loop) loop=compound(h,outer,component);
        const bool tail=!loop;
        if (tail) loop=mask_tail(h,outer);
        if (!loop && !parent[h] && exit.kind==ExitKind::Branch && owner[exit.edges[1].target]!=h &&
            defs.contains(*exit.value)) {
            if (auto n=search(h,*defs.at(*exit.value))) result.total[h]=*n;
        }
        if (loop) {
            const U visits=loop->starts+loop->bodies;
            const bool shared=parent[h] && shared_depth(h,*parent[h],*loop);
            if (parent[h] && !outer) {
                result.per_entry[h]=visits;
                if (shared) {
                    result.at_most[h]=*parent[h];
                    if (result.total.contains(*parent[h]))
                        result.total[h]=result.total.at(*parent[h]);
                }
            } else {
                result.total[h]=shared?std::min(visits,result.total.at(*parent[h])):visits;
                // Nested loops may run even on the final unchanged mask.
                if (tail) loop->bodies=visits;
                loops.emplace(h,*loop);
            }
        }

        // Removing the sole entry splits its body into SCCs executed at
        // most once per successful test. The original DFS entered through
        // h, so removing edges back to h leaves the body finish order valid.
        // Process that body before moving on to any downstream component.
        for (std::size_t i=component.size();i>1;--i) {
            const auto id=component[i-1];
            owner[id].reset();
            parent[id]=h;
            order.push_back(id);
        }
    }
    return result;
}
} // namespace lang::detail
