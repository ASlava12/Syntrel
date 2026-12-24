#pragma once
#include "lang/mir.hpp"
#include <llvm/ADT/SmallVector.h>

namespace lang::detail {
// Captures can form arbitrarily long chains even for a fixed function type.
// Keep only unvisited siblings. A single-child chain needs no extra storage.
class ValueWalk {
    llvm::SmallVector<std::span<const Value>,8> pending_;
public:
    explicit ValueWalk(const Value& root) {push({&root,1});}
    void push(std::span<const Value> values) {
        if (!values.empty()) pending_.push_back(values);
    }
    const Value* next() {
        if (pending_.empty()) return nullptr;
        auto& rest=pending_.back();
        auto* current=rest.data();
        if (rest.size()==1) pending_.pop_back();
        else rest=rest.subspan(1);
        return current;
    }
};
}
