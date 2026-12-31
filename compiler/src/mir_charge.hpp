#pragma once
#include "value_walk.hpp"
#include "lang/mir.hpp"
#include <limits>
#include <unordered_set>

namespace lang::detail {
class MIRCharge {
    std::size_t total_{};
    std::size_t limit_;
    std::unordered_set<const ListStorage*> charged_storage_;
    std::unordered_set<const BlobData::Storage*> charged_blobs_;
public:
    explicit MIRCharge(std::size_t limit=std::numeric_limits<std::size_t>::max()):limit_(limit) {}
    bool over_budget() const {return total_>limit_;}
    void add(std::size_t size) {
        const auto max = std::numeric_limits<std::size_t>::max();
        total_ = size > max-total_ ? max : total_+size;
    }
    template<class T> void objects(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max()/sizeof(T))
            add(std::numeric_limits<std::size_t>::max());
        else add(count*sizeof(T));
    }
    template<class T> void capacity(const std::vector<T>& v) {objects<T>(v.capacity());}
    void string(const std::string& s) { add(s.capacity()); add(1); }
    void span(const Span& s) { string(s.file); }
    void type(const Type& t) {
        capacity(t.elements);capacity(t.callable_modes);
        for (const auto& e:t.elements) type(e);
        capacity(t.fields); capacity(t.mutable_fields);
        capacity(t.variant_fields);
        capacity(t.type_arguments);
        for (const auto& arg:t.type_arguments) type(arg);
        if (t.range) {
            for (const auto* bound:{&t.range->low,&t.range->high})
                if (*bound && (*bound)->getBitWidth()>64) add((*bound)->getNumWords()*sizeof(std::uint64_t));
        }
        capacity(t.invariants);
        for (const auto& atom:t.invariants)
            if (atom.constant && atom.constant->getBitWidth()>64) add(atom.constant->getNumWords()*sizeof(std::uint64_t));
        for (const auto& fields:t.variant_fields) { capacity(fields); for (const auto& field:fields) string(field); }
        for (const auto& field:t.fields) string(field);
        string(t.nominal);
    }
    void value(const Value& root) {
        ValueWalk walk(root);
        while (!over_budget()) {
            const auto* v=walk.next();
            if (!v) break;
            type(v->type); capacity(v->elements);
            if (auto* blob=v->data.storage_.get();blob && !over_budget() && charged_blobs_.insert(blob).second) {
                add(sizeof(BlobData::Storage));
                string(blob->bytes);
            }
            if (v->bits.getBitWidth()>64) add(v->bits.getNumWords()*sizeof(std::uint64_t));
            if (const auto* storage=v->list_storage.get();storage && !over_budget() && charged_storage_.insert(storage).second) {
                // Charge reserved slots once, even when snapshots share the backing.
                add(sizeof(ListStorage));
                capacity(storage->values_);capacity(storage->summary_.nodes);
                type(storage->element_);
                walk.push(storage->values_);
            }
            walk.push(v->elements);
        }
    }
    void instruction_data(const auto& inst) {
        capacity(inst.argument_sites);
        for (const auto& site:inst.argument_sites) span(site);
        capacity(inst.task_callees);
        for (const auto& target:inst.task_callees) string(target);
        capacity(inst.operands); capacity(inst.transferred); string(inst.callee); string(inst.diagnostic); span(inst.span);
    }
    void function(const Function& f) {
        string(f.name); span(f.span); capacity(f.parameters); capacity(f.blocks);
        type(f.result); capacity(f.borrowed_parameters); capacity(f.take_parameters); capacity(f.inout_parameters);capacity(f.share_parameters);
        span(f.effect_span);if (f.entry_attribute) span(*f.entry_attribute);capacity(f.contract_effect_calls);capacity(f.reference_effects);
        for (const auto& ref:f.reference_effects) {string(ref.function);span(ref.span);}
        for (const auto& call:f.contract_effect_calls) {string(call.function);span(call.span);}
        for (const auto& p:f.parameters) type(p.type);
        for (const auto& block : f.blocks) {
            capacity(block.parameters); capacity(block.instructions); capacity(block.releases);
            for (const auto& p:block.parameters) type(p.type);
            for (const auto& inst : block.instructions) {
                instruction_data(inst);
                type(inst.result.type);
                if (inst.literal) value(*inst.literal);
            }
            span(block.exit.span); capacity(block.exit.edges);
            for (const auto& edge : block.exit.edges) capacity(edge.arguments);
        }
    }
    std::size_t total() const { return total_; }
};
}
