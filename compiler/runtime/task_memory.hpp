#pragma once
#include "lang/payload_runtime.h"
#include "lang/native_abi.h"
#include <algorithm>
#include "lang/task_budget.hpp"

namespace lang::tasks {
// Each optional runtime supplies its own operations. No cross-library
// references are needed when the program uses just one kind of payload.
struct Memory;
struct Domain {
    void* (*fork)(void*,Memory&,unsigned,unsigned);
    void* (*copy)(void*,Memory&,const void*);
    void (*drop)(void*,void*);
    void (*finish)(void*,void*,bool,bool);
};
struct Memory {
    const Domain* ops[3]{};
    void* contexts[3]{};
    const new_lang_payload_domain* leaves[2]{};
    new_lang_payload_account* parents[3]{};
    new_lang_payload_account* accounts[3]{};
    uint32_t status{};
    void* copy(unsigned kind,const void* source) {
        if (!source || status) return nullptr;
        return ops[kind]->copy(contexts[kind],*this,source);
    }
};
inline uint64_t credit(const new_lang_payload_account& account,unsigned i,unsigned n) {
    return share(account.limit-account.live,i,n);
}
// Only the parent splices allocation chains, after every worker has joined.
// On success the child owns exactly its return value (including list pins).
template<class Context,class Node>
void adopt(Context* parent,Context* child,Node* Node::*previous) {
    if (child->head) {
        auto* tail=child->head;
        while (tail->next) tail=tail->next;
        tail->next=parent->head;
        if (parent->head) parent->head->*previous=tail;
        parent->head=child->head;
        child->head=nullptr;
    }
    parent->account.live+=child->account.live;
    parent->account.peak=std::max(parent->account.peak,parent->account.live);
}
}
