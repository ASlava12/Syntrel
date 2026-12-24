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
struct new_lang_list {
    lang::detail::ListSummary<SlotSummary> summary;
    const new_lang_list_descriptor* descriptor;
    uint64_t count;
    uint64_t wire_bytes{8};
    new_lang_payload_charge charge;
    std::vector<uint8_t> slots;
    uint64_t pins{1};
    bool identity{};
    new_lang_list *previous{},*next{};
};
struct new_lang_list_builder {
    std::unique_ptr<new_lang_list> value;
    uint64_t initialized{};
    bool borrowed{};
    new_lang_payload_charge expected{},children{};
    new_lang_list_builder *previous{},*next{};
};
namespace {

constexpr uint64_t maximum_physical=64u*1024*1024;
constexpr uint64_t maximum=std::numeric_limits<uint64_t>::max();
using Charge=new_lang_payload_charge;
using Ref=new_lang_payload_ref;
uint64_t sat_add(uint64_t a,uint64_t b) {return b>maximum-a?maximum:a+b;}
uint64_t sat_mul(uint64_t a,uint64_t b) {return a && b>maximum/a?maximum:a*b;}
void add(Charge& a,Charge b) {
    a.bigint=sat_add(a.bigint,b.bigint);a.blob=sat_add(a.blob,b.blob);a.list=sat_add(a.list,b.list);
}
new_lang_list* fail(new_lang_list_context* c,int32_t error) {c->status=error;return nullptr;}
const new_lang_payload_domain& domain(new_lang_list_context* c,uint32_t kind) {
    return kind==NEW_LANG_PAYLOAD_BIG?c->big:c->blob;
}
bool valid_domain(const new_lang_payload_domain* d) {
    return !d || (d->context && d->account && d->ops && d->ops->measure && d->ops->pin && d->ops->unpin &&
        d->account->live<=d->account->limit);
}
bool valid_ref(new_lang_list_context* c,Ref ref) {
    return ref.kind<=NEW_LANG_PAYLOAD_LIST && (!ref.value || ref.kind==NEW_LANG_PAYLOAD_LIST || domain(c,ref.kind).ops);
}
Charge measure(new_lang_list_context* c,Ref ref) {
    if (!ref.value) return {};
    if (ref.kind==NEW_LANG_PAYLOAD_LIST) return static_cast<new_lang_list*>(ref.value)->charge;
    auto bytes=domain(c,ref.kind).ops->measure(ref.value);
    return ref.kind==NEW_LANG_PAYLOAD_BIG?Charge{bytes,0,0}:Charge{0,bytes,0};
}
void pin(new_lang_list_context* c,Ref ref) {
    if (!ref.value) return;
    if (ref.kind==NEW_LANG_PAYLOAD_LIST) ++static_cast<new_lang_list*>(ref.value)->pins;
    else domain(c,ref.kind).ops->pin(ref.value);
}
bool valid_descriptor(const new_lang_list_descriptor* d) {
    if (!d || !d->encoded_size || !d->stride || !d->logical_slot || d->logical_slot<lang::list_logical_slot_base_charge || d->stride>maximum_physical ||
        (d->leaf_count && !d->leaves) || d->leaf_count>d->stride/sizeof(void*)) return false;
    uint64_t end=0;
    for (uint64_t i=0;i<d->leaf_count;++i) {
        auto l=d->leaves[i];
        if (l.kind>NEW_LANG_PAYLOAD_LIST || l.offset<end || l.offset>d->stride || d->stride-l.offset<sizeof(void*)) return false;
        end=l.offset+sizeof(void*);
    }
    return true;
}
template<class Visit>
void each_leaf(const new_lang_list_descriptor* d,const uint8_t* slot,const Visit& visit) {
    for (uint64_t i=0;i<d->leaf_count;++i) {
        auto l=d->leaves[i];
        void* value=nullptr;
        std::memcpy(&value,slot+l.offset,sizeof value);
        visit(Ref{value,l.kind});
    }
}
const uint8_t* at(const new_lang_list* list,uint64_t index) {
    return list->slots.data()+index*list->descriptor->stride;
}
void detach(new_lang_list_context* c,new_lang_list* list) {
    if (list->previous) list->previous->next=list->next;else c->head=list->next;
    if (list->next) list->next->previous=list->previous;
    c->physical-=list->slots.size()+list->summary.nodes.size()*sizeof(SlotSummary);
}
void unpin(new_lang_list_context* c,Ref ref) {
    // At zero pins a node is unreachable. Detach it from the region and
    // reuse its link so even the last release under memory pressure is safe.
    new_lang_list* pending=nullptr;
    auto drop=[&](Ref child) {
        if (!child.value) return;
        if (child.kind!=NEW_LANG_PAYLOAD_LIST) {
            const auto& d=domain(c,child.kind);
            d.ops->unpin(d.context,child.value);
            return;
        }
        auto* list=static_cast<new_lang_list*>(child.value);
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
Charge live(new_lang_list_context* c) {
    return {c->big.account?c->big.account->live:0,c->blob.account?c->blob.account->live:0,c->account.live};
}
int32_t preflight(new_lang_list_context* c,Charge acquire,Charge release,Charge& post) {
    post=live(c);
    if (release.bigint>post.bigint || release.blob>post.blob || release.list>post.list) return NEW_LANG_INTERNAL;
    post.bigint-=release.bigint;post.blob-=release.blob;post.list-=release.list;
    const Charge limit{c->big.account?c->big.account->limit:0,c->blob.account?c->blob.account->limit:0,c->account.limit};
    if (acquire.bigint==maximum || acquire.bigint>limit.bigint-post.bigint) return NEW_LANG_BIGINT_MEMORY;
    if (acquire.blob==maximum || acquire.blob>limit.blob-post.blob) return NEW_LANG_BLOB_MEMORY;
    if (acquire.list==maximum || acquire.list>limit.list-post.list) return NEW_LANG_LIST_MEMORY;
    post.bigint+=acquire.bigint;post.blob+=acquire.blob;post.list+=acquire.list;
    return NEW_LANG_OK;
}
void commit(new_lang_list_context* c,Charge post) {
    auto set=[](new_lang_payload_account* a,uint64_t n) {if(a){a->live=n;a->peak=std::max(a->peak,n);}};
    set(c->big.account,post.bigint);set(c->blob.account,post.blob);set(&c->account,post.list);
}
bool work_fits(new_lang_list_context* c,Charge amount,uint64_t& work) {
    work=0;
    if (!amount.list) return true;
    auto remaining=c->work_limit-c->work;
    for (auto n:{amount.list,amount.bigint,amount.blob}) {
        if (n==maximum || n>remaining) return false;
        remaining-=n;work+=n;
    }
    return true;
}
bool measure_slot(new_lang_list_context* c,const new_lang_list_descriptor* d,const uint8_t* slot,Charge& total) {
    if (!slot) return false;
    bool valid=true;
    each_leaf(d,slot,[&](Ref r){
        if (!valid_ref(c,r)) {valid=false;return;}
        add(total,measure(c,r));
    });
    return valid;
}
Charge base_charge(const new_lang_list_descriptor* d,uint64_t count) {
    return {0,0,sat_add(lang::list_logical_header_charge,sat_mul(d->logical_slot,count))};
}
void publish(new_lang_list_context* c,new_lang_list* value,Charge post,uint64_t work) {
    value->next=c->head;
    if (c->head) c->head->previous=value;
    c->head=value;c->work+=work;
    commit(c,post);c->status=NEW_LANG_OK;
}
void unlink_builder(new_lang_list_context* c,new_lang_list_builder* builder) {
    if (builder->previous) builder->previous->next=builder->next;
    else c->builders=builder->next;
    if (builder->next) builder->next->previous=builder->previous;
    if (builder->value) c->physical-=builder->value->slots.size();
    delete builder;
}
template<bool Repeat=false,class Slot>
new_lang_list* build(new_lang_list_context* c,const new_lang_list_descriptor* d,uint64_t count,bool spend,const Slot& slot,bool shared=false,new_lang_list* consumed=nullptr) {
    if (!shared && count>c->maximum) return fail(c,NEW_LANG_LIST_ELEMENTS);
    if (!valid_descriptor(d)) return fail(c,NEW_LANG_INTERNAL);
    auto physical=sat_mul(count,d->stride);
    // The noncompact LLVM enum representation can far exceed the logical
    // slot charge. Reject before any traversal requiring invalid offsets.
    if (physical>c->physical_limit-c->physical) return fail(c,NEW_LANG_LIST_PHYSICAL);
    Charge total=base_charge(d,count);
    if constexpr (Repeat) {
        Charge item{};
        if (count && !measure_slot(c,d,slot(0),item)) return fail(c,NEW_LANG_INTERNAL);
        add(total,{sat_mul(count,item.bigint),sat_mul(count,item.blob),sat_mul(count,item.list)});
    } else {
        for (uint64_t i=0;i<count;++i)
            if (!measure_slot(c,d,slot(i),total)) return fail(c,NEW_LANG_INTERNAL);
    }
    Charge post;
    if (auto code=preflight(c,total,consumed?consumed->charge:Charge{},post);code!=NEW_LANG_OK) return fail(c,code);
    uint64_t work=0;
    if (spend && !work_fits(c,total,work)) return fail(c,NEW_LANG_LIST_WORK);
    try {
        auto value=std::make_unique<new_lang_list>();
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
        if (consumed) unpin(c,Ref{consumed,NEW_LANG_PAYLOAD_LIST});
        c->physical+=physical;publish(c,value.get(),post,work);
        return value.release();
    } catch (const std::bad_alloc&) {return fail(c,NEW_LANG_LIST_MEMORY);}
      catch (const std::length_error&) {return fail(c,NEW_LANG_LIST_MEMORY);}
}
template<class Slot>
new_lang_list* slice(new_lang_list_context* c,const new_lang_list_descriptor* d,uint64_t count,
                     uint32_t mask,int64_t start,int64_t stop,int64_t step,const Slot& slot) {
    // The public compiler-owned index normalization maps INT64_MIN to
    // -INT64_MAX; accept the defensive runtime boundary consistently.
    auto normalize=[](int64_t x){return std::max(x,-std::numeric_limits<int64_t>::max());};
    auto p=lang::sequence::plan(count,mask,normalize(start),normalize(stop),normalize(step));
    if (p.error!=lang::sequence::Error::None)
        return fail(c,p.error==lang::sequence::Error::Bounds?NEW_LANG_SLICE_BOUNDS:NEW_LANG_SLICE_STEP);
    return build(c,d,p.count,true,[&](uint64_t i) {
        // Plan count guarantees the product lies inside the source.
        return slot(static_cast<uint64_t>(p.first+static_cast<int64_t>(i)*p.stride));
    });
}
}
extern "C" {
new_lang_list_context* new_lang_list_context_create(uint64_t elements,uint64_t live_limit,uint64_t work_limit,
    const new_lang_payload_domain* bigint,const new_lang_payload_domain* blob) {
    if (elements>lang::maximum_list_elements || !valid_domain(bigint) || !valid_domain(blob) ||
        (bigint && blob && bigint->account==blob->account)) return nullptr;
    auto* c=new(std::nothrow) new_lang_list_context{elements,work_limit,0,0,{live_limit,0,0}};
    if (c) {
        // Keep the existing guard against layout expansion for small hosted
        // budgets. Larger budgets can use at least their full logical size.
        c->physical_limit=std::min<uint64_t>(PTRDIFF_MAX,std::max(c->physical_limit,live_limit));
        if (bigint) c->big=*bigint;
        if (blob) c->blob=*blob;
    }
    return c;
}
void new_lang_list_context_destroy(new_lang_list_context* c) {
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
int32_t new_lang_list_status(const new_lang_list_context* c) {return c->status;}
uint64_t new_lang_list_live(const new_lang_list_context* c) {return c->account.live;}
uint64_t new_lang_list_peak(const new_lang_list_context* c) {return c->account.peak;}
uint64_t new_lang_list_work(const new_lang_list_context* c) {return c->work;}
uint64_t new_lang_list_physical(const new_lang_list_context* c) {return c->physical;}
uint64_t new_lang_list_length(const new_lang_list* v) {return v->count;}
uint64_t new_lang_list_encoded_size(const new_lang_list* v) {return v->wire_bytes;}
void new_lang_list_charge(const new_lang_list* v,Charge* out) {*out=v?v->charge:Charge{};}
const uint8_t* new_lang_list_at(const new_lang_list* v,int64_t index) {
    return v->identity || index<0 || static_cast<uint64_t>(index)>=v->count?nullptr:at(v,static_cast<uint64_t>(index));
}
int32_t new_lang_list_preflight_value(new_lang_list_context* c,const new_lang_list_value_summary* summary) {
    if (!summary) return c->status=NEW_LANG_INTERNAL;
    if (summary->max_list>c->maximum) return c->status=NEW_LANG_LIST_ELEMENTS;
    if (summary->max_bits>c->big.value_limit) return c->status=NEW_LANG_BIGINT_BITS;
    if (summary->max_blob>c->blob.value_limit) return c->status=NEW_LANG_BLOB_BYTES;
    Charge post;return c->status=preflight(c,summary->charge,{},post);
}
int32_t new_lang_list_preflight(new_lang_list_context* c,const Charge* total) {
    if (!total) return c->status=NEW_LANG_INTERNAL;
    Charge post;return c->status=preflight(c,*total,{},post);
}
int32_t new_lang_list_measure_slot(new_lang_list_context* c,const new_lang_list_descriptor* d,const uint8_t* slot,Charge* total) {
    if (!total || !valid_descriptor(d)) return c->status=NEW_LANG_INTERNAL;
    auto next=*total;
    if (!measure_slot(c,d,slot,next)) return c->status=NEW_LANG_INTERNAL;
    *total=next;return c->status=NEW_LANG_OK;
}
new_lang_list_builder* new_lang_list_begin(new_lang_list_context* c,const new_lang_list_descriptor* d,
    uint64_t count,const Charge* borrowed) {
    if (count>c->maximum) {c->status=NEW_LANG_LIST_ELEMENTS;return nullptr;}
    if (!valid_descriptor(d)) {c->status=NEW_LANG_INTERNAL;return nullptr;}
    auto physical=sat_mul(count,d->stride);
    if (physical>c->physical_limit-c->physical) {c->status=NEW_LANG_LIST_PHYSICAL;return nullptr;}
    if (borrowed) {
        auto total=base_charge(d,count);add(total,*borrowed);
        Charge post;uint64_t work;
        if (auto code=preflight(c,total,{},post);code!=NEW_LANG_OK) {c->status=code;return nullptr;}
        if (!work_fits(c,total,work)) {c->status=NEW_LANG_LIST_WORK;return nullptr;}
    } else {
        // Even if a compiler caller omitted its full value prescan,
        // never allocate a builder whose own logical base cannot fit.
        Charge post;
        if (auto code=preflight(c,base_charge(d,count),{},post);code!=NEW_LANG_OK) {c->status=code;return nullptr;}
    }
    // No logical charge changes until finish. Owned inputs are decoded into
    // existing accounts; borrowed inputs stay alive during this short fill.
    try {
        auto builder=std::make_unique<new_lang_list_builder>();
        builder->value=std::make_unique<new_lang_list>();
        builder->value->descriptor=d;builder->value->count=count;
        builder->value->slots.resize(static_cast<std::size_t>(physical));
        builder->borrowed=borrowed!=nullptr;
        if (borrowed) builder->expected=*borrowed;
        builder->next=c->builders;if(c->builders)c->builders->previous=builder.get();
        c->builders=builder.get();c->physical+=physical;c->status=NEW_LANG_OK;
        return builder.release();
    } catch (const std::bad_alloc&) {c->status=NEW_LANG_LIST_MEMORY;return nullptr;}
      catch (const std::length_error&) {c->status=NEW_LANG_LIST_MEMORY;return nullptr;}
}
int32_t new_lang_list_put(new_lang_list_context* c,new_lang_list_builder* b,const uint8_t* slot) {
    auto* value=b->value.get();
    if (b->initialized>=value->count) return c->status=NEW_LANG_INTERNAL;
    auto next=b->children;
    if (!measure_slot(c,value->descriptor,slot,next)) return c->status=NEW_LANG_INTERNAL;
    std::memcpy(value->slots.data()+b->initialized*value->descriptor->stride,slot,static_cast<std::size_t>(value->descriptor->stride));
    value->wire_bytes=sat_add(value->wire_bytes,value->descriptor->encoded_size(slot));
    ++b->initialized;b->children=next;
    return c->status=NEW_LANG_OK;
}
new_lang_list* new_lang_list_finish(new_lang_list_context* c,new_lang_list_builder* b) {
    auto* value=b->value.get();
    if (b->initialized!=value->count) return fail(c,NEW_LANG_INTERNAL);
    auto base=base_charge(value->descriptor,value->count),total=base;
    add(total,b->children);
    Charge post;uint64_t work=0;
    if (b->borrowed) {
        if (b->children.bigint!=b->expected.bigint || b->children.blob!=b->expected.blob || b->children.list!=b->expected.list)
            return fail(c,NEW_LANG_INTERNAL);
        if (auto code=preflight(c,total,{},post);code!=NEW_LANG_OK) return fail(c,code);
        if (!work_fits(c,total,work)) return fail(c,NEW_LANG_LIST_WORK);
        for (uint64_t i=0;i<value->count;++i)
            each_leaf(value->descriptor,at(value,i),[&](Ref r){pin(c,r);});
    } else {
        // Move the already-owned child register occurrences into the
        // physical object's child pins, without touching either count.
        if (total.bigint==maximum) return fail(c,NEW_LANG_BIGINT_MEMORY);
        if (total.blob==maximum) return fail(c,NEW_LANG_BLOB_MEMORY);
        if (total.list==maximum) return fail(c,NEW_LANG_LIST_MEMORY);
        auto old=live(c);
        if (b->children.bigint>old.bigint || b->children.blob>old.blob || b->children.list>old.list)
            return fail(c,NEW_LANG_INTERNAL);
        if (auto code=preflight(c,base,{},post);code!=NEW_LANG_OK) return fail(c,code);
    }
    value->charge=total;
    auto* result=b->value.release();unlink_builder(c,b);
    publish(c,result,post,work);return result;
}
new_lang_list* new_lang_list_create(new_lang_list_context* c,const new_lang_list_descriptor* d,
    const uint8_t* slots,uint64_t count,int32_t spend) {
    if (count && !slots) return fail(c,NEW_LANG_INTERNAL);
    return build(c,d,count,spend!=0,[&](uint64_t i){return slots+i*d->stride;});
}
new_lang_list* new_lang_list_repeat(new_lang_list_context* c,const new_lang_list_descriptor* d,
    const uint8_t* slot,uint64_t count) {
    if (!slot) return fail(c,NEW_LANG_INTERNAL);
    return build<true>(c,d,count,true,[&](uint64_t){return slot;});
}
new_lang_list* new_lang_shared_create(new_lang_list_context* c,const new_lang_list_descriptor* d,const uint8_t* slot) {
    if (!slot) return fail(c,NEW_LANG_INTERNAL);
    return build(c,d,1,false,[&](uint64_t){return slot;},true);
}
const uint8_t* new_lang_shared_get(const new_lang_list* v) {
    return v && v->identity?at(v,0):nullptr;
}
new_lang_list* new_lang_list_concat(new_lang_list_context* c,const new_lang_list* a,const new_lang_list* b) {
    if (a->identity || b->identity || a->descriptor!=b->descriptor) return fail(c,NEW_LANG_INTERNAL);
    return build(c,a->descriptor,sat_add(a->count,b->count),true,[&](uint64_t i){return i<a->count?at(a,i):at(b,i-a->count);});
}
enum class AppendMode { Exclusive, CheckPins, Detach };
// A single element and a list suffix share the same allocation, copy
// and pin transaction. The payload is borrowed until publication.
static new_lang_list* extend_consuming(new_lang_list_context* c,new_lang_list* a,const uint8_t* slot,
                                       const new_lang_list* suffix,AppendMode mode) {
    if (!a || a->identity || !a->pins || (mode==AppendMode::Exclusive && a->pins!=1) ||
        (suffix?(suffix->identity || suffix->descriptor!=a->descriptor):!slot)) return fail(c,NEW_LANG_INTERNAL);
    const auto count=suffix?suffix->count:1;
    if (count>c->maximum-a->count) return fail(c,NEW_LANG_LIST_ELEMENTS);
    const auto* d=a->descriptor;
    Charge delta{0,0,d->logical_slot},post;
    uint64_t work=0,encoded=0;
    if (suffix) {
        delta=suffix->charge;
        delta.list-=lang::list_logical_header_charge;
        encoded=suffix->wire_bytes==maximum?maximum:suffix->wire_bytes-8;
        slot=suffix->slots.data();
    } else {
        if (!measure_slot(c,d,slot,delta)) return fail(c,NEW_LANG_INTERNAL);
        encoded=d->encoded_size(slot);
    }
    if (auto code=preflight(c,delta,{},post);code!=NEW_LANG_OK) return fail(c,code);
    const bool detach=mode==AppendMode::Detach || a->pins!=1;
    auto cost=delta;
    if (detach) add(cost,a->charge);
    if (!work_fits(c,cost,work)) return fail(c,NEW_LANG_LIST_WORK);
    if (a->count+count>c->physical_limit/d->stride) return fail(c,NEW_LANG_LIST_PHYSICAL);
    const auto offset=a->count*d->stride;
    const auto bytes=count*d->stride;
    const auto length=a->count+count;
    try {
        std::unique_ptr<new_lang_list> fresh;
        if (detach) {
            if (offset+bytes>c->physical_limit-c->physical) return fail(c,NEW_LANG_LIST_PHYSICAL);
            fresh=std::make_unique<new_lang_list>();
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
            if (capacity<length) return fail(c,NEW_LANG_LIST_PHYSICAL);
            std::vector<uint8_t> next(capacity*d->stride);
            if (offset) std::memcpy(next.data(),a->slots.data(),offset);
            std::memcpy(next.data()+offset,slot,bytes);
            c->physical+=next.size()-a->slots.size();
            a->slots.swap(next);
        } else if (bytes) std::memcpy(a->slots.data()+offset,slot,bytes);
        for (auto i=detach?uint64_t{0}:a->count;i<length;++i)
            each_leaf(d,at(out,i),[&](Ref r){pin(c,r);});
        out->count=length;
        out->wire_bytes=sat_add(a->wire_bytes,encoded);
        out->charge=a->charge;
        add(out->charge,delta);
        if (detach) {
            unpin(c,Ref{a,NEW_LANG_PAYLOAD_LIST});
            publish(c,fresh.get(),post,work);
            return fresh.release();
        }
        c->work+=work;
        commit(c,post);c->status=NEW_LANG_OK;
        return a;
    } catch (const std::bad_alloc&) {return fail(c,NEW_LANG_LIST_MEMORY);}
      catch (const std::length_error&) {return fail(c,NEW_LANG_LIST_MEMORY);}
}
new_lang_list* new_lang_list_concat_cow(new_lang_list_context* c,new_lang_list* a,const new_lang_list* b,uint32_t local) {
    return extend_consuming(c,a,nullptr,b,local?AppendMode::CheckPins:AppendMode::Detach);
}
new_lang_list* new_lang_list_replace_cow(new_lang_list_context* c,new_lang_list* a,int64_t index,
                                        const uint8_t* slot,uint32_t local) {
    if (!a || a->identity || !a->pins || !slot) return fail(c,NEW_LANG_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,NEW_LANG_INDEX);
    const auto pos=static_cast<uint64_t>(index);
    const auto* d=a->descriptor;
    if (!local || a->pins!=1)
        return build(c,d,a->count,true,[&](uint64_t i){return i==pos?slot:at(a,i);},false,a);

    auto* old=a->slots.data()+pos*d->stride;
    Charge before{},after{},post;
    uint64_t work=0;
    if (!measure_slot(c,d,slot,after) || !measure_slot(c,d,old,before))
        return fail(c,NEW_LANG_INTERNAL);
    if (auto code=preflight(c,after,before,post);code!=NEW_LANG_OK) return fail(c,code);
    auto cost=after;
    add(cost,Charge{0,0,d->logical_slot});
    if (!work_fits(c,cost,work)) return fail(c,NEW_LANG_LIST_WORK);

    if (!a->summary.nodes.empty() || a->wire_bytes==maximum) {
        const auto previous=a->summary.nodes.size();
        const auto required=a->summary.required(a->count);
        if (required>previous && required>(c->physical_limit-c->physical)/sizeof(SlotSummary))
            return fail(c,NEW_LANG_LIST_PHYSICAL);
        try {
            auto sum=a->summary.replace(a->count,pos,[&](uint64_t i){
                auto* item=i==pos?slot:at(a,i);
                return SlotSummary{d->encoded_size(item)};
            });
            c->physical+=(a->summary.nodes.size()-previous)*sizeof(SlotSummary);
            a->wire_bytes=sat_add(8,sum.wire);
        } catch (const std::bad_alloc&) {return fail(c,NEW_LANG_LIST_MEMORY);}
          catch (const std::length_error&) {return fail(c,NEW_LANG_LIST_MEMORY);}
    } else {
        a->wire_bytes=sat_add(a->wire_bytes-d->encoded_size(old),d->encoded_size(slot));
    }
    // Pin first: the incoming element may reference the outgoing one.
    each_leaf(d,slot,[&](Ref r){pin(c,r);});
    each_leaf(d,old,[&](Ref r){unpin(c,r);});
    std::memmove(old,slot,d->stride);
    a->charge.bigint-=before.bigint;a->charge.blob-=before.blob;a->charge.list-=before.list;
    add(a->charge,after);
    c->work+=work;
    commit(c,post);c->status=NEW_LANG_OK;
    return a;
}
new_lang_list* new_lang_list_append_owned(new_lang_list_context* c,new_lang_list* a,const uint8_t* slot) {
    return extend_consuming(c,a,slot,nullptr,AppendMode::Exclusive);
}
new_lang_list* new_lang_list_append_cow(new_lang_list_context* c,new_lang_list* a,const uint8_t* slot,uint32_t local) {
    return extend_consuming(c,a,slot,nullptr,local?AppendMode::CheckPins:AppendMode::Detach);
}
new_lang_list* new_lang_list_append(new_lang_list_context* c,const new_lang_list* a,const uint8_t* slot) {
    if (a->identity) return fail(c,NEW_LANG_INTERNAL);
    return build(c,a->descriptor,sat_add(a->count,1),true,[&](uint64_t i){return i<a->count?at(a,i):slot;});
}
new_lang_list* new_lang_list_replace(new_lang_list_context* c,const new_lang_list* a,int64_t index,const uint8_t* slot) {
    if (a->identity) return fail(c,NEW_LANG_INTERNAL);
    if (index<0 || static_cast<uint64_t>(index)>=a->count) return fail(c,NEW_LANG_INDEX);
    return build(c,a->descriptor,a->count,true,[&](uint64_t i){return i==static_cast<uint64_t>(index)?slot:at(a,i);});
}
new_lang_list* new_lang_list_slice(new_lang_list_context* c,const new_lang_list* a,uint32_t mask,int64_t start,int64_t stop,int64_t step) {
    if (a->identity || mask>7) return fail(c,NEW_LANG_INTERNAL);
    return slice(c,a->descriptor,a->count,mask,start,stop,step,[&](uint64_t i){return at(a,i);});
}
new_lang_list* new_lang_array_slice(new_lang_list_context* c,const new_lang_list_descriptor* d,
    const uint8_t* slots,uint64_t count,uint64_t stride,uint32_t mask,int64_t start,int64_t stop,int64_t step) {
    // Zero-sized elements use the same one-byte placeholder for every index.
    if (!d || !slots || mask>7 || count>UINT32_MAX || (stride && count>SIZE_MAX/stride) ||
        d->stride!=std::max<uint64_t>(1,stride)) return fail(c,NEW_LANG_INTERNAL);
    return slice(c,d,count,mask,start,stop,step,[&](uint64_t i){return slots+i*stride;});
}
int32_t new_lang_list_transfer(new_lang_list_context* c,const Ref* acquire,uint64_t n,const Ref* release,uint64_t m) {
    if ((n && !acquire) || (m && !release)) return c->status=NEW_LANG_INTERNAL;
    Charge a{},r{},post;
    for (uint64_t i=0;i<n;++i) {if (!valid_ref(c,acquire[i])) return c->status=NEW_LANG_INTERNAL;add(a,measure(c,acquire[i]));}
    for (uint64_t i=0;i<m;++i) {if (!valid_ref(c,release[i])) return c->status=NEW_LANG_INTERNAL;add(r,measure(c,release[i]));}
    if (auto code=preflight(c,a,r,post);code!=NEW_LANG_OK) return c->status=code;
    for (uint64_t i=0;i<n;++i) pin(c,acquire[i]);
    for (uint64_t i=0;i<m;++i) unpin(c,release[i]);
    commit(c,post);
    return c->status=NEW_LANG_OK;
}
int32_t new_lang_list_compare_work(new_lang_list_context* c,const Ref* operands,uint64_t count) {
    if (count && !operands) return c->status=NEW_LANG_INTERNAL;
    Charge total{};
    for (uint64_t i=0;i<count;++i) {
        if (!valid_ref(c,operands[i])) return c->status=NEW_LANG_INTERNAL;
        add(total,measure(c,operands[i]));
    }
    uint64_t work;
    if (!work_fits(c,total,work)) return c->status=NEW_LANG_LIST_WORK;
    c->work+=work;
    return c->status=NEW_LANG_OK;
}
}

extern "C" const void* new_lang_list_task_ops() {
    using namespace lang::tasks;
    static const Domain ops{
        [](void* p,Memory& m,unsigned i,unsigned n)->void* {
            auto* parent=static_cast<new_lang_list_context*>(p);
            auto* c=new_lang_list_context_create(parent->maximum,credit(parent->account,i,n),
                parent->work_limit==maximum?maximum:share(parent->work_limit-parent->work,i,n),m.leaves[0],m.leaves[1]);
            if (c) c->physical_limit=share(parent->physical_limit-parent->physical,i,n);
            if (c) {m.parents[2]=&parent->account;m.accounts[2]=&c->account;}
            return c;
        },
        [](void* ctx,Memory& m,const void* input)->void* {
            auto* c=static_cast<new_lang_list_context*>(ctx);
            auto* source=static_cast<const new_lang_list*>(input);
            if (source->identity) {m.status=NEW_LANG_INTERNAL;return nullptr;}
            if (auto code=new_lang_list_preflight(c,&source->charge)) {m.status=code;return nullptr;}
            auto* d=source->descriptor;
            auto* b=new_lang_list_begin(c,d,source->count,nullptr);
            if (!b) {m.status=c->status;return nullptr;}
            // Owned builder slots absorb each cloned child exactly once.
            std::vector<uint8_t> slot(source->count?d->stride:0);
            for (uint64_t i=0;i<source->count;++i) {
                // A failed worker discards its entire region, including the
                // unfinished builder and any dynamic leaves already cloned.
                if (i%256==0 && cancelled()) {m.status=NEW_LANG_TASK_LIMIT;return nullptr;}
                std::memcpy(slot.data(),at(source,i),d->stride);
                for (uint64_t j=0;j<d->leaf_count;++j) {
                    auto leaf=d->leaves[j];
                    void* v;
                    std::memcpy(&v,slot.data()+leaf.offset,sizeof v);
                    v=m.copy(leaf.kind,v);
                    if (m.status) return nullptr;
                    std::memcpy(slot.data()+leaf.offset,&v,sizeof v);
                }
                if (auto code=new_lang_list_put(c,b,slot.data())) {m.status=code;return nullptr;}
            }
            auto* value=new_lang_list_finish(c,b);
            if (!value) m.status=c->status;
            return value;
        },
        [](void* ctx,void* value) {
            Ref ref{value,NEW_LANG_PAYLOAD_LIST};
            new_lang_list_transfer(static_cast<new_lang_list_context*>(ctx),nullptr,0,&ref,1);
        },
        [](void* p,void* ctx,bool publish,bool observed) {
            auto* parent=static_cast<new_lang_list_context*>(p);
            auto* c=static_cast<new_lang_list_context*>(ctx);
            if (observed) parent->work=sat_add(parent->work,c->work);
            else if (parent->work_limit!=maximum) parent->work+=c->work_limit;
            if (publish) {
                parent->physical+=c->physical;
                adopt(parent,c,&new_lang_list::previous);
            }
            new_lang_list_context_destroy(c);
        }
    };
    return &ops;
}
