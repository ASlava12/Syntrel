#include "task_memory.hpp"
#include "task_cancellation.hpp"
#include "list_context.hpp"
#include "lang/execution_limits.hpp"
#include "lang/sequence.hpp"
#include "lang/list_summary.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <vector>

struct SlotSummary {
    uint64_t wire{};
    SlotSummary& operator+=(const SlotSummary& other) {
        wire=other.wire>UINT64_MAX-wire?UINT64_MAX:wire+other.wire;
        return *this;
    }
};
struct syntrel_list {
    lang::detail::ListSummary<SlotSummary> summary;
    const syntrel_list_descriptor* descriptor;
    uint64_t count;
    uint64_t wire_bytes{8};
    syntrel_payload_charge charge;
    std::vector<uint8_t> slots;
    uint64_t pins{1};
    bool identity{};
    bool written{}; // modified in this execution's private list context
    syntrel_list *previous{},*next{};
};
struct syntrel_list_builder {
    std::unique_ptr<syntrel_list> value;
    uint64_t initialized{};
    bool borrowed{};
    syntrel_payload_charge expected{},children{};
    syntrel_list_builder *previous{},*next{};
};
namespace {

constexpr uint64_t maximum_physical=64u*1024*1024;
constexpr uint64_t maximum=std::numeric_limits<uint64_t>::max();
using Charge=syntrel_payload_charge;
using CostKind=lang::detail::CostKind;
using Ref=syntrel_payload_ref;
uint64_t sat_add(uint64_t a,uint64_t b) {return b>maximum-a?maximum:a+b;}
uint64_t sat_mul(uint64_t a,uint64_t b) {return a && b>maximum/a?maximum:a*b;}
void add(Charge& a,Charge b) {
    a.bigint=sat_add(a.bigint,b.bigint);a.blob=sat_add(a.blob,b.blob);a.list=sat_add(a.list,b.list);
}
syntrel_list* fail(syntrel_list_context* c,int32_t error) {c->status=error;return nullptr;}
const syntrel_payload_domain& domain(syntrel_list_context* c,uint32_t kind) {
    return kind==SYNTREL_PAYLOAD_BIG?c->big:c->blob;
}
bool valid_domain(const syntrel_payload_domain* d) {
    return !d || (d->context && d->account && d->ops && d->ops->measure && d->ops->pin && d->ops->unpin &&
        d->account->live<=d->account->limit);
}
bool valid_ref(syntrel_list_context* c,Ref ref) {
    return ref.kind<=SYNTREL_PAYLOAD_LIST && (!ref.value || ref.kind==SYNTREL_PAYLOAD_LIST || domain(c,ref.kind).ops);
}
Charge measure(syntrel_list_context* c,Ref ref) {
    if (!ref.value) return {};
    if (ref.kind==SYNTREL_PAYLOAD_LIST) return static_cast<syntrel_list*>(ref.value)->charge;
    auto bytes=domain(c,ref.kind).ops->measure(ref.value);
    return ref.kind==SYNTREL_PAYLOAD_BIG?Charge{bytes,0,0}:Charge{0,bytes,0};
}
void pin(syntrel_list_context* c,Ref ref) {
    if (!ref.value) return;
    if (ref.kind==SYNTREL_PAYLOAD_LIST) ++static_cast<syntrel_list*>(ref.value)->pins;
    else domain(c,ref.kind).ops->pin(ref.value);
}
bool valid_descriptor(const syntrel_list_descriptor* d) {
    if (!d || !d->encoded_size || !d->stride || !d->logical_slot || d->logical_slot<lang::list_logical_slot_base_charge || d->stride>maximum_physical ||
        (d->leaf_count && !d->leaves) || d->leaf_count>d->stride/sizeof(void*)) return false;
    uint64_t end=0;
    for (uint64_t i=0;i<d->leaf_count;++i) {
        auto l=d->leaves[i];
        if (l.kind>SYNTREL_PAYLOAD_LIST || l.offset<end || l.offset>d->stride || d->stride-l.offset<sizeof(void*)) return false;
        end=l.offset+sizeof(void*);
    }
    return true;
}
Ref slot_ref(const uint8_t* slot,syntrel_list_leaf leaf) {
    void* value=nullptr;
    std::memcpy(&value,slot+leaf.offset,sizeof value);
    return {value,leaf.kind};
}
template<class Visit>
void each_leaf(const syntrel_list_descriptor* d,const uint8_t* slot,const Visit& visit) {
    for (uint64_t i=0;i<d->leaf_count;++i) visit(slot_ref(slot,d->leaves[i]));
}
const uint8_t* at(const syntrel_list* list,uint64_t index) {
    return list->slots.data()+index*list->descriptor->stride;
}
void detach(syntrel_list_context* c,syntrel_list* list) {
    if (list->previous) list->previous->next=list->next;else c->head=list->next;
    if (list->next) list->next->previous=list->previous;
    c->physical-=list->slots.size()+list->summary.nodes.size()*sizeof(SlotSummary);
}
void unpin(syntrel_list_context* c,Ref ref) {
    // At zero pins a node is unreachable. Detach it from the region and
    // reuse its link so even the last release under memory pressure is safe.
    syntrel_list* pending=nullptr;
    auto drop=[&](Ref child) {
        if (!child.value) return;
        if (child.kind!=SYNTREL_PAYLOAD_LIST) {
            const auto& d=domain(c,child.kind);
            d.ops->unpin(d.context,child.value);
            return;
        }
        auto* list=static_cast<syntrel_list*>(child.value);
        if (--list->pins) return;
        detach(c,list);
        list->next=pending;
        pending=list;
    };
    drop(ref);
    while (pending) {
        auto* list=pending;
        pending=list->next;
        if (list->descriptor->leaf_count)
            for (uint64_t i=0;i<list->count;++i)
                each_leaf(list->descriptor,at(list,i),drop);
        delete list;
    }
}
Charge live(syntrel_list_context* c) {
    return {c->big.account?c->big.account->live:0,c->blob.account?c->blob.account->live:0,c->account.live};
}
int32_t preflight(syntrel_list_context* c,Charge acquire,Charge release,Charge& post) {
    post=live(c);
    if (release.bigint>post.bigint || release.blob>post.blob || release.list>post.list) return SYNTREL_INTERNAL;
    post.bigint-=release.bigint;post.blob-=release.blob;post.list-=release.list;
    const Charge limit{c->big.account?c->big.account->limit:0,c->blob.account?c->blob.account->limit:0,c->account.limit};
    auto denied=[&](uint64_t amount,uint64_t charged,int32_t code) {
        c->rejected_live=amount;
        c->charged_live=charged;
        return code;
    };
    if (acquire.bigint==maximum || acquire.bigint>limit.bigint-post.bigint)
        return denied(acquire.bigint,post.bigint,SYNTREL_BIGINT_MEMORY);
    if (acquire.blob==maximum || acquire.blob>limit.blob-post.blob)
        return denied(acquire.blob,post.blob,SYNTREL_BLOB_MEMORY);
    if (acquire.list==maximum || acquire.list>limit.list-post.list)
        return denied(acquire.list,post.list,SYNTREL_LIST_MEMORY);
    post.bigint+=acquire.bigint;post.blob+=acquire.blob;post.list+=acquire.list;
    return SYNTREL_OK;
}
void commit(syntrel_list_context* c,Charge post) {
    auto set=[](syntrel_payload_account* a,uint64_t n) {if(a){a->live=n;a->peak=std::max(a->peak,n);}};
    set(c->big.account,post.bigint);set(c->blob.account,post.blob);set(&c->account,post.list);
}
// Even a single list can own BigInt and Text leaves. Check the entire
// batch before changing any root's pin count or any account.
template<bool Drop,class... More>
int32_t transfer_lists(syntrel_list_context* c,syntrel_list* a,More... more) {
    Charge amount=a?a->charge:Charge{},post;
    (add(amount,more?more->charge:Charge{}),...);
    auto code=preflight(c,Drop?Charge{}:amount,Drop?amount:Charge{},post);
    if (code!=SYNTREL_OK) return c->status=code;
    auto apply=[&](syntrel_list* value) {
        Ref ref{value,SYNTREL_PAYLOAD_LIST};
        if constexpr (Drop) unpin(c,ref);
        else pin(c,ref);
    };
    apply(a);
    (apply(more),...);
    commit(c,post);
    return c->status=SYNTREL_OK;
}
Charge measure_mixed(syntrel_list_context* c,void* big,void* x,void* y,syntrel_list* a,syntrel_list* b) {
    Charge amount{};
    if (big) amount.bigint=c->big.ops->measure(big);
    if (x) amount.blob=c->blob.ops->measure(x);
    if (y) amount.blob=sat_add(amount.blob,c->blob.ops->measure(y));
    if (a) add(amount,a->charge);
    if (b) add(amount,b->charge);
    return amount;
}
template<bool Drop>
void apply_mixed(syntrel_list_context* c,void* big,void* x,void* y,syntrel_list* a,syntrel_list* b) {
    auto leaf=[](const syntrel_payload_domain& d,void* v) {
        if (!v) return;
        if constexpr (Drop) d.ops->unpin(d.context,v);
        else d.ops->pin(v);
    };
    leaf(c->big,big);
    leaf(c->blob,x);
    leaf(c->blob,y);
    for (auto* list:{a,b}) if (list) {
        if constexpr (Drop) unpin(c,{list,SYNTREL_PAYLOAD_LIST});
        else ++list->pins;
    }
}
template<bool Drop>
int32_t transfer_mixed(syntrel_list_context* c,void* big,void* x,void* y,syntrel_list* a,syntrel_list* b) {
    if (!big && !x && !y && !a && !b) return c->status=SYNTREL_OK;
    if ((big && !c->big.ops) || ((x || y) && !c->blob.ops)) return c->status=SYNTREL_INTERNAL;
    Charge amount=measure_mixed(c,big,x,y,a,b),post;
    auto code=preflight(c,Drop?Charge{}:amount,Drop?amount:Charge{},post);
    if (code!=SYNTREL_OK) return c->status=code;
    apply_mixed<Drop>(c,big,x,y,a,b);
    commit(c,post);
    return c->status=SYNTREL_OK;
}
bool work_fits(syntrel_list_context* c,Charge amount,uint64_t& work,CostKind mode=CostKind::Materialize) {
    work=0;
    if (!amount.list) return true;
    auto remaining=c->work_limit-c->work;
    for (auto n:{amount.list,amount.bigint,amount.blob}) {
        if (n==maximum || n>remaining) {
            c->rejected_work=sat_add(amount.list,sat_add(amount.bigint,amount.blob));
            c->rejected_mode=mode;
            return false;
        }
        remaining-=n;work+=n;
    }
    return true;
}
bool measure_slot(syntrel_list_context* c,const syntrel_list_descriptor* d,const uint8_t* slot,Charge& total) {
    if (!slot) return false;
    bool valid=true;
    each_leaf(d,slot,[&](Ref r){
        if (!valid_ref(c,r)) {valid=false;return;}
        add(total,measure(c,r));
    });
    return valid;
}
Charge base_charge(const syntrel_list_descriptor* d,uint64_t count) {
    return {0,0,sat_add(lang::list_logical_header_charge,sat_mul(d->logical_slot,count))};
}
void publish(syntrel_list_context* c,syntrel_list* value,Charge post,uint64_t work) {
    value->next=c->head;
    if (c->head) c->head->previous=value;
    c->head=value;c->work+=work;
    commit(c,post);c->status=SYNTREL_OK;
}
void unlink_builder(syntrel_list_context* c,syntrel_list_builder* builder) {
    if (builder->previous) builder->previous->next=builder->next;
    else c->builders=builder->next;
    if (builder->next) builder->next->previous=builder->previous;
    if (builder->value) c->physical-=builder->value->slots.size();
    delete builder;
}
template<bool Repeat=false,class Slot>
syntrel_list* build(syntrel_list_context* c,const syntrel_list_descriptor* d,uint64_t count,bool spend,const Slot& slot,bool shared=false,syntrel_list* consumed=nullptr) {
    if (!shared && count>c->maximum) return fail(c,SYNTREL_LIST_ELEMENTS);
    if (!valid_descriptor(d)) return fail(c,SYNTREL_INTERNAL);
    auto physical=sat_mul(count,d->stride);
    // The noncompact LLVM enum representation can far exceed the logical
    // slot charge. Reject before any traversal requiring invalid offsets.
    if (physical>c->physical_limit-c->physical) return fail(c,SYNTREL_LIST_PHYSICAL);
    Charge total=base_charge(d,count);
    if constexpr (Repeat) {
        Charge item{};
        if (count && !measure_slot(c,d,slot(0),item)) return fail(c,SYNTREL_INTERNAL);
        add(total,{sat_mul(count,item.bigint),sat_mul(count,item.blob),sat_mul(count,item.list)});
    } else {
        for (uint64_t i=0;i<count;++i)
            if (!measure_slot(c,d,slot(i),total)) return fail(c,SYNTREL_INTERNAL);
    }
    Charge post;
    if (auto code=preflight(c,total,consumed?consumed->charge:Charge{},post);code!=SYNTREL_OK) return fail(c,code);
    uint64_t work=0;
    if (spend && !work_fits(c,total,work)) return fail(c,SYNTREL_LIST_WORK);
    try {
        auto value=std::make_unique<syntrel_list>();
        value->descriptor=d;value->count=count;value->charge=total;value->identity=shared;
        if (shared) value->wire_bytes=UINT64_MAX;
        value->slots.resize(static_cast<std::size_t>(physical));
        for (uint64_t i=0;i<count;++i) {
            auto* target=value->slots.data()+i*d->stride;
            std::memcpy(target,slot(i),static_cast<std::size_t>(d->stride));
            value->wire_bytes=sat_add(value->wire_bytes,d->encoded_size(target));
            each_leaf(d,target,[&](Ref r){pin(c,r);});
        }
        // From here on no allocation or failure. Only a fully initialized
        // object is published, and children are pinned exactly once.
        if (consumed) unpin(c,Ref{consumed,SYNTREL_PAYLOAD_LIST});
        c->physical+=physical;publish(c,value.get(),post,work);
        return value.release();
    } catch (const std::bad_alloc&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
      catch (const std::length_error&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
}
template<class Slot>
syntrel_list* slice(syntrel_list_context* c,const syntrel_list_descriptor* d,uint64_t count,
                     uint32_t mask,int64_t start,int64_t stop,int64_t step,const Slot& slot) {
    // The public compiler-owned index normalization maps INT64_MIN to
    // -INT64_MAX; accept the defensive runtime boundary consistently.
    auto normalize=[](int64_t x){return std::max(x,-std::numeric_limits<int64_t>::max());};
    auto p=lang::sequence::plan(count,mask,normalize(start),normalize(stop),normalize(step));
    if (p.error!=lang::sequence::Error::None)
        return fail(c,p.error==lang::sequence::Error::Bounds?SYNTREL_SLICE_BOUNDS:SYNTREL_SLICE_STEP);
    return build(c,d,p.count,true,[&](uint64_t i) {
        // Plan count guarantees the product lies inside the source.
        return slot(static_cast<uint64_t>(p.first+static_cast<int64_t>(i)*p.stride));
    });
}
}
extern "C" {
syntrel_list_context* syntrel_list_context_create(uint64_t elements,uint64_t live_limit,uint64_t work_limit,
    const syntrel_payload_domain* bigint,const syntrel_payload_domain* blob) {
    if (elements>lang::maximum_list_elements || !valid_domain(bigint) || !valid_domain(blob) ||
        (bigint && blob && bigint->account==blob->account)) return nullptr;
    auto* c=new(std::nothrow) syntrel_list_context{elements,work_limit,0,0,{live_limit,0,0}};
    if (c) {
        // Keep the existing guard against layout expansion for small hosted
        // budgets. Larger budgets can use at least their full logical size.
        c->physical_limit=std::min<uint64_t>(PTRDIFF_MAX,std::max(c->physical_limit,live_limit));
        if (bigint) c->big=*bigint;
        if (blob) c->blob=*blob;
    }
    return c;
}
void syntrel_list_context_destroy(syntrel_list_context* c) {
    if (!c) return;
    // Invocation teardown, including failure paths: every runtime region is
    // going away. No callbacks or logical-account traversal during teardown.
    while (c->builders) unlink_builder(c,c->builders);
    while (c->head) {
        auto* list=c->head;
        detach(c,list);
        delete list;
    }
    delete c;
}
int32_t syntrel_list_status(const syntrel_list_context* c) {return c->status;}
uint64_t syntrel_list_live(const syntrel_list_context* c) {return c->account.live;}
uint64_t syntrel_list_peak(const syntrel_list_context* c) {return c->account.peak;}
uint64_t syntrel_list_work(const syntrel_list_context* c) {return c->work;}
uint32_t syntrel_list_live_error(const syntrel_list_context* c,uint64_t* requested,uint64_t* charged,uint64_t* limit) {
    using lang::detail::LiveCharge;
    if (!c->rejected_live || c->rejected_live==maximum) return 0;
    LiveCharge kind;
    if (c->status==SYNTREL_BIGINT_MEMORY && c->big.account) {
        *limit=c->big.account->limit;
        kind=LiveCharge::ListBigInt;
    } else if (c->status==SYNTREL_BLOB_MEMORY && c->blob.account) {
        *limit=c->blob.account->limit;
        kind=LiveCharge::List;
    } else if (c->status==SYNTREL_LIST_MEMORY) {
        *limit=c->account.limit;
        kind=LiveCharge::ListStorage;
    } else return 0;
    *requested=c->rejected_live;
    *charged=c->charged_live;
    return static_cast<uint32_t>(kind);
}
uint32_t syntrel_list_blob_live_error(const syntrel_list_context* c,uint64_t* requested,uint64_t* charged,uint64_t* limit) {
    return c->status==SYNTREL_BLOB_MEMORY?syntrel_list_live_error(c,requested,charged,limit):0;
}
uint32_t syntrel_list_work_error(const syntrel_list_context* c,uint64_t* needed,uint64_t* remaining) {
    *needed=c->rejected_work;
    *remaining=c->work_limit-c->work;
    return static_cast<uint32_t>(c->rejected_mode);
}
uint64_t syntrel_list_physical(const syntrel_list_context* c) {return c->physical;}
uint32_t syntrel_list_detach_mode(const syntrel_list* v,uint32_t local) {
    return static_cast<uint32_t>(local || v->written?CostKind::DetachShared:CostKind::DetachNonlocal);
}
uint64_t syntrel_list_slot_bytes(const syntrel_list* v,uint32_t used_only) {
    return used_only?v->count*v->descriptor->stride:v->slots.size();
}
uint64_t syntrel_list_length(const syntrel_list* v) {return v->count;}
uint64_t syntrel_list_encoded_size(const syntrel_list* v) {return v->wire_bytes;}
void syntrel_list_charge(const syntrel_list* v,Charge* out) {*out=v?v->charge:Charge{};}
const uint8_t* syntrel_list_at(const syntrel_list* v,int64_t index) {
    return v->identity || index<0 || static_cast<uint64_t>(index)>=v->count?nullptr:at(v,static_cast<uint64_t>(index));
}
int32_t syntrel_list_preflight_value(syntrel_list_context* c,const syntrel_list_value_summary* summary) {
    if (!summary) return c->status=SYNTREL_INTERNAL;
    if (summary->max_list>c->maximum) return c->status=SYNTREL_LIST_ELEMENTS;
    if (summary->max_bits>c->big.value_limit) return c->status=SYNTREL_BIGINT_BITS;
    if (summary->max_blob>c->blob.value_limit) return c->status=SYNTREL_BLOB_BYTES;
    Charge post;return c->status=preflight(c,summary->charge,{},post);
}
int32_t syntrel_list_preflight(syntrel_list_context* c,const Charge* total) {
    if (!total) return c->status=SYNTREL_INTERNAL;
    Charge post;return c->status=preflight(c,*total,{},post);
}
int32_t syntrel_list_measure_slot(syntrel_list_context* c,const syntrel_list_descriptor* d,const uint8_t* slot,Charge* total) {
    if (!total || !valid_descriptor(d)) return c->status=SYNTREL_INTERNAL;
    auto next=*total;
    if (!measure_slot(c,d,slot,next)) return c->status=SYNTREL_INTERNAL;
    *total=next;return c->status=SYNTREL_OK;
}
syntrel_list_builder* syntrel_list_begin(syntrel_list_context* c,const syntrel_list_descriptor* d,
    uint64_t count,const Charge* borrowed) {
    if (count>c->maximum) {c->status=SYNTREL_LIST_ELEMENTS;return nullptr;}
    if (!valid_descriptor(d)) {c->status=SYNTREL_INTERNAL;return nullptr;}
    auto physical=sat_mul(count,d->stride);
    if (physical>c->physical_limit-c->physical) {c->status=SYNTREL_LIST_PHYSICAL;return nullptr;}
    if (borrowed) {
        auto total=base_charge(d,count);add(total,*borrowed);
        Charge post;uint64_t work;
        if (auto code=preflight(c,total,{},post);code!=SYNTREL_OK) {c->status=code;return nullptr;}
        if (!work_fits(c,total,work)) {c->status=SYNTREL_LIST_WORK;return nullptr;}
    } else {
        // Even if a compiler caller omitted its full value prescan,
        // never allocate a builder whose own logical base cannot fit.
        Charge post;
        if (auto code=preflight(c,base_charge(d,count),{},post);code!=SYNTREL_OK) {c->status=code;return nullptr;}
    }
    // No logical charge changes until finish. Owned inputs are decoded into
    // existing accounts; borrowed inputs stay alive during this short fill.
    try {
        auto builder=std::make_unique<syntrel_list_builder>();
        builder->value=std::make_unique<syntrel_list>();
        builder->value->descriptor=d;builder->value->count=count;
        builder->value->slots.resize(static_cast<std::size_t>(physical));
        builder->borrowed=borrowed!=nullptr;
        if (borrowed) builder->expected=*borrowed;
        builder->next=c->builders;if(c->builders)c->builders->previous=builder.get();
        c->builders=builder.get();c->physical+=physical;c->status=SYNTREL_OK;
        return builder.release();
    } catch (const std::bad_alloc&) {c->rejected_live=0;c->status=SYNTREL_LIST_MEMORY;return nullptr;}
      catch (const std::length_error&) {c->rejected_live=0;c->status=SYNTREL_LIST_MEMORY;return nullptr;}
}
int32_t syntrel_list_put(syntrel_list_context* c,syntrel_list_builder* b,const uint8_t* slot) {
    auto* value=b->value.get();
    if (b->initialized>=value->count) return c->status=SYNTREL_INTERNAL;
    auto next=b->children;
    if (!measure_slot(c,value->descriptor,slot,next)) return c->status=SYNTREL_INTERNAL;
    std::memcpy(value->slots.data()+b->initialized*value->descriptor->stride,slot,static_cast<std::size_t>(value->descriptor->stride));
    value->wire_bytes=sat_add(value->wire_bytes,value->descriptor->encoded_size(slot));
    ++b->initialized;b->children=next;
    return c->status=SYNTREL_OK;
}
syntrel_list* syntrel_list_finish(syntrel_list_context* c,syntrel_list_builder* b) {
    auto* value=b->value.get();
    if (b->initialized!=value->count) return fail(c,SYNTREL_INTERNAL);
    auto base=base_charge(value->descriptor,value->count),total=base;
    add(total,b->children);
    Charge post;uint64_t work=0;
    if (b->borrowed) {
        if (b->children.bigint!=b->expected.bigint || b->children.blob!=b->expected.blob || b->children.list!=b->expected.list)
            return fail(c,SYNTREL_INTERNAL);
        if (auto code=preflight(c,total,{},post);code!=SYNTREL_OK) return fail(c,code);
        if (!work_fits(c,total,work)) return fail(c,SYNTREL_LIST_WORK);
        for (uint64_t i=0;i<value->count;++i)
            each_leaf(value->descriptor,at(value,i),[&](Ref r){pin(c,r);});
    } else {
        // Move the already-owned child register occurrences into the
        // physical object's child pins, without touching either count.
        if (total.bigint==maximum || total.blob==maximum || total.list==maximum) {
            c->rejected_live=maximum;
            return fail(c,total.bigint==maximum?SYNTREL_BIGINT_MEMORY:
                          total.blob==maximum?SYNTREL_BLOB_MEMORY:SYNTREL_LIST_MEMORY);
        }
        auto old=live(c);
        if (b->children.bigint>old.bigint || b->children.blob>old.blob || b->children.list>old.list)
            return fail(c,SYNTREL_INTERNAL);
        if (auto code=preflight(c,base,{},post);code!=SYNTREL_OK) return fail(c,code);
    }
    value->charge=total;
    auto* result=b->value.release();unlink_builder(c,b);
    publish(c,result,post,work);return result;
}
syntrel_list* syntrel_list_create(syntrel_list_context* c,const syntrel_list_descriptor* d,
    const uint8_t* slots,uint64_t count,int32_t spend) {
    if (count && !slots) return fail(c,SYNTREL_INTERNAL);
    return build(c,d,count,spend!=0,[&](uint64_t i){return slots+i*d->stride;});
}
syntrel_list* syntrel_list_repeat(syntrel_list_context* c,const syntrel_list_descriptor* d,
    const uint8_t* slot,uint64_t count) {
    if (!slot) return fail(c,SYNTREL_INTERNAL);
    return build<true>(c,d,count,true,[&](uint64_t){return slot;});
}
syntrel_list* syntrel_shared_create(syntrel_list_context* c,const syntrel_list_descriptor* d,const uint8_t* slot) {
    if (!slot) return fail(c,SYNTREL_INTERNAL);
    return build(c,d,1,false,[&](uint64_t){return slot;},true);
}
const uint8_t* syntrel_shared_get(const syntrel_list* v) {
    return v && v->identity?at(v,0):nullptr;
}
syntrel_list* syntrel_list_concat(syntrel_list_context* c,const syntrel_list* a,const syntrel_list* b) {
    if (a->identity || b->identity || a->descriptor!=b->descriptor) return fail(c,SYNTREL_INTERNAL);
    return build(c,a->descriptor,sat_add(a->count,b->count),true,[&](uint64_t i){return i<a->count?at(a,i):at(b,i-a->count);});
}
enum class AppendMode { Exclusive, CheckPins, Detach };
// A single element and a list suffix share the same allocation, copy
// and pin transaction. The payload is borrowed until publication.
static syntrel_list* extend_consuming(syntrel_list_context* c,syntrel_list* a,const uint8_t* slot,
                                       const syntrel_list* suffix,AppendMode mode,uint64_t shift=0,uint64_t hint=0) {
    if (!a || a->identity || !a->pins || (mode==AppendMode::Exclusive && a->pins!=1) ||
        (suffix?(suffix->identity || suffix->descriptor!=a->descriptor):!slot)) return fail(c,SYNTREL_INTERNAL);
    const auto count=suffix?suffix->count:1;
    if (count>c->maximum-a->count) return fail(c,SYNTREL_LIST_ELEMENTS);
    const auto* d=a->descriptor;
    Charge delta{0,0,d->logical_slot},post;
    uint64_t work=0,encoded=0;
    if (suffix) {
        delta=suffix->charge;
        delta.list-=lang::list_logical_header_charge;
        encoded=suffix->wire_bytes==maximum?maximum:suffix->wire_bytes-8;
        slot=suffix->slots.data();
    } else {
        if (!measure_slot(c,d,slot,delta)) return fail(c,SYNTREL_INTERNAL);
        encoded=d->encoded_size(slot);
    }
    if (auto code=preflight(c,delta,{},post);code!=SYNTREL_OK) return fail(c,code);
    const bool detach=(mode==AppendMode::Detach && !a->written) || a->pins!=1;
    auto cost=delta;
    if (detach) add(cost,a->charge);
    else if (shift) add(cost,{0,0,sat_mul(shift,d->logical_slot)});
    if (!work_fits(c,cost,work)) {
        if (mode==AppendMode::Detach && !a->written) c->rejected_mode=CostKind::DetachNonlocal;
        else if (detach) c->rejected_mode=CostKind::DetachShared;
        else c->rejected_mode=shift?CostKind::Shift:CostKind::Reuse;
        return fail(c,SYNTREL_LIST_WORK);
    }
    if (a->count+count>c->physical_limit/d->stride) return fail(c,SYNTREL_LIST_PHYSICAL);
    const auto offset=a->count*d->stride;
    const auto bytes=count*d->stride;
    const auto length=a->count+count;
    try {
        std::unique_ptr<syntrel_list> fresh;
        if (detach) {
            if (offset+bytes>c->physical_limit-c->physical) return fail(c,SYNTREL_LIST_PHYSICAL);
            fresh=std::make_unique<syntrel_list>();
            fresh->descriptor=d;
            fresh->slots.resize(offset+bytes);
        }
        auto* out=detach?fresh.get():a;
        if (detach) {
            if (offset) std::memcpy(out->slots.data(),a->slots.data(),offset);
            if (bytes) std::memcpy(out->slots.data()+offset,slot,bytes);
            c->physical+=offset+bytes;
        } else if (offset+bytes>a->slots.size()) {
            const auto available=(c->physical_limit-c->physical)/d->stride;
            const auto capacity=std::min({c->maximum,available,std::max(length,2*a->count)});
            if (capacity<length) return fail(c,SYNTREL_LIST_PHYSICAL);
            // Charge the actual append first. Never fail an otherwise valid
            // operation just because a speculative reservation cannot fit.
            std::vector<uint8_t> next;
            if (hint>capacity && hint<=c->maximum && hint<=available &&
                hint<=SYNTREL_LIST_RESERVE_BYTES/d->stride &&
                hint-a->count<=(c->account.limit-c->account.live)/d->logical_slot &&
                hint-a->count<=(c->work_limit-c->work)/d->logical_slot) {
                try {next.resize(hint*d->stride);}
                catch (const std::bad_alloc&) {} // Retry at the ordinary size.
            }
            if (next.empty()) next.resize(capacity*d->stride);
            if (offset) std::memcpy(next.data(),a->slots.data(),offset);
            std::memcpy(next.data()+offset,slot,bytes);
            c->physical+=next.size()-a->slots.size();
            a->slots.swap(next);
        } else if (bytes) std::memcpy(a->slots.data()+offset,slot,bytes);
        for (auto i=detach?uint64_t{0}:a->count;i<length;++i)
            each_leaf(d,at(out,i),[&](Ref r){pin(c,r);});
        out->count=length;
        out->written=true;
        out->wire_bytes=sat_add(a->wire_bytes,encoded);
        out->charge=a->charge;
        add(out->charge,delta);
        if (detach) {
            unpin(c,Ref{a,SYNTREL_PAYLOAD_LIST});
            publish(c,fresh.get(),post,work);
            return fresh.release();
        }
        c->work+=work;
        commit(c,post);c->status=SYNTREL_OK;
        return a;
    } catch (const std::bad_alloc&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
      catch (const std::length_error&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
}
static syntrel_list* detached(syntrel_list_context* c,bool nonlocal,syntrel_list* out) {
    // Successful builders may already have consumed the original handle.
    if (out) out->written=true;
    else if (c->status==SYNTREL_LIST_WORK)
        c->rejected_mode=nonlocal?CostKind::DetachNonlocal:CostKind::DetachShared;
    return out;
}
static syntrel_list* remove_copy(syntrel_list_context* c,const syntrel_list* a,uint64_t pos,syntrel_list* consumed) {
    return build(c,a->descriptor,a->count-1,true,[&](uint64_t i){
        return at(a,i+(i>=pos));
    },false,consumed);
}
syntrel_list* syntrel_list_remove_at(syntrel_list_context* c,const syntrel_list* a,int64_t index) {
    if (!a || a->identity || !a->pins) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,SYNTREL_INDEX);
    return remove_copy(c,a,index,nullptr);
}
syntrel_list* syntrel_list_remove_at_cow(syntrel_list_context* c,syntrel_list* a,int64_t index,uint32_t local) {
    if (!a || a->identity || !a->pins) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,SYNTREL_INDEX);
    const auto pos=static_cast<uint64_t>(index);
    const bool nonlocal=!local && !a->written;
    if (nonlocal || a->pins!=1) {
        auto* out=remove_copy(c,a,pos,a);
        return detached(c,nonlocal,out);
    }
    const auto* d=a->descriptor;
    auto* old=a->slots.data()+pos*d->stride;
    Charge removed{0,0,d->logical_slot},post;
    if (!measure_slot(c,d,old,removed)) return fail(c,SYNTREL_INTERNAL);
    if (auto code=preflight(c,{},removed,post);code!=SYNTREL_OK) return fail(c,code);
    uint64_t work=0;
    if (!work_fits(c,{0,0,sat_mul(a->count-pos,d->logical_slot)},work,CostKind::Shift)) return fail(c,SYNTREL_LIST_WORK);

    // Saturation is not invertible. Recalculate before releasing any child.
    if (a->wire_bytes==maximum) {
        uint64_t wire=8;
        for (uint64_t i=0;i<a->count;++i)
            if (i!=pos) wire=sat_add(wire,d->encoded_size(at(a,i)));
        a->wire_bytes=wire;
    } else a->wire_bytes-=d->encoded_size(old);
    // A vanished final chunk must not contribute to a later replacement.
    if (!a->summary.nodes.empty()) {
        c->physical-=a->summary.nodes.size()*sizeof(SlotSummary);
        a->summary={};
    }
    each_leaf(d,old,[&](Ref r){unpin(c,r);});
    --a->count;
    if (pos<a->count) std::memmove(old,old+d->stride,(a->count-pos)*d->stride);
    if (!a->count) {
        c->physical-=a->slots.size();
        std::vector<uint8_t>().swap(a->slots);
    }
    a->charge.bigint-=removed.bigint;
    a->charge.blob-=removed.blob;
    a->charge.list-=removed.list;
    a->written=true;
    c->work+=work;
    commit(c,post);c->status=SYNTREL_OK;
    return a;
}
static syntrel_list* insert_copy(syntrel_list_context* c,const syntrel_list* a,uint64_t pos,
                                 const uint8_t* slot,syntrel_list* consumed) {
    return build(c,a->descriptor,sat_add(a->count,1),true,[&](uint64_t i){
        return i==pos?slot:at(a,i-(i>pos));
    },false,consumed);
}
syntrel_list* syntrel_list_insert(syntrel_list_context* c,const syntrel_list* a,int64_t index,const uint8_t* slot) {
    if (!a || a->identity || !a->pins || !slot) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>a->count) return fail(c,SYNTREL_INDEX);
    return insert_copy(c,a,index,slot,nullptr);
}
syntrel_list* syntrel_list_insert_cow(syntrel_list_context* c,syntrel_list* a,int64_t index,
                                     const uint8_t* slot,uint32_t local) {
    if (!a || a->identity || !a->pins || !slot) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>a->count) return fail(c,SYNTREL_INDEX);
    const auto pos=static_cast<uint64_t>(index);
    const bool nonlocal=!local && !a->written;
    if (nonlocal || a->pins!=1) {
        auto* out=insert_copy(c,a,pos,slot,a);
        return detached(c,nonlocal,out);
    }
    const auto shift=a->count-pos;
    // Append first: checks and allocation precede the non-throwing move.
    // The slot may point inside the original allocation.
    auto* out=extend_consuming(c,a,slot,nullptr,AppendMode::Exclusive,shift);
    if (!out || !shift) return out;
    const auto stride=out->descriptor->stride;
    auto* first=out->slots.data()+pos*stride;
    auto* last=first+shift*stride;
    uint8_t temp[256];
    if (stride<=sizeof(temp)) {
        std::memcpy(temp,last,stride);
        std::memmove(first+stride,first,shift*stride);
        std::memcpy(first,temp,stride);
    } else std::rotate(first,last,last+stride);
    out->summary.indexed=std::min(out->summary.indexed,static_cast<std::size_t>(pos));
    return out;
}
syntrel_list* syntrel_list_concat_cow(syntrel_list_context* c,syntrel_list* a,const syntrel_list* b,uint32_t local) {
    return extend_consuming(c,a,nullptr,b,local?AppendMode::CheckPins:AppendMode::Detach);
}
syntrel_list* syntrel_list_replace_cow(syntrel_list_context* c,syntrel_list* a,int64_t index,
                                        const uint8_t* slot,uint32_t local) {
    if (!a || a->identity || !a->pins || !slot) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,SYNTREL_INDEX);
    const auto pos=static_cast<uint64_t>(index);
    const auto* d=a->descriptor;
    const bool nonlocal=!local && !a->written;
    if (nonlocal || a->pins!=1) {
        auto* out=build(c,d,a->count,true,[&](uint64_t i){return i==pos?slot:at(a,i);},false,a);
        return detached(c,nonlocal,out);
    }

    auto* old=a->slots.data()+pos*d->stride;
    Charge before{},after{},post;
    uint64_t work=0;
    // A unique slot already pins each occurrence, including duplicates.
    // Compare handles at the same typed offset, never charges or slot bytes.
    // Even unchanged references count towards the full replacement work.
    // Bound the match work and stack space independently of record width.
    // Save only changed pairs. No pin changes until every check succeeds.
    constexpr unsigned capacity=4;
    Ref acquire[capacity],release[capacity];
    uint64_t changed=0;
    // Remove one occurrence per side. The two tails are independent after
    // compaction, so every match must still compare the payload domains.
    auto compact=[&] {
        for (unsigned i=0;i<changed;) {
            unsigned j=0;
            while (j<changed && (acquire[i].value!=release[j].value ||
                                 acquire[i].kind!=release[j].kind)) ++j;
            if (j==changed) {++i;continue;}
            --changed;
            acquire[i]=acquire[changed];
            release[j]=release[changed];
        }
    };
    // A wholly new row needs only the fallback. Check for any candidate
    // using fixed bounds before doing the exact, domain-aware matching.
    auto overlaps=[&] {
        bool found=false;
        for (unsigned i=0;i<capacity;++i)
            for (unsigned j=0;j<capacity;++j)
                found|=acquire[i].value==release[j].value;
        return found;
    };
    for (uint64_t i=0;i<d->leaf_count;++i) {
        const auto incoming=slot_ref(slot,d->leaves[i]);
        const auto outgoing=slot_ref(old,d->leaves[i]);
        if (!valid_ref(c,incoming) || !valid_ref(c,outgoing)) return fail(c,SYNTREL_INTERNAL);
        const auto charge=measure(c,incoming);
        add(after,charge);
        if (incoming.value==outgoing.value) add(before,charge);
        else {
            // Once changed exceeds capacity we never consult the buffer
            // again. No pins have changed, so a full pass is still valid.
            if (changed==capacity && overlaps()) compact();
            if (changed<capacity) {
                acquire[changed]=incoming;
                release[changed]=outgoing;
            }
            ++changed;
            add(before,measure(c,outgoing));
        }
    }
    if (changed>=2 && changed<=capacity) compact();
    if (changed) {
        if (auto code=preflight(c,after,before,post);code!=SYNTREL_OK) return fail(c,code);
    }
    auto cost=after;
    add(cost,Charge{0,0,d->logical_slot});
    if (!work_fits(c,cost,work,CostKind::Reuse)) return fail(c,SYNTREL_LIST_WORK);

    if (!a->summary.nodes.empty() || a->wire_bytes==maximum) {
        const auto previous=a->summary.nodes.size();
        const auto required=a->summary.required(a->count);
        if (required>previous && required>(c->physical_limit-c->physical)/sizeof(SlotSummary))
            return fail(c,SYNTREL_LIST_PHYSICAL);
        try {
            auto sum=a->summary.replace(a->count,pos,[&](uint64_t i){
                auto* item=i==pos?slot:at(a,i);
                return SlotSummary{d->encoded_size(item)};
            });
            c->physical+=(a->summary.nodes.size()-previous)*sizeof(SlotSummary);
            a->wire_bytes=sat_add(8,sum.wire);
        } catch (const std::bad_alloc&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
          catch (const std::length_error&) {c->rejected_live=0;return fail(c,SYNTREL_LIST_MEMORY);}
    } else {
        a->wire_bytes=sat_add(a->wire_bytes-d->encoded_size(old),d->encoded_size(slot));
    }
    if (changed) {
        // Acquire every new owner before releasing any previous one.
        if (changed==1) {
            pin(c,acquire[0]);
            unpin(c,release[0]);
        } else if (changed<=capacity) {
            for (unsigned i=0;i<changed;++i) pin(c,acquire[i]);
            for (unsigned i=0;i<changed;++i) unpin(c,release[i]);
        } else {
            each_leaf(d,slot,[&](Ref r){pin(c,r);});
            each_leaf(d,old,[&](Ref r){unpin(c,r);});
        }
        a->charge.bigint-=before.bigint;a->charge.blob-=before.blob;a->charge.list-=before.list;
        add(a->charge,after);
        commit(c,post);
    }
    std::memmove(old,slot,d->stride);
    a->written=true;
    c->work+=work;
    c->status=SYNTREL_OK;
    return a;
}
syntrel_list* syntrel_list_append_reserved(syntrel_list_context* c,syntrel_list* a,const uint8_t* slot,uint64_t capacity) {
    return extend_consuming(c,a,slot,nullptr,AppendMode::Exclusive,0,capacity);
}
syntrel_list* syntrel_list_append_owned(syntrel_list_context* c,syntrel_list* a,const uint8_t* slot) {
    return extend_consuming(c,a,slot,nullptr,AppendMode::Exclusive);
}
syntrel_list* syntrel_list_append_cow(syntrel_list_context* c,syntrel_list* a,const uint8_t* slot,uint32_t local) {
    return extend_consuming(c,a,slot,nullptr,local?AppendMode::CheckPins:AppendMode::Detach);
}
syntrel_list* syntrel_list_append(syntrel_list_context* c,const syntrel_list* a,const uint8_t* slot) {
    if (a->identity) return fail(c,SYNTREL_INTERNAL);
    return build(c,a->descriptor,sat_add(a->count,1),true,[&](uint64_t i){return i<a->count?at(a,i):slot;});
}
syntrel_list* syntrel_list_replace(syntrel_list_context* c,const syntrel_list* a,int64_t index,const uint8_t* slot) {
    if (a->identity) return fail(c,SYNTREL_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,SYNTREL_INDEX);
    return build(c,a->descriptor,a->count,true,[&](uint64_t i){return i==static_cast<uint64_t>(index)?slot:at(a,i);});
}
syntrel_list* syntrel_list_slice(syntrel_list_context* c,const syntrel_list* a,uint32_t mask,int64_t start,int64_t stop,int64_t step) {
    if (a->identity || mask>7) return fail(c,SYNTREL_INTERNAL);
    return slice(c,a->descriptor,a->count,mask,start,stop,step,[&](uint64_t i){return at(a,i);});
}
syntrel_list* syntrel_array_slice(syntrel_list_context* c,const syntrel_list_descriptor* d,
    const uint8_t* slots,uint64_t count,uint64_t stride,uint32_t mask,int64_t start,int64_t stop,int64_t step) {
    // Zero-sized elements use the same one-byte placeholder for every index.
    if (!d || !slots || mask>7 || count>UINT32_MAX || (stride && count>SIZE_MAX/stride) ||
        d->stride!=std::max<uint64_t>(1,stride)) return fail(c,SYNTREL_INTERNAL);
    return slice(c,d,count,mask,start,stop,step,[&](uint64_t i){return slots+i*stride;});
}
int32_t syntrel_list_retain_one(syntrel_list_context* c,syntrel_list* v) {
    return transfer_lists<false>(c,v);
}
int32_t syntrel_list_release_one(syntrel_list_context* c,syntrel_list* v) {
    return transfer_lists<true>(c,v);
}
int32_t syntrel_list_retain_pair(syntrel_list_context* c,syntrel_list* a,syntrel_list* b) {
    return transfer_lists<false>(c,a,b);
}
int32_t syntrel_list_release_pair(syntrel_list_context* c,syntrel_list* a,syntrel_list* b) {
    return transfer_lists<true>(c,a,b);
}
int32_t syntrel_list_retain_triple(syntrel_list_context* c,syntrel_list* a,syntrel_list* b,syntrel_list* d) {
    return transfer_lists<false>(c,a,b,d);
}
int32_t syntrel_list_release_triple(syntrel_list_context* c,syntrel_list* a,syntrel_list* b,syntrel_list* d) {
    return transfer_lists<true>(c,a,b,d);
}
int32_t syntrel_list_exchange(syntrel_list_context* c,void* big_in,void* blob_in,syntrel_list* list_in,
                              void* big_out,void* blob_out,syntrel_list* list_out) {
    if (((big_in || big_out) && !c->big.ops) || ((blob_in || blob_out) && !c->blob.ops))
        return c->status=SYNTREL_INTERNAL;
    Charge incoming=measure_mixed(c,big_in,blob_in,nullptr,list_in,nullptr);
    Charge outgoing=measure_mixed(c,big_out,blob_out,nullptr,list_out,nullptr),post;
    if (auto code=preflight(c,incoming,outgoing,post);code!=SYNTREL_OK) return c->status=code;
    // The outgoing list may be the only physical owner of an incoming leaf.
    apply_mixed<false>(c,big_in,blob_in,nullptr,list_in,nullptr);
    apply_mixed<true>(c,big_out,blob_out,nullptr,list_out,nullptr);
    commit(c,post);
    return c->status=SYNTREL_OK;
}
int32_t syntrel_list_project(syntrel_list_context* c,void* selected,uint32_t kind,void* big,
                             void* x,void* y,syntrel_list* a,syntrel_list* b) {
    Ref keep{selected,kind};
    if (!valid_ref(c,keep) || (big && !c->big.ops) || ((x || y) && !c->blob.ops))
        return c->status=SYNTREL_INTERNAL;
    // The slot still owns every sibling. Count each occurrence for the
    // transient peak, even if it aliases the selected field.
    auto rest=measure_mixed(c,big,x,y,a,b);
    Charge amount=rest,post;
    add(amount,measure(c,keep));
    if (auto code=preflight(c,amount,{},post);code!=SYNTREL_OK) return c->status=code;
    pin(c,keep);
    commit(c,post);
    if (c->big.account) c->big.account->live-=rest.bigint;
    if (c->blob.account) c->blob.account->live-=rest.blob;
    c->account.live-=rest.list;
    return c->status=SYNTREL_OK;
}
int32_t syntrel_list_retain_mixed(syntrel_list_context* c,void* big,void* x,void* y,syntrel_list* a,syntrel_list* b) {
    return transfer_mixed<false>(c,big,x,y,a,b);
}
int32_t syntrel_list_release_mixed(syntrel_list_context* c,void* big,void* x,void* y,syntrel_list* a,syntrel_list* b) {
    return transfer_mixed<true>(c,big,x,y,a,b);
}
int32_t syntrel_list_transfer(syntrel_list_context* c,const Ref* acquire,uint64_t n,const Ref* release,uint64_t m) {
    if ((n && !acquire) || (m && !release)) return c->status=SYNTREL_INTERNAL;
    Charge a{},r{},post;
    for (uint64_t i=0;i<n;++i) {if (!valid_ref(c,acquire[i])) return c->status=SYNTREL_INTERNAL;add(a,measure(c,acquire[i]));}
    for (uint64_t i=0;i<m;++i) {if (!valid_ref(c,release[i])) return c->status=SYNTREL_INTERNAL;add(r,measure(c,release[i]));}
    if (auto code=preflight(c,a,r,post);code!=SYNTREL_OK) return c->status=code;
    for (uint64_t i=0;i<n;++i) pin(c,acquire[i]);
    for (uint64_t i=0;i<m;++i) unpin(c,release[i]);
    commit(c,post);
    return c->status=SYNTREL_OK;
}
int32_t syntrel_list_compare_work(syntrel_list_context* c,const Ref* operands,uint64_t count) {
    if (count && !operands) return c->status=SYNTREL_INTERNAL;
    Charge total{};
    for (uint64_t i=0;i<count;++i) {
        if (!valid_ref(c,operands[i])) return c->status=SYNTREL_INTERNAL;
        add(total,measure(c,operands[i]));
    }
    uint64_t work;
    if (!work_fits(c,total,work,CostKind::Compare)) return c->status=SYNTREL_LIST_WORK;
    c->work+=work;
    return c->status=SYNTREL_OK;
}
}

extern "C" const void* syntrel_list_task_ops() {
    using namespace lang::tasks;
    static const Domain ops{
        [](void* p,Memory& m,unsigned i,unsigned n)->void* {
            auto* parent=static_cast<syntrel_list_context*>(p);
            auto* c=syntrel_list_context_create(parent->maximum,credit(parent->account,i,n),
                parent->work_limit==maximum?maximum:share(parent->work_limit-parent->work,i,n),m.leaves[0],m.leaves[1]);
            if (c) c->physical_limit=share(parent->physical_limit-parent->physical,i,n);
            if (c) {m.parents[2]=&parent->account;m.accounts[2]=&c->account;}
            return c;
        },
        [](void* ctx,Memory& m,const void* input)->void* {
            auto* c=static_cast<syntrel_list_context*>(ctx);
            auto* source=static_cast<const syntrel_list*>(input);
            if (source->identity) {m.status=SYNTREL_INTERNAL;return nullptr;}
            if (auto code=syntrel_list_preflight(c,&source->charge)) {m.status=code;return nullptr;}
            auto* d=source->descriptor;
            auto* b=syntrel_list_begin(c,d,source->count,nullptr);
            if (!b) {m.status=c->status;return nullptr;}
            // Owned builder slots absorb each cloned child exactly once.
            std::vector<uint8_t> slot(source->count?d->stride:0);
            for (uint64_t i=0;i<source->count;++i) {
                // A failed worker discards its entire region, including the
                // unfinished builder and any dynamic leaves already cloned.
                if (i%256==0 && cancelled()) {m.status=SYNTREL_TASK_LIMIT;return nullptr;}
                std::memcpy(slot.data(),at(source,i),d->stride);
                for (uint64_t j=0;j<d->leaf_count;++j) {
                    auto leaf=d->leaves[j];
                    void* v;
                    std::memcpy(&v,slot.data()+leaf.offset,sizeof v);
                    v=m.copy(leaf.kind,v);
                    if (m.status) return nullptr;
                    std::memcpy(slot.data()+leaf.offset,&v,sizeof v);
                }
                if (auto code=syntrel_list_put(c,b,slot.data())) {m.status=code;return nullptr;}
            }
            auto* value=syntrel_list_finish(c,b);
            if (!value) m.status=c->status;
            return value;
        },
        [](void* ctx,void* value) {
            Ref ref{value,SYNTREL_PAYLOAD_LIST};
            syntrel_list_transfer(static_cast<syntrel_list_context*>(ctx),nullptr,0,&ref,1);
        },
        [](void* p,void* ctx,bool publish,bool observed) {
            auto* parent=static_cast<syntrel_list_context*>(p);
            auto* c=static_cast<syntrel_list_context*>(ctx);
            if (observed) parent->work=sat_add(parent->work,c->work);
            else if (parent->work_limit!=maximum) parent->work+=c->work_limit;
            if (publish) {
                parent->physical+=c->physical;
                adopt(parent,c,&syntrel_list::previous);
            }
            syntrel_list_context_destroy(c);
        }
    };
    return &ops;
}
