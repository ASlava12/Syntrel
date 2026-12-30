#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <deque>
#include <set>
#include <tuple>
#include <unordered_map>

namespace lang::detail {
// Rank a depth-first search by its active prefix of choice indices.
// Before entering depth d, every digit strictly before d was pushed
// under a guard c[i] < G. With least increment s, its bucket c[i]/s
// has K=ceil(G/s) possibilities. The current digit has one extra bucket
// for exhaustion. Push extends the prefix, retry and pop increase its
// last retained bucket. No ordering is required on the discarded suffix.
template<class Literal>
inline std::optional<std::uint64_t> search_visits(
        const Function& f,BlockId header,const std::vector<std::optional<BlockId>>& owner,
        std::size_t depth,std::size_t choices,std::uint64_t levels,Literal literal,std::size_t& fuel) {
    using U=std::uint64_t;
    enum Tag : unsigned char {
        Unknown, Current, Lower, Next, Original, Reset, Digit, Guard, False, True,
        Advanced, AdvancedLower
    };
    // Tags refer to the values at this visit to the header. Keep paths
    // separate at joins: a push on one branch cannot justify a write on
    // another. Track a single lower index, never equate two decrements.
    using State=std::tuple<BlockId,bool,std::vector<Tag>>;
    std::set<State> seen;
    std::deque<State> pending;
    std::vector<Tag> initial(f.blocks[header].parameters.size());
    initial[depth]=Current;
    initial[choices]=Original;
    pending.emplace_back(header,false,std::move(initial));
    U limit=0,stride=UINT64_MAX;
    bool increment=false;
    while (!pending.empty()) {
        auto [id,guarded,args]=std::move(pending.front());
        pending.pop_front();
        const auto& b=f.blocks[id];
        std::unordered_map<Reg,Tag> tags;
        std::unordered_map<Reg,Reg> indices;
        std::unordered_map<Reg,U> origin; // zero denotes the incoming lower index
        std::unordered_map<Reg,const Instruction*> local;
        for (std::size_t i=0;i<args.size();++i) tags.emplace(b.parameters[i].id,args[i]);
        auto tag=[&](Reg r){return tags.contains(r)?tags.at(r):Unknown;};
        auto index=[&](Reg r){return indices.contains(r)?indices.at(r):r;};
        for (const auto& inst:b.instructions) {
            if (!fuel) return {};
            --fuel;
            const Reg r=inst.result.id;
            local.emplace(r,&inst);
            const auto& a=inst.operands;
            if (inst.op==Op::Constant && inst.result.type.kind==TypeKind::Bool)
                tags[r]=inst.literal->bits.isZero()?False:True;
            if (a.size()<2) continue;
            const auto x=tag(a[0]);
            if (inst.op==Op::CheckIndex) indices[r]=a[1];
            if (inst.op==Op::Index && x==Original && tag(index(a[1]))==Current)
                tags[r]=Digit;
            if (x==Digit && (inst.op==Op::Less || inst.op==Op::Equal)) {
                if (auto n=literal(a[1]);n && (inst.op==Op::Less || !*n)) {
                    tags[r]=Guard;
                    limit=std::max(limit,inst.op==Op::Less?*n:U{1});
                }
            }
            if (inst.op==Op::Add && x==Current && literal(a[1])==1) tags[r]=Next;
            if (inst.op==Op::Sub && (x==Current || x==Lower) && literal(a[1])==1) {
                tags[r]=Lower;
                origin[r]=U{r}+1;
            }
            if (inst.op!=Op::ReplaceIndex || (x!=Original && x!=Reset)) continue;
            const Reg at=index(a[1]);
            if (tag(at)==Current && x==Original && literal(a[2])==0) tags[r]=Reset;
            // Accept only an increment of the very element being replaced.
            if (!local.contains(a[2])) continue;
            const auto& add=*local.at(a[2]);
            if (add.op!=Op::Add || add.operands.size()!=2 || !local.contains(add.operands[0])) continue;
            const auto& read=*local.at(add.operands[0]);
            auto step=literal(add.operands[1]);
            if (!step || !*step || read.op!=Op::Index || read.operands[0]!=a[0] ||
                read.operands[1]!=a[1]) continue;
            stride=std::min(stride,*step);
            increment=true;
            if (tag(at)==Current && x==Original) tags[r]=Advanced;
            if (tag(at)==Lower) {
                tags[r]=AdvancedLower;
                origin[r]=origin[at];
            }
        }
        for (std::size_t i=0;i<b.exit.edges.size();++i) {
            const auto& e=b.exit.edges[i];
            if (owner[e.target]!=header) continue;
            if (!fuel) return {};
            --fuel;
            bool bounded=guarded;
            if (b.exit.kind==ExitKind::Branch) {
                const auto test=tag(*b.exit.value);
                if ((!i && test==False) || (i && test==True)) continue;
                if (!i && test==Guard) bounded=true;
            }
            // Once forwarded, Lower and AdvancedLower must still name
            // the same index. Reject stale aliases across block edges.
            std::optional<U> lower;
            std::vector<Tag> next;
            for (auto r:e.arguments) {
                if (!fuel) return {};
                --fuel;
                const auto t=tag(r);
                if (t==Lower || t==AdvancedLower) {
                    const U key=origin[r];
                    if (lower && *lower!=key) return {};
                    lower=key;
                }
                next.push_back(t);
            }
            if (e.target==header) {
                auto d=next[depth],c=next[choices];
                if (bounded && d==Next && c==Original) continue;
                if (bounded && d==Current && c==Advanced) continue;
                if (d==Lower && c==AdvancedLower) continue;
                return {};
            }
            if (seen.emplace(e.target,bounded,next).second)
                pending.emplace_back(e.target,bounded,std::move(next));
        }
    }
    if (!increment || !limit) return {};
    U k=1+(limit-1)/stride;
    if (k==UINT64_MAX || !levels) return {};
    // 1 + (K+1) * (1 + K + ... + K^(levels-1)), including final check.
    U prefixes=0;
    if (k==1) prefixes=levels;
    else for (U i=0;i<levels;++i) {
        if (prefixes>(UINT64_MAX-1)/k) return {};
        prefixes=prefixes*k+1;
    }
    if (prefixes>(UINT64_MAX-1)/(k+1)) return {};
    return 1+prefixes*(k+1);
}
}
