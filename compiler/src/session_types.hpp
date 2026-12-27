#pragma once
#include "mir_charge.hpp"
#include <llvm/ADT/Hashing.h>
#include <llvm/ADT/SmallVector.h>
#include <algorithm>
#include <array>
#include <memory>
#include <span>
#include <unordered_map>

namespace lang::detail {

// Session-private, in-memory representation. Every edge points to an
// earlier node. Only the child vectors are replaced by edges, so a
// phantom argument and a physical field remain distinct positions.
class TypeArchive {
    struct Node {
        Type metadata;
        std::size_t begin,fields,end;
    };
    std::vector<Node> nodes_;
    std::vector<std::size_t> edges_,roots_;
    std::size_t bytes_{};
public:
    class Builder {
        std::shared_ptr<TypeArchive> archive_=std::make_shared<TypeArchive>();
        std::unordered_multimap<std::size_t,std::size_t> index_;
        MIRCharge dynamic_;
        std::size_t limit_;
        // Capacities grow monotonically. Once the packed form cannot
        // fit, stop building it, even in the middle of a large tree.
        bool fits() const {
            MIRCharge cost(limit_);
            cost.add(dynamic_.total());
            cost.capacity(archive_->nodes_);
            cost.capacity(archive_->edges_);
            cost.capacity(archive_->roots_);
            return !cost.over_budget();
        }
        std::size_t intern(const Type& type,std::span<const std::size_t> children) {
            const auto& [kind,bits,policy,elements,names,nominal,mutability,variants,args,range,invariants,extent,modes,effects]=type;
            Type metadata{kind,bits,policy,{},names,nominal,mutability,variants,{},range,invariants,extent,modes,effects};
            const std::size_t hash=llvm::hash_combine(unsigned(kind),bits,extent,nominal,elements.size(),
                llvm::hash_combine_range(children.begin(),children.end()));
            auto& nodes=archive_->nodes_;
            auto& edges=archive_->edges_;
            auto [first,last]=index_.equal_range(hash);
            for (auto it=first;it!=last;++it) {
                const auto& node=nodes[it->second];
                if (node.fields-node.begin==elements.size() && node.metadata==metadata &&
                    std::equal(children.begin(),children.end(),edges.begin()+node.begin,edges.begin()+node.end))
                    return it->second;
            }
            auto begin=edges.size();
            edges.insert(edges.end(),children.begin(),children.end());
            auto id=nodes.size();
            nodes.push_back({std::move(metadata),begin,begin+elements.size(),edges.size()});
            dynamic_.type(nodes.back().metadata);
            index_.emplace(hash,id);
            return id;
        }
    public:
        explicit Builder(std::size_t limit):limit_(limit) {
            dynamic_.add(sizeof(TypeArchive)+2*sizeof(void*));
        }
        bool add(const Type& root) {
            struct Frame {const Type* type;std::size_t next;};
            llvm::SmallVector<Frame,16> stack{{&root,0}};
            llvm::SmallVector<std::size_t,16> children;
            while (!stack.empty()) {
                auto& frame=stack.back();
                const auto& t=*frame.type;
                const auto fields=t.elements.size();
                const auto count=fields+t.type_arguments.size();
                if (count>limit_/sizeof(std::size_t)) return false;
                if (frame.next<count) {
                    auto i=frame.next++;
                    stack.push_back({i<fields?&t.elements[i]:&t.type_arguments[i-fields],0});
                    continue;
                }
                auto id=intern(t,std::span<const std::size_t>(children).last(count));
                if (!fits()) return false;
                children.resize(children.size()-count);
                children.push_back(id);
                stack.pop_back();
            }
            archive_->roots_.push_back(children.front());
            return fits();
        }
        std::shared_ptr<const TypeArchive> finish() {
            dynamic_.capacity(archive_->nodes_);
            dynamic_.capacity(archive_->edges_);
            dynamic_.capacity(archive_->roots_);
            archive_->bytes_=dynamic_.total();
            return std::move(archive_);
        }
    };
    std::size_t bytes() const { return bytes_; }
    std::size_t size() const { return roots_.size(); }
    void restore(std::size_t position,Type& result) const {
        // Edges always point to smaller indices. Copying one of the
        // first 32 nodes therefore needs at most 32 levels of recursion.
        // All other nodes use the iterative path, regardless of depth.
        std::array<const Type*,32> restored{};
        struct Visit {std::size_t id;Type* target;};
        llvm::SmallVector<Visit,16> pending{{roots_.at(position),&result}};
        while (!pending.empty()) {
            auto [id,target]=pending.pop_back_val();
            // The archive is acyclic and the walk is depth first. A
            // previously seen node is a completed sibling or descendant
            // of a completed sibling, never an ancestor. Its containing
            // vector has already been sized and will not move again.
            if (id<restored.size()) {
                if (const auto* prior=restored[id]) {
                    *target=*prior;
                    continue;
                }
                restored[id]=target;
            }
            const auto& node=nodes_[id];
            *target=node.metadata;
            target->elements.resize(node.fields-node.begin);
            target->type_arguments.resize(node.end-node.fields);
            for (auto i=node.begin;i<node.fields;++i)
                pending.push_back({edges_[i],&target->elements[i-node.begin]});
            for (auto i=node.fields;i<node.end;++i)
                pending.push_back({edges_[i],&target->type_arguments[i-node.fields]});
        }
    }
};

// The first slot is the ABI result, also needed by deferred inference.
template<class Visit>
void visit_register_types(std::span<Function> functions,Visit visit) {
    for (auto& f:functions) {
        visit(f.result);
        for (auto& p:f.parameters) visit(p.type);
        for (auto& block:f.blocks) {
            for (auto& p:block.parameters) visit(p.type);
            for (auto& inst:block.instructions) visit(inst.result.type);
        }
    }
}

inline std::shared_ptr<const TypeArchive> pack_register_types(std::span<Function> functions,std::size_t budget) {
    MIRCharge original;
    std::size_t slots=0;
    visit_register_types(functions,[&](const Type& t){ original.type(t); ++slots; });
    // The Type objects themselves remain inline in the cached functions.
    MIRCharge empty;
    empty.type(Type{});
    const auto floor=slots*empty.total();
    if (original.total()<=floor+sizeof(TypeArchive)+sizeof(Type)) return {};
    TypeArchive::Builder builder(std::min(original.total()-floor-1,budget));
    bool fits=true;
    visit_register_types(functions,[&](const Type& t){ if (fits) fits=builder.add(t); });
    if (!fits) return {};
    return builder.finish();
}
}
