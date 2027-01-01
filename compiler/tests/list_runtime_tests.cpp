#include "lang/list_runtime.h"
#include "lang/data_profile.hpp"
#include "lang/bigint_runtime.h"
#include "lang/blob_runtime.h"
#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include <tuple>

namespace {
std::size_t checks;
void check(bool ok,const char* what) {++checks;if (!ok) throw std::runtime_error(what);}
using Context=std::unique_ptr<syntrel_list_context,decltype(&syntrel_list_context_destroy)>;
using Big=std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>;
using Blob=std::unique_ptr<syntrel_blob_context,decltype(&syntrel_blob_context_destroy)>;
Context context(uint64_t max,uint64_t live,uint64_t work,const syntrel_payload_domain* big=nullptr,const syntrel_payload_domain* blob=nullptr) {
    return {syntrel_list_context_create(max,live,work,big,blob),syntrel_list_context_destroy};
}
using Ref=syntrel_payload_ref;
Ref ref(syntrel_list* l) {return {l,SYNTREL_PAYLOAD_LIST};}
Ref ref(syntrel_big* v) {return {v,SYNTREL_PAYLOAD_BIG};}
Ref ref(syntrel_blob* v) {return {v,SYNTREL_PAYLOAD_BLOB};}
void release(syntrel_list_context* c,Ref r) {
    check(syntrel_list_transfer(c,nullptr,0,&r,1)==SYNTREL_OK,"release");
}
template<class T> const uint8_t* bytes(const T& value) {return reinterpret_cast<const uint8_t*>(&value);}
template<class T> T load(const syntrel_list* list,int64_t i) {
    T value{};
    auto* p=syntrel_list_at(list,i);
    if (!p) throw std::runtime_error("missing slot");
    std::memcpy(&value,p,sizeof value);return value;
}
void array_slices() {
    const syntrel_list_descriptor d{sizeof(uint32_t),36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    const uint32_t values[]{7,8,9,10};
    auto c=context(2,104,104);
    auto slice=[&](uint64_t stride,int64_t step) {
        return syntrel_array_slice(c.get(),&d,bytes(values),4,stride,4,0,0,step);
    };
    check(!slice(1,2) && syntrel_list_status(c.get())==SYNTREL_INTERNAL,"reject mismatched physical stride");
    check(!slice(4,0) && syntrel_list_status(c.get())==SYNTREL_SLICE_STEP,"array zero step");
    check(!slice(4,1) && syntrel_list_status(c.get())==SYNTREL_LIST_ELEMENTS,"check output length");
    check(!syntrel_list_live(c.get()) && !syntrel_list_work(c.get()),"failed array slice charges nothing");
    auto* out=slice(4,-2);
    check(out && syntrel_list_length(out)==2 && load<uint32_t>(out,0)==10 && load<uint32_t>(out,1)==8,
          "array reverse stride under exact result budget");
    check(syntrel_list_live(c.get())==104 && syntrel_list_work(c.get())==104,"charge only selected elements");
}
void reserved_append() {
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto append=[&](uint64_t max,uint64_t live,uint64_t work,uint64_t hint,uint64_t expected) {
        auto c=context(max,live,work);
        auto* a=syntrel_list_create(c.get(),&d,nullptr,0,1);
        uint32_t first=42;
        check(a && syntrel_list_append_reserved(c.get(),a,bytes(first),hint)==a,"reserved append succeeds");
        check(syntrel_list_physical(c.get())==expected*4 && syntrel_list_slot_bytes(a,1)==4,"only capacity is reserved");
        check(syntrel_list_live(c.get())==68 && syntrel_list_work(c.get())==68 &&
              load<uint32_t>(a,0)==42 && syntrel_list_encoded_size(a)==12,"reservation leaves logical accounting intact");
        release(c.get(),ref(a));
        check(!syntrel_list_physical(c.get()),"release reserved slots");
    };
    append(8,1024,1024,8,8);
    append(7,1024,1024,8,1);
    append(8,68,1024,8,1);
    append(8,1024,68,8,1);
    append(8,1024,1024,UINT64_MAX,1);
    append(300000,20000000,20000000,300000,1);
    auto c=context(8,1024,32);
    auto* a=syntrel_list_create(c.get(),&d,nullptr,0,1);
    uint32_t value=7;
    check(!syntrel_list_append_reserved(c.get(),a,bytes(value),8) &&
          syntrel_list_status(c.get())==SYNTREL_LIST_WORK && !syntrel_list_physical(c.get()) &&
          !syntrel_list_length(a),"reject first append before reserving");
    release(c.get(),ref(a));
}
void owned_append() {
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto c=context(8,1024,32+5*36);
    auto* a=syntrel_list_create(c.get(),&d,nullptr,0,1);
    for (uint32_t i=0;i<5;++i) {
        auto slot=i==2?syntrel_list_at(a,1):bytes(i);
        check(syntrel_list_append_owned(c.get(),a,slot)==a,"append reuses exclusive header");
        check(load<uint32_t>(a,i)==(i==2?1:i),"append accepts a slot in the growing buffer");
    }
    check(syntrel_list_encoded_size(a)==28 && syntrel_list_physical(c.get())==32,"wire size excludes spare slots");
    check(syntrel_list_work(c.get())==212 && syntrel_list_live(c.get())==212,"only one charge per slot");
    uint32_t n=6;
    auto r=ref(a);
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"pin another owner");
    check(!syntrel_list_append_owned(c.get(),a,bytes(n)) && syntrel_list_status(c.get())==SYNTREL_INTERNAL,"reject nonexclusive append");
    release(c.get(),r);
    check(!syntrel_list_append_owned(c.get(),a,bytes(n)) && syntrel_list_status(c.get())==SYNTREL_LIST_WORK,"enforce work budget");
    uint64_t needed=0,remaining=0;
    auto mode=syntrel_list_work_error(c.get(),&needed,&remaining);
    check(mode==static_cast<uint32_t>(lang::detail::CostKind::Reuse) && needed==36 && remaining==0,
          "rejected Reuse reports the full charge and unspent credit");
    check(syntrel_list_length(a)==5 && syntrel_list_live(c.get())==212 && syntrel_list_work(c.get())==212,"failure preserves original");
    release(c.get(),r);
    check(!syntrel_list_physical(c.get()) && !syntrel_list_live(c.get()),"release capacity");
}
void cow_append() {
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    uint32_t initial=7,next=8;
    {
        auto c=context(8,104,172);
        auto* a=syntrel_list_create(c.get(),&d,bytes(initial),1,1);
        // Detaching a non-local value must be independent of host pins.
        auto* b=syntrel_list_append_cow(c.get(),a,syntrel_list_at(a,0),0);
        check(b && load<uint32_t>(b,1)==7 && syntrel_list_work(c.get())==172,"external storage pays for one detach");
        check(syntrel_list_live(c.get())==104 && syntrel_list_physical(c.get())==8,"release the last external pin");
        release(c.get(),ref(b));
    }
    for (auto work:{171u,208u}) {
        auto c=context(8,208,work);
        auto* a=syntrel_list_create(c.get(),&d,bytes(initial),1,1);
        auto r=ref(a);
        check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"pin list snapshot");
        auto* b=syntrel_list_append_cow(c.get(),a,syntrel_list_at(a,0),1);
        check(syntrel_list_length(a)==1 && load<uint32_t>(a,0)==7,"snapshot survives detach");
        if (work==171) {
            check(!b && syntrel_list_status(c.get())==SYNTREL_LIST_WORK,"charge detach before copying");
            uint64_t needed=0,remaining=0;
            auto mode=syntrel_list_work_error(c.get(),&needed,&remaining);
            check(mode==static_cast<uint32_t>(lang::detail::CostKind::DetachShared) && needed==104 && remaining==103,
                  "rejected DetachShared reports the full charge and unspent credit");
            check(syntrel_list_live(c.get())==136 && syntrel_list_work(c.get())==68 &&
                  syntrel_list_physical(c.get())==4,"failed detach preserves both owners and counters");
            release(c.get(),r);
        } else {
            check(b && b!=a && load<uint32_t>(b,1)==7 && syntrel_list_encoded_size(b)==16,"detach shared list");
            check(syntrel_list_live(c.get())==172 && syntrel_list_work(c.get())==172,"charge one copy");
            check(syntrel_list_append_cow(c.get(),b,bytes(next),0)==b,"second write across a call reuses detached buffer");
            check(syntrel_list_work(c.get())==208 && syntrel_list_peak(c.get())==208,"linear work and no double billing");
            release(c.get(),ref(b));
        }
        release(c.get(),r);
        check(!syntrel_list_live(c.get()) && !syntrel_list_physical(c.get()),"release both COW owners");
    }
}
void cow_remove() {
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    uint32_t data[]{1,2,3};
    for (auto work:{211u,212u}) {
        auto c=context(5,1024,work);
        auto* a=syntrel_list_create(c.get(),&d,bytes(data),3,1);
        for (auto i:{-1,3})
            check(!syntrel_list_remove_at_cow(c.get(),a,i,1) && syntrel_list_status(c.get())==SYNTREL_INDEX,
                  "remove requires an existing position");
        auto* out=syntrel_list_remove_at_cow(c.get(),a,1,1);
        if (work==211) {
            check(!out && syntrel_list_status(c.get())==SYNTREL_LIST_WORK &&
                  syntrel_list_length(a)==3 && load<uint32_t>(a,1)==2 && syntrel_list_work(c.get())==140 &&
                  syntrel_list_live(c.get())==140,"failed removal preserves contents and counters");
        } else {
            check(out==a && syntrel_list_length(a)==2 && load<uint32_t>(a,0)==1 &&
                  load<uint32_t>(a,1)==3 && syntrel_list_live(c.get())==104 &&
                  syntrel_list_work(c.get())==212,"remove and shift only the suffix");
        }
        release(c.get(),ref(a));
    }
    auto c=context(128,65536,65536);
    auto* a=syntrel_list_create(c.get(),&d,bytes(data),3,1);
    auto r=ref(a);
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"snapshot before removal");
    auto* b=syntrel_list_remove_at_cow(c.get(),a,0,1);
    check(b && b!=a && load<uint32_t>(b,0)==2 && load<uint32_t>(a,0)==1 &&
          syntrel_list_work(c.get())==244,"detach for shared removal");
    auto* copy=syntrel_list_remove_at(c.get(),b,1);
    check(copy && syntrel_list_length(copy)==1 && syntrel_list_length(b)==2,"non-consuming removal");
    check(syntrel_list_remove_at_cow(c.get(),b,1,0)==b && syntrel_list_remove_at_cow(c.get(),b,0,0)==b &&
          syntrel_list_length(b)==0 && syntrel_list_encoded_size(b)==8,"remove through empty list");
    check(!syntrel_list_remove_at_cow(c.get(),b,0,1) && syntrel_list_status(c.get())==SYNTREL_INDEX,
          "reject empty removal");
    release(c.get(),ref(copy));release(c.get(),ref(b));release(c.get(),r);
    const syntrel_list_descriptor wire{1,33,0,nullptr,[](const uint8_t* v)->uint64_t{return *v==255?UINT64_MAX:*v;}};
    std::vector<uint8_t> slots(65,1);
    slots[64]=255;
    auto* seq=syntrel_list_create(c.get(),&wire,slots.data(),slots.size(),1);
    check(syntrel_list_replace_cow(c.get(),seq,0,slots.data(),1)==seq,"initialize saturated summary");
    check(syntrel_list_remove_at_cow(c.get(),seq,64,0)==seq && syntrel_list_encoded_size(seq)==72,
          "removing a saturated final chunk restores exact size");
    check(syntrel_list_replace_cow(c.get(),seq,31,&slots[64],0)==seq &&
          syntrel_list_remove_at_cow(c.get(),seq,0,0)==seq &&
          syntrel_list_replace_cow(c.get(),seq,30,slots.data(),0)==seq &&
          syntrel_list_encoded_size(seq)==71,"summary survives removal and replacement");
    release(c.get(),ref(seq));
    check(!syntrel_list_physical(c.get()) && !syntrel_list_live(c.get()),"release removed lists");
}
void cow_insert() {
    const syntrel_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    uint32_t data[]{1,2,3},item=9;
    for (auto work:{247u,248u}) {
        auto c=context(5,1024,work);
        auto* a=syntrel_list_create(c.get(),&d,bytes(data),3,1);
        for (auto pos:{-1,4})
            check(!syntrel_list_insert_cow(c.get(),a,pos,bytes(item),1) &&
                  syntrel_list_status(c.get())==SYNTREL_INDEX,"reject invalid insertion index");
        auto* out=syntrel_list_insert_cow(c.get(),a,1,syntrel_list_at(a,2),1);
        if (work==247) {
            check(!out && syntrel_list_status(c.get())==SYNTREL_LIST_WORK &&
                  syntrel_list_length(a)==3 && load<uint32_t>(a,1)==2 && syntrel_list_work(c.get())==140 &&
                  syntrel_list_physical(c.get())==12,"failed shift preserves original and counters");
        } else {
            check(out==a && syntrel_list_length(a)==4 && load<uint32_t>(a,0)==1 &&
                  load<uint32_t>(a,1)==3 && load<uint32_t>(a,2)==2 && load<uint32_t>(a,3)==3 &&
                  syntrel_list_work(c.get())==248,"charge inserted slot and shifted tail, preserve aliased slot");
        }
        release(c.get(),ref(a));
    }
    auto c=context(128,65536,65536);
    auto* a=syntrel_list_create(c.get(),&d,bytes(data),3,1);
    auto r=ref(a);
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"keep original across insert");
    auto* b=syntrel_list_insert_cow(c.get(),a,0,bytes(item),1);
    check(b && b!=a && load<uint32_t>(b,0)==9 && load<uint32_t>(a,0)==1 &&
          syntrel_list_length(a)==3 && syntrel_list_work(c.get())==316,"detach once with final order");
    auto* copy=syntrel_list_insert(c.get(),b,4,bytes(item));
    check(copy && load<uint32_t>(copy,4)==9 && syntrel_list_length(b)==4,"non-consuming insert at end");
    release(c.get(),ref(copy));release(c.get(),ref(b));release(c.get(),r);

    // Slots wider than the stack scratch space take the rotation path.
    const syntrel_list_descriptor wide{257,289,0,nullptr,[](const uint8_t*)->uint64_t{return 257;}};
    std::array<uint8_t,514> pair{};
    pair[0]=1;pair[256]=2;pair[257]=3;pair[513]=4;
    auto* large=syntrel_list_create(c.get(),&wide,pair.data(),2,1);
    check(syntrel_list_insert_cow(c.get(),large,0,syntrel_list_at(large,1),1)==large &&
          !std::memcmp(syntrel_list_at(large,0),pair.data()+257,257) &&
          !std::memcmp(syntrel_list_at(large,1),pair.data(),257) &&
          !std::memcmp(syntrel_list_at(large,2),pair.data()+257,257),"rotate full-width slots");
    release(c.get(),ref(large));

    // Shift a saturated slot across a summary chunk boundary, then remove it.
    const syntrel_list_descriptor wire{1,33,0,nullptr,[](const uint8_t* v)->uint64_t{return *v==255?UINT64_MAX:*v;}};
    std::vector<uint8_t> slots(65,1);
    slots[31]=255;
    auto* seq=syntrel_list_create(c.get(),&wire,slots.data(),slots.size(),1);
    check(syntrel_list_replace_cow(c.get(),seq,0,slots.data(),1)==seq,"initialize summary");
    check(syntrel_list_insert_cow(c.get(),seq,0,slots.data(),0)==seq &&
          syntrel_list_replace_cow(c.get(),seq,32,slots.data(),0)==seq &&
          syntrel_list_encoded_size(seq)==74,"repair all shifted summary chunks");
    release(c.get(),ref(seq));
    check(!syntrel_list_physical(c.get()) && !syntrel_list_live(c.get()),"release inserted lists");
}
void cow_updates() {
    const syntrel_list_descriptor d{1,33,0,nullptr,[](const uint8_t* v)->uint64_t{return *v==255?UINT64_MAX:*v;}};
    uint8_t one=1,two=2;
    {
        // No owned leaves, but the encoded length depends on the slot.
        // Borrow the replacement from this same array at an exact work cap.
        auto plain=context(2,98,164);
        const uint8_t input[]{1,2};
        auto* list=syntrel_list_create(plain.get(),&d,input,2,1);
        check(list && syntrel_list_encoded_size(list)==11,"plain initial wire length");
        const auto* source=syntrel_list_at(list,1);
        check(syntrel_list_replace_cow(plain.get(),list,0,source,1)==list &&
              load<uint8_t>(list,0)==2 && syntrel_list_encoded_size(list)==12,"plain aliased replacement");
        check(syntrel_list_replace_cow(plain.get(),list,1,source,1)==list &&
              syntrel_list_work(plain.get())==164,"plain self replacement charges one slot");
        check(!syntrel_list_replace_cow(plain.get(),list,1,&one,1) &&
              syntrel_list_status(plain.get())==SYNTREL_LIST_WORK &&
              syntrel_list_encoded_size(list)==12 && load<uint8_t>(list,1)==2,"plain rejection preserves slot");
        check(syntrel_list_live(plain.get())==98 && syntrel_list_peak(plain.get())==98 &&
              syntrel_list_physical(plain.get())==2,"plain replacement keeps live charges");
        release(plain.get(),ref(list));
        check(!syntrel_list_live(plain.get()) && !syntrel_list_physical(plain.get()),"plain release");
    }
    std::vector<uint8_t> data(65,1);
    data[33]=255;
    auto c=context(512,65536,65536);
    auto* a=syntrel_list_create(c.get(),&d,data.data(),data.size(),1);
    check(syntrel_list_encoded_size(a)==UINT64_MAX,"initial saturated size");
    check(syntrel_list_replace_cow(c.get(),a,33,&one,1)==a && syntrel_list_encoded_size(a)==73,
          "replacement removes a saturated length");
    auto* b=syntrel_list_create(c.get(),&d,data.data(),data.size(),1);
    check(syntrel_list_concat_cow(c.get(),a,b,1)==a && syntrel_list_encoded_size(a)==UINT64_MAX,
          "concat extends the indexed prefix");
    check(syntrel_list_replace_cow(c.get(),a,98,&two,1)==a && syntrel_list_encoded_size(a)==139,
          "rebuild summary after concatenation");
    auto r=ref(a);
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"keep snapshot");
    auto* changed=syntrel_list_replace_cow(c.get(),a,0,&two,0);
    check(changed && changed!=a && load<uint8_t>(a,0)==1 && load<uint8_t>(changed,0)==2,"detach indexed write");
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"retain second snapshot");
    auto* joined=syntrel_list_concat_cow(c.get(),a,a,1);
    check(joined && joined!=a && syntrel_list_length(a)==130 && syntrel_list_length(joined)==260 &&
          syntrel_list_encoded_size(joined)==270,"detach equal operands");
    release(c.get(),r);release(c.get(),ref(changed));release(c.get(),ref(joined));release(c.get(),ref(b));
    check(!syntrel_list_live(c.get()) && !syntrel_list_physical(c.get()),"reclaim summary storage");
    // First external replacement pays for a full copy. The next one only
    // pays for a slot, even when both calls have lost local provenance.
    auto writes=context(4,1000,163);
    auto* original=syntrel_list_create(writes.get(),&d,&one,1,1);
    auto* updated=syntrel_list_replace_cow(writes.get(),original,0,&two,0);
    check(updated && syntrel_list_work(writes.get())==130,"first external replacement detaches");
    check(syntrel_list_replace_cow(writes.get(),updated,0,&one,0)==updated &&
          syntrel_list_work(writes.get())==163,"replacement reuses detached buffer across calls");
    check(!syntrel_list_replace_cow(writes.get(),updated,0,&two,0) &&
          syntrel_list_status(writes.get())==SYNTREL_LIST_WORK && load<uint8_t>(updated,0)==1 &&
          syntrel_list_work(writes.get())==163,"failed repeat replacement preserves storage");
    release(writes.get(),ref(updated));
    auto tight=context(4,1000,97);
    auto* item=syntrel_list_create(tight.get(),&d,&one,1,1);
    check(!syntrel_list_replace_cow(tight.get(),item,0,&two,1) && syntrel_list_status(tight.get())==SYNTREL_LIST_WORK,
          "insufficient work for replacement");
    check(!syntrel_list_concat_cow(tight.get(),item,item,1) && syntrel_list_status(tight.get())==SYNTREL_LIST_WORK,
          "insufficient work for concatenation");
    check(load<uint8_t>(item,0)==1 && syntrel_list_length(item)==1 && syntrel_list_work(tight.get())==65,
          "failed operations leave input and work intact");
    release(tight.get(),ref(item));
}
void unchanged_payloads() {
    struct BlobProbe {unsigned pins=0,retains=0,drops=0,size=5;};
    BlobProbe first,second,large;
    large.size=6;
    const syntrel_payload_ops ops{
        [](const void* p)->uint64_t{return static_cast<const BlobProbe*>(p)->size;},
        [](void* p){auto& b=*static_cast<BlobProbe*>(p);++b.pins;++b.retains;},
        [](void*,void* p){auto& b=*static_cast<BlobProbe*>(p);--b.pins;++b.drops;}
    };
    syntrel_payload_account account{10,0,0};
    const syntrel_payload_domain blobs{&first,&account,&ops,6};
    const syntrel_list_descriptor word{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    struct Row {BlobProbe* a; BlobProbe* b; syntrel_list* child; uint8_t width;};
    const syntrel_list_leaf leaves[]{{offsetof(Row,a),SYNTREL_PAYLOAD_BLOB},
                                     {offsetof(Row,b),SYNTREL_PAYLOAD_BLOB},
                                     {offsetof(Row,child),SYNTREL_PAYLOAD_LIST}};
    const syntrel_list_descriptor rows{sizeof(Row),128,3,leaves,[](const uint8_t* p)->uint64_t{
        return 19+p[offsetof(Row,width)];
    }};
    // Child costs 65, row list 235, then each replacement costs 203.
    auto c=context(2,512,706,nullptr,&blobs);
    uint8_t item=7;
    auto* child=syntrel_list_create(c.get(),&word,&item,1,1);
    Row row{&first,&first,child,1};
    auto* list=syntrel_list_create(c.get(),&rows,bytes(row),1,1);
    check(child && list && first.pins==2 && account.live==10,"duplicate payload retained twice");
    release(c.get(),ref(child));
    row.width=3;
    check(syntrel_list_replace_cow(c.get(),list,0,bytes(row),1)==list &&
          syntrel_list_encoded_size(list)==30 && syntrel_list_work(c.get())==503,"scalar edit updates wire and work");
    check(first.retains==2 && !first.drops && first.pins==2,"scalar edit preserves original pins");
    row.b=&large;
    check(!syntrel_list_replace_cow(c.get(),list,0,bytes(row),1) &&
          syntrel_list_status(c.get())==SYNTREL_BLOB_MEMORY && !large.retains && first.pins==2 &&
          load<Row>(list,0).b==&first && syntrel_list_work(c.get())==503,"reject larger handle before pinning");
    row.b=&second;
    check(syntrel_list_replace_cow(c.get(),list,0,bytes(row),1)==list &&
          first.pins==1 && second.pins==1 && account.live==10,"same charge different handle");
    row.width=5;
    check(!syntrel_list_replace_cow(c.get(),list,0,bytes(row),1) &&
          syntrel_list_status(c.get())==SYNTREL_LIST_WORK,"unchanged payload still charges full work");
    uint64_t needed,remaining;
    auto mode=syntrel_list_work_error(c.get(),&needed,&remaining);
    auto saved=load<Row>(list,0);
    check(mode==static_cast<uint32_t>(lang::detail::CostKind::Reuse) && needed==203 && !remaining &&
          saved.width==3 && saved.b==&second && load<uint8_t>(saved.child,0)==7 &&
          syntrel_list_encoded_size(list)==30,"rejection preserves nested slot and diagnostic");
    release(c.get(),ref(list));
    check(!first.pins && !second.pins && !account.live && !syntrel_list_live(c.get()) &&
          !syntrel_list_physical(c.get()),"release unchanged and replaced children");
}
void payload_permutations() {
    struct Probe {int pins=0,retains=0,drops=0;};
    Probe objects[2];
    const syntrel_payload_ops ops{
        [](const void*)->uint64_t{return 1;},
        [](void* p){auto& b=*static_cast<Probe*>(p);++b.pins;++b.retains;},
        [](void*,void* p){auto& b=*static_cast<Probe*>(p);--b.pins;++b.drops;}
    };
    syntrel_payload_account account{16,0,0};
    const syntrel_payload_domain blobs{objects,&account,&ops,1};
    auto c=context(1,512,UINT64_MAX,nullptr,&blobs);
    std::array<syntrel_list_leaf,5> leaves{};
    for (unsigned i=0;i<5;++i) leaves[i]={i*sizeof(Probe*),SYNTREL_PAYLOAD_BLOB};
    using Row=std::array<Probe*,4>;
    const syntrel_list_descriptor d{sizeof(Row),160,4,leaves.data(),[](const uint8_t*)->uint64_t{return 4;}};
    auto decode=[&](unsigned code) {
        Row row{};
        for (auto& field:row) {
            if (code%3) field=&objects[code%3-1];
            code/=3;
        }
        return row;
    };
    for (unsigned i=0;i<81;++i) for (unsigned j=0;j<81;++j) {
        auto from=decode(i),to=decode(j);
        auto* list=syntrel_list_create(c.get(),&d,bytes(from),1,1);
        for (auto& obj:objects) obj.retains=obj.drops=0;
        check(list && syntrel_list_replace_cow(c.get(),list,0,bytes(to),1)==list &&
              load<Row>(list,0)==to,"permutation content");
        for (auto& obj:objects) {
            int before=0,after=0;
            for (auto p:from) before+=p==&obj;
            for (auto p:to) after+=p==&obj;
            check(obj.pins==after && obj.retains==(after>before?after-before:0) &&
                  obj.drops==(before>after?before-after:0),"permutation occurrence delta");
        }
        release(c.get(),ref(list));
        check(!account.live && !objects[0].pins && !objects[1].pins,"permutation release");
    }
    // The fifth change can reuse space from matched occurrences.
    using Wide=std::array<Probe*,5>;
    const syntrel_list_descriptor wide{sizeof(Wide),192,5,leaves.data(),[](const uint8_t*)->uint64_t{return 5;}};
    Wide from{objects,objects,objects+1,nullptr,objects+1},to{objects+1,nullptr,objects,objects,objects};
    auto* list=syntrel_list_create(c.get(),&wide,bytes(from),1,1);
    for (auto& obj:objects) obj.retains=obj.drops=0;
    check(list && syntrel_list_replace_cow(c.get(),list,0,bytes(to),1)==list &&
          load<Wide>(list,0)==to && objects[0].pins==3 && objects[1].pins==1,"wide replacement");
    check(objects[0].retains==1 && !objects[0].drops && !objects[1].retains &&
          objects[1].drops==1,"reuse matched occurrences before fifth change");
    release(c.get(),ref(list));
    check(!objects[0].pins && !objects[1].pins && !account.live,"wide release");

    // Fill the pending buffer repeatedly, then exhaust it with unrelated
    // references after some pairs have already cancelled.
    using Chain=std::array<Probe*,16>;
    std::array<Probe,32> pool{};
    std::array<syntrel_list_leaf,16> fields{};
    Chain start{},shifted{},other{};
    for (unsigned i=0;i<16;++i) {
        fields[i]={i*sizeof(Probe*),SYNTREL_PAYLOAD_BLOB};
        start[i]=&pool[i];
        shifted[i]=&pool[(i+1)%16];
        other[i]=&pool[i+16];
    }
    const syntrel_list_descriptor chain{sizeof(Chain),544,16,fields.data(),[](const uint8_t*)->uint64_t{return 16;}};
    auto wide_context=context(1,1024,UINT64_MAX,nullptr,&blobs);
    auto* record=syntrel_list_create(wide_context.get(),&chain,bytes(start),1,1);
    auto store=[&](const Chain& row) {
        check(record && syntrel_list_replace_cow(wide_context.get(),record,0,bytes(row),1)==record &&
              load<Chain>(record,0)==row && account.live==16,"wide chain content");
        for (auto& obj:pool) {
            int expected=0;
            for (auto ref:row) expected+=ref==&obj;
            check(obj.pins==expected,"wide chain multiplicity");
        }
    };
    store(shifted);
    store(start);
    for (unsigned i=0;i<16;++i)
        check(pool[i].retains==1 && !pool[i].drops,"rotation preserves pins in both directions");
    auto partial=other;
    for (unsigned i=0;i<7;++i) partial[i]=shifted[i];
    store(partial);
    store(start);
    store(other);
    release(wide_context.get(),ref(record));
    for (auto& obj:pool) check(!obj.pins,"wide fallback release");

    // Equal opaque handle bits across two domains are not interchangeable.
    syntrel_payload_account big_account{16,0,0};
    const syntrel_payload_domain big{objects,&big_account,&ops,1};
    auto typed=context(1,512,UINT64_MAX,&big,&blobs);
    leaves[0].kind=SYNTREL_PAYLOAD_BIG;
    Probe shared;
    Row left{&shared,nullptr,nullptr,nullptr},right{nullptr,&shared,nullptr,nullptr};
    auto* entry=syntrel_list_create(typed.get(),&d,bytes(left),1,1);
    check(entry && big_account.live==1 && !account.live,"typed initial charge");
    check(syntrel_list_replace_cow(typed.get(),entry,0,bytes(right),1)==entry &&
          !big_account.live && account.live==1 && shared.pins==1 &&
          shared.retains==2 && shared.drops==1,"same bits in different domains require transfer");
    release(typed.get(),ref(entry));
    check(!shared.pins && !account.live && !big_account.live,"typed release");
}
void fixed() {
    const syntrel_list_descriptor d{sizeof(uint32_t),36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto c=context(5,1024,4096);
    check(static_cast<bool>(c),"context");
    const uint32_t values[]{1,2,3};
    auto* a=syntrel_list_create(c.get(),&d,bytes(values),3,1);
    check(a && syntrel_list_length(a)==3 && load<uint32_t>(a,1)==2,"create");
    check(syntrel_list_encoded_size(a)==20,"cached fixed wire size");
    check(syntrel_list_live(c.get())==140 && syntrel_list_work(c.get())==140 && syntrel_list_physical(c.get())==12,"constructor charge");
    check(!syntrel_list_at(a,-1) && !syntrel_list_at(a,3) && !syntrel_list_at(a,INT64_MAX),"index bounds");
    uint32_t four=4;
    auto* b=syntrel_list_append(c.get(),a,bytes(four));
    check(b && syntrel_list_length(b)==4 && load<uint32_t>(b,3)==4 && syntrel_list_length(a)==3,"append immutable");
    auto* c1=syntrel_list_replace(c.get(),b,1,bytes(four));
    check(c1 && load<uint32_t>(c1,1)==4 && load<uint32_t>(b,1)==2,"replace immutable");
    check(!syntrel_list_replace(c.get(),b,-1,bytes(four)) && syntrel_list_status(c.get())==SYNTREL_INDEX,"replace checked");
    auto* reversed=syntrel_list_slice(c.get(),a,4,0,0,-1);
    check(reversed && load<uint32_t>(reversed,0)==3 && load<uint32_t>(reversed,2)==1,"reverse");
    auto* every=syntrel_list_slice(c.get(),b,4,0,0,2);
    check(every && syntrel_list_length(every)==2 && load<uint32_t>(every,1)==3,"stride");
    check(!syntrel_list_slice(c.get(),b,4,0,0,0) && syntrel_list_status(c.get())==SYNTREL_SLICE_STEP,"zero step");
    check(!syntrel_list_slice(c.get(),b,1,-1,0,1) && syntrel_list_status(c.get())==SYNTREL_SLICE_BOUNDS,"slice bounds");
    check(!syntrel_list_concat(c.get(),a,b) && syntrel_list_status(c.get())==SYNTREL_LIST_ELEMENTS,"concat element limit");
    auto* both=syntrel_list_concat(c.get(),a,every);
    check(both && load<uint32_t>(both,4)==3 && syntrel_list_length(both)==5,"concat");
    check(syntrel_list_encoded_size(both)==28 && syntrel_list_encoded_size(every)==16,"cache concat and slice");
    auto live=syntrel_list_live(c.get());
    Ref pair[]={ref(a),ref(a)};
    auto work=syntrel_list_work(c.get());
    check(syntrel_list_compare_work(c.get(),pair,2)==0 && syntrel_list_work(c.get())==work+280,"comparison charged once");
    check(syntrel_list_transfer(c.get(),pair,2,&pair[0],1)==SYNTREL_LIST_MEMORY &&
        syntrel_list_live(c.get())==live,"atomic rejected retain");
    for (auto* x:{a,b,c1,reversed,every,both}) release(c.get(),ref(x));
    check(!syntrel_list_live(c.get()) && !syntrel_list_physical(c.get()),"all storage reclaimed");
    const syntrel_list_descriptor empty_slot{1,32,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    auto* empty=syntrel_list_create(c.get(),&empty_slot,nullptr,0,0);
    check(empty && syntrel_list_live(c.get())==32 && !syntrel_list_at(empty,0),"empty nonzero logical charge");
    release(c.get(),ref(empty));
}
void limits() {
    const syntrel_list_descriptor d{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    uint8_t byte=2;
    auto c=context(1,66,64);
    check(!syntrel_list_create(c.get(),&d,&byte,2,1) && syntrel_list_status(c.get())==SYNTREL_LIST_ELEMENTS,"length before read");
    check(!syntrel_list_create(c.get(),&d,&byte,1,1) && syntrel_list_status(c.get())==SYNTREL_LIST_WORK,"work limit");
    check(!syntrel_list_live(c.get()) && !syntrel_list_work(c.get()) && !syntrel_list_physical(c.get()),"work failure atomic");
    auto no_list=context(1,0,0);
    check(!syntrel_list_begin(no_list.get(),&d,1,nullptr) &&
        syntrel_list_status(no_list.get())==SYNTREL_LIST_MEMORY && !syntrel_list_physical(no_list.get()),"owned base before allocation");
    auto* a=syntrel_list_create(c.get(),&d,&byte,1,0);
    check(a && !syntrel_list_work(c.get()) && syntrel_list_live(c.get())==65,"wire constant skips work");
    check(!syntrel_list_create(c.get(),&d,&byte,1,1) && syntrel_list_status(c.get())==SYNTREL_LIST_MEMORY,"live priority");
    release(c.get(),ref(a));
    const syntrel_list_descriptor enormous{64*1024*1024,64,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    auto large=context(4,10000,10000);
    check(!syntrel_list_create(large.get(),&enormous,&byte,2,1) &&
        syntrel_list_status(large.get())==SYNTREL_LIST_PHYSICAL,"physical ceiling before reading");
    const syntrel_list_leaf invalid_leaf{1,SYNTREL_PAYLOAD_LIST};
    const syntrel_list_descriptor invalid{sizeof(void*),32,1,&invalid_leaf,[](const uint8_t*)->uint64_t{return 1;}};
    check(!syntrel_list_create(large.get(),&invalid,nullptr,0,0) && syntrel_list_status(large.get())==SYNTREL_INTERNAL,"descriptor bounds");
    check(!context(UINT64_MAX,100,100),"configuration ceiling");
    auto app=context(1ull<<40,UINT64_MAX,UINT64_MAX);
    check(app && !syntrel_list_create(app.get(),&enormous,&byte,1ull<<40,1) &&
          syntrel_list_status(app.get())==SYNTREL_LIST_PHYSICAL,"stride overflow before reading");
    // Two references to one tiny allocation can exceed the logical counter.
    auto heavy=d;
    heavy.logical_slot=1ull<<63;
    auto* value=syntrel_list_create(app.get(),&heavy,&byte,1,0);
    check(value!=nullptr,"large logical slot with one byte of storage");
    const syntrel_payload_ref pair[]{ref(value),ref(value)};
    check(syntrel_list_compare_work(app.get(),pair,2)==SYNTREL_LIST_WORK,"saturated work fails closed");
    uint64_t needed=0,remaining=0;
    auto mode=syntrel_list_work_error(app.get(),&needed,&remaining);
    check(mode==static_cast<uint32_t>(lang::detail::CostKind::Compare) &&
          needed==UINT64_MAX && remaining==UINT64_MAX && !syntrel_list_work(app.get()),
          "comparison reports saturated work without wrapping or spending it");
    release(app.get(),ref(value));
    const syntrel_list_descriptor wide{1024,1056,0,nullptr,[](const uint8_t*)->uint64_t{return 1024;}};
    auto* builder=syntrel_list_begin(app.get(),&wide,65537,nullptr);
    check(builder && syntrel_list_physical(app.get())>64*1024*1024,"grow past former physical quota");
}
void mixed() {
    Big big(syntrel_big_context_create(128,64),syntrel_big_context_destroy);
    Blob blob(syntrel_blob_context_create(128,64),syntrel_blob_context_destroy);
    auto c=context(10,2048,4096,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
    uint8_t nine=9;
    auto* number=syntrel_big_from_bits(big.get(),8,0,&nine);
    const uint8_t text[]{'x','y','z'};
    auto* word=syntrel_blob_from_bytes(blob.get(),text,3,1);
    struct Slot {syntrel_big* n;syntrel_blob* b;};
    const syntrel_list_leaf leaves[]{{offsetof(Slot,n),SYNTREL_PAYLOAD_BIG},{offsetof(Slot,b),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t* p)->uint64_t{
        Slot value;std::memcpy(&value,p,sizeof value);
        return (value.n?syntrel_big_encoded_size(value.n):0)+syntrel_blob_encoded_size(value.b);
    }};
    // The second slot models an inactive variant's null BigInt leaf.
    Slot slots[]{{number,word},{nullptr,word}};
    auto* inner=syntrel_list_create(c.get(),&d,bytes(slots),2,1);
    syntrel_payload_charge q{};
    syntrel_list_charge(inner,&q);
    check(inner && q.bigint==8 && q.blob==6 && q.list==224,"mixed cached charge");
    check(syntrel_big_live(big.get())==16 && syntrel_blob_live(blob.get())==9,"child logical copies");
    Ref originals[]{ref(number),ref(word)};
    check(syntrel_list_transfer(c.get(),nullptr,0,originals,2)==0 && syntrel_big_live(big.get())==8 &&
        syntrel_blob_live(blob.get())==6,"children retained physically by list");
    // Physical pins are *not* per logical alias, but all recursive
    // occurrences contribute to the three logical accounts.
    const syntrel_list_leaf nested_leaf{0,SYNTREL_PAYLOAD_LIST};
    const syntrel_list_descriptor nested{sizeof(syntrel_list*),32,1,&nested_leaf,[](const uint8_t* p)->uint64_t {
        syntrel_list* value;std::memcpy(&value,p,sizeof value);return syntrel_list_encoded_size(value);
    }};
    syntrel_list* repeated[]{inner,inner};
    auto* outer=syntrel_list_create(c.get(),&nested,bytes(repeated),2,1);
    syntrel_list_charge(outer,&q);
    check(outer && q.bigint==16 && q.blob==12 && q.list==544,"nested cached charge with repeated child");
    check(syntrel_list_encoded_size(outer)==8+2*syntrel_list_encoded_size(inner),"cached nested wire without graph traversal");
    check(syntrel_big_live(big.get())==24 && syntrel_blob_live(blob.get())==18 &&
        syntrel_list_live(c.get())==768,"nested logical copies");
    check(!syntrel_list_retain_pair(c.get(),outer,inner) && syntrel_list_live(c.get())==1536 &&
          syntrel_big_live(big.get())==48 && syntrel_blob_live(blob.get())==36,
          "parent and child aliases include every nested occurrence");
    check(!syntrel_list_release_pair(c.get(),inner,outer),"drop nested aliases in reverse order");
    check(!syntrel_list_retain_triple(c.get(),inner,inner,inner) && syntrel_list_live(c.get())==1440 &&
          syntrel_big_live(big.get())==48 && syntrel_blob_live(blob.get())==36 &&
          !syntrel_list_release_triple(c.get(),inner,inner,inner),"triple charges every occurrence");
    release(c.get(),ref(inner));
    auto* borrowed=load<syntrel_list*>(outer,1);
    auto leaf=load<Slot>(borrowed,0);
    check(syntrel_big_compare_constant(leaf.n,0,1,&nine)==0 && syntrel_blob_byte_length(leaf.b)==3,
        "nested borrowed handles still alive");
    // Keep the inner list and a direct child simultaneously, while
    // releasing both outer occurrences. Preflight the final triple before
    // dropping the physical owner; acquired children survive cascading free.
    Ref acquire[]{ref(borrowed),ref(leaf.n),ref(leaf.b)};
    Ref drop[]{ref(outer)};
    check(syntrel_list_transfer(c.get(),acquire,3,drop,1)==0 &&
        syntrel_big_live(big.get())==16 && syntrel_blob_live(blob.get())==9 &&
        syntrel_list_live(c.get())==224,"cross-kind simultaneous move");
    release(c.get(),ref(borrowed));
    check(syntrel_big_compare_constant(leaf.n,0,1,&nine)==0 && syntrel_blob_byte_length(leaf.b)==3,
        "direct child survives final container pin");
    release(c.get(),ref(leaf.n));release(c.get(),ref(leaf.b));
    check(!syntrel_big_live(big.get()) && !syntrel_blob_live(blob.get()) && !syntrel_list_live(c.get()) &&
        !syntrel_list_physical(c.get()),"recursive release");
}
void array_repeat() {
    constexpr uint64_t count=4096, amount=32+count*32;
    Blob blob(syntrel_blob_context_create(128,count+1),syntrel_blob_context_destroy);
    auto c=context(count+1,amount+32,amount+count,nullptr,syntrel_blob_domain(blob.get()));
    const uint8_t x=42;
    auto* value=syntrel_blob_from_bytes(blob.get(),&x,1,0);
    const syntrel_list_leaf leaf{0,SYNTREL_PAYLOAD_BLOB};
    const syntrel_list_descriptor d{sizeof(void*),32,1,&leaf,[](const uint8_t* p)->uint64_t {
        syntrel_blob* item;std::memcpy(&item,p,sizeof item);return syntrel_blob_encoded_size(item);
    }};
    check(!syntrel_list_repeat(c.get(),&d,bytes(value),count+1) &&
          syntrel_list_status(c.get())==SYNTREL_BLOB_MEMORY,"array.fill measures all repeated payloads");
    check(syntrel_blob_live(blob.get())==1 && !syntrel_list_physical(c.get()) &&
          !syntrel_list_work(c.get()),"failed array.fill leaves all accounts unchanged");
    auto* a=syntrel_list_repeat(c.get(),&d,bytes(value),count);
    check(a && syntrel_list_live(c.get())==amount && syntrel_blob_live(blob.get())==count+1 &&
          syntrel_list_work(c.get())==amount+count,"array.fill exact budget");
    release(c.get(),ref(value));
    check(load<syntrel_blob*>(a,count-1)==value && syntrel_blob_live(blob.get())==count,
          "array.fill pins the source after the caller releases it");
    release(c.get(),ref(a));
    check(!syntrel_list_live(c.get()) && !syntrel_blob_live(blob.get()) &&
          !syntrel_list_physical(c.get()),"array.fill releases all occurrences");
}
void direct_transfers() {
    struct Slot {syntrel_big* n;syntrel_blob* b;};
    const syntrel_list_leaf leaves[]{{offsetof(Slot,n),SYNTREL_PAYLOAD_BIG},{offsetof(Slot,b),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t*)->uint64_t{return 10;}};
    // A one-element list charges 8/1/128. In each failing case one additional
    // occurrence fits, but two do not. Include simultaneous failures for priority.
    for (bool mixed:{false,true}) for (unsigned mask=0;mask<8;++mask) {
        auto run=[&](bool direct) {
            Big big(syntrel_big_context_create(128,(mixed?32:24)-(mask&1)),syntrel_big_context_destroy);
            Blob blob(syntrel_blob_context_create(128,(mixed?5:3)-((mask>>1)&1)),syntrel_blob_context_destroy);
            auto ctx=context(2,mask&4?383:384,1024,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
            auto* c=ctx.get();
            uint8_t x=1;
            Slot slot{syntrel_big_from_bits(big.get(),8,0,&x),syntrel_blob_from_bytes(blob.get(),&x,1,0)};
            auto* a=syntrel_list_create(c,&d,bytes(slot),1,0);
            check(a && slot.n && slot.b,"create mixed list");
            release(c,ref(slot.n));release(c,ref(slot.b));
            Ref batch[]{ref(slot.n),ref(slot.b),ref(slot.b),ref(a),ref(a)};
            auto status=direct?
                (mixed?syntrel_list_retain_mixed(c,slot.n,slot.b,slot.b,a,a):syntrel_list_retain_pair(c,a,a)):
                syntrel_list_transfer(c,mixed?batch:batch+3,mixed?5:2,nullptr,0);
            auto result=std::tuple{status,syntrel_list_status(c),syntrel_list_live(c),syntrel_list_peak(c),
                syntrel_big_live(big.get()),syntrel_big_peak(big.get()),syntrel_blob_live(blob.get()),
                syntrel_blob_peak(blob.get()),syntrel_list_work(c),syntrel_list_physical(c)};
            check(status==(!(mask)?SYNTREL_OK:mask&1?SYNTREL_BIGINT_MEMORY:mask&2?SYNTREL_BLOB_MEMORY:SYNTREL_LIST_MEMORY),
                  "preflight all domains before committing either reference");
            uint64_t requested=0,charged=0,cap=0;
            auto denied=syntrel_list_live_error(c,&requested,&charged,&cap);
            check(bool(denied)==bool(mask),"denial only on failed batches");
            if (mask) {
                check(charged==(mask&1?8u:mask&2?1u:128u),"preflight charged domain");
                check(requested==(mask&1?(mixed?24u:16u):mask&2?(mixed?4u:2u):256u) &&
                      requested+charged==cap+1,"selected domain exceeds cap by one");
            }
            if (!status) check(!(mixed?syntrel_list_release_mixed(c,slot.n,slot.b,slot.b,a,a):
                                        syntrel_list_release_pair(c,a,a)),"release repeated references");
            check(!syntrel_list_retain_mixed(c,nullptr,nullptr,nullptr,nullptr,nullptr) &&
                  !syntrel_list_status(c),"inactive batch clears previous status");
            if (mixed) {
                check(!syntrel_list_retain_mixed(c,nullptr,nullptr,slot.b,nullptr,a) &&
                      syntrel_blob_live(blob.get())==3 && syntrel_big_live(big.get())==16 &&
                      !syntrel_list_release_mixed(c,nullptr,slot.b,nullptr,a,nullptr),
                      "sparse mixed batch uses second positions");
            }
            check(!syntrel_list_retain_pair(c,nullptr,a) && !syntrel_list_release_pair(c,a,nullptr),
                  "empty positions do not affect accounting");
            check(!syntrel_list_retain_one(c,a) && !syntrel_list_release_one(c,a) &&
                  !syntrel_list_release_one(c,a) && !syntrel_list_physical(c) && !syntrel_list_live(c) &&
                  !syntrel_blob_live(blob.get()) && !syntrel_big_live(big.get()),"final release drops nested payloads");
            return result;
        };
        check(run(true)==run(false),"direct batch agrees with tagged transaction");
    }
    auto bare=context(2,128,1024);
    uint8_t x=1;
    check(syntrel_list_retain_mixed(bare.get(),&x,nullptr,nullptr,nullptr,nullptr)==SYNTREL_INTERNAL &&
          syntrel_list_release_mixed(bare.get(),nullptr,nullptr,&x,nullptr,nullptr)==SYNTREL_INTERNAL,
          "reject active leaves without their domains");
}
void direct_projection() {
    struct Slot {syntrel_big* n;syntrel_blob* b;};
    const syntrel_list_leaf leaves[]{{offsetof(Slot,n),SYNTREL_PAYLOAD_BIG},{offsetof(Slot,b),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t*)->uint64_t{return 10;}};
    // Compare with acquiring the whole element then dropping its siblings.
    // The same handle can be selected, discarded twice and nested in a list.
    for (unsigned limits=0;limits<8;++limits) for (unsigned mask=0;mask<32;++mask)
        for (unsigned choice=0;choice<4;++choice) {
            auto run=[&](bool fused) {
                Big big(syntrel_big_context_create(128,limits&1?24:48),syntrel_big_context_destroy);
                Blob blob(syntrel_blob_context_create(128,limits&2?3:7),syntrel_blob_context_destroy);
                auto ctx=context(2,limits&4?256:512,1024,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
                auto* c=ctx.get();
                uint8_t x=7;
                Slot s{syntrel_big_from_bits(big.get(),8,0,&x),syntrel_blob_from_bytes(blob.get(),&x,1,0)};
                auto* a=syntrel_list_create(c,&d,bytes(s),1,0);
                check(a && s.n && s.b,"create projection roots");
                Ref roots[]{ref(s.n),ref(s.b),ref(a)};
                Ref batch[]{ref(mask&1?s.n:nullptr),ref(mask&2?s.b:nullptr),ref(mask&4?s.b:nullptr),
                            ref(mask&8?a:nullptr),ref(mask&16?a:nullptr),choice<3?roots[choice]:Ref{nullptr,SYNTREL_PAYLOAD_BLOB}};
                auto selected=batch[5];
                auto status=fused?syntrel_list_project(c,selected.value,selected.kind,batch[0].value,
                                    batch[1].value,batch[2].value,mask&8?a:nullptr,mask&16?a:nullptr):
                                  syntrel_list_transfer(c,batch,6,nullptr,0);
                if (!status && !fused) check(!syntrel_list_transfer(c,nullptr,0,batch,5),"release siblings");
                auto result=std::tuple{status,syntrel_list_status(c),syntrel_list_live(c),syntrel_list_peak(c),
                    syntrel_big_live(big.get()),syntrel_big_peak(big.get()),syntrel_blob_live(blob.get()),
                    syntrel_blob_peak(blob.get()),syntrel_list_work(c),syntrel_list_physical(c)};
                check(!syntrel_list_transfer(c,nullptr,0,roots,3),"release original roots before selection");
                if (!status) release(c,selected);
                check(!syntrel_list_live(c) && !syntrel_list_physical(c) && !syntrel_big_live(big.get()) &&
                      !syntrel_blob_live(blob.get()),"projection releases all physical and logical owners");
                return result;
            };
            check(run(true)==run(false),"direct projection agrees with two transactions");
        }
}
void direct_exchange() {
    struct Slot {syntrel_big* n;syntrel_blob* b;};
    const syntrel_list_leaf leaves[]{{offsetof(Slot,n),SYNTREL_PAYLOAD_BIG},{offsetof(Slot,b),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t*)->uint64_t{return 10;}};
    for (unsigned limits=0;limits<8;++limits) for (unsigned mask=0;mask<64;++mask) {
        auto run=[&](bool direct) {
            Big big(syntrel_big_context_create(128,limits&1?16:32),syntrel_big_context_destroy);
            Blob blob(syntrel_blob_context_create(128,limits&2?2:4),syntrel_blob_context_destroy);
            auto ctx=context(2,limits&4?128:256,1024,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
            auto* c=ctx.get();
            uint8_t x=7;
            Slot s{syntrel_big_from_bits(big.get(),8,0,&x),syntrel_blob_from_bytes(blob.get(),&x,1,0)};
            auto* a=syntrel_list_create(c,&d,bytes(s),1,0);
            check(a && s.n && s.b,"create exchange roots");
            auto refs=[&](unsigned bits) {
                return std::array<Ref,3>{ref(bits&1?s.n:nullptr),ref(bits&2?s.b:nullptr),ref(bits&4?a:nullptr)};
            };
            const auto in=refs(mask),out=refs(mask>>3);
            auto status=direct?syntrel_list_exchange(c,in[0].value,in[1].value,mask&4?a:nullptr,
                                                       out[0].value,out[1].value,mask&32?a:nullptr):
                               syntrel_list_transfer(c,in.data(),3,out.data(),3);
            auto result=std::tuple{status,syntrel_list_status(c),syntrel_list_live(c),syntrel_list_peak(c),
                syntrel_big_live(big.get()),syntrel_big_peak(big.get()),syntrel_blob_live(blob.get()),
                syntrel_blob_peak(blob.get()),syntrel_list_work(c),syntrel_list_physical(c)};
            if (!status) check(!syntrel_list_transfer(c,nullptr,0,in.data(),3),"release incoming owners");
            auto remaining=refs(status?7:~(mask>>3));
            check(!syntrel_list_transfer(c,nullptr,0,remaining.data(),3) && !syntrel_list_live(c) &&
                  !syntrel_list_physical(c) && !syntrel_big_live(big.get()) && !syntrel_blob_live(blob.get()),
                  "exchange leaves exact ownership");
            return result;
        };
        check(run(true)==run(false),"direct exchange agrees with tagged transaction");
    }
}
void atomic_cross_kind() {
    direct_projection();
    direct_exchange();
    Big big(syntrel_big_context_create(128,16),syntrel_big_context_destroy);
    Blob blob(syntrel_blob_context_create(128,2),syntrel_blob_context_destroy);
    auto c=context(10,256,1024,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
    uint8_t x=1;
    auto* n=syntrel_big_from_bits(big.get(),8,0,&x);
    auto* b=syntrel_blob_from_bytes(blob.get(),&x,1,0);
    const syntrel_list_leaf leaf{0,SYNTREL_PAYLOAD_BLOB};
    const syntrel_list_descriptor d{sizeof(void*),32,1,&leaf,[](const uint8_t* p)->uint64_t {
        syntrel_blob* value;std::memcpy(&value,p,sizeof value);return syntrel_blob_encoded_size(value);
    }};
    auto* list=syntrel_list_create(c.get(),&d,bytes(b),1,0);
    check(list && syntrel_blob_live(blob.get())==2,"initial blob budget");
    Ref acquire[]{ref(n),ref(list)};
    auto big_peak=syntrel_big_peak(big.get()),list_peak=syntrel_list_peak(c.get());
    check(syntrel_list_transfer(c.get(),acquire,2,nullptr,0)==SYNTREL_BLOB_MEMORY &&
        syntrel_big_live(big.get())==8 && syntrel_big_peak(big.get())==big_peak &&
        syntrel_list_peak(c.get())==list_peak,"all-kind failed transfer leaves accounts and peaks unchanged");
    uint64_t requested=0,charged=0,cap=0;
    check(syntrel_list_blob_live_error(c.get(),&requested,&charged,&cap) &&
          requested==1 && charged==2 && cap==2,"failed transfer counts the list's text leaf");
    Ref drop[]{ref(b)};
    check(syntrel_list_transfer(c.get(),acquire,2,drop,1)==0 && syntrel_big_live(big.get())==16 &&
        syntrel_blob_live(blob.get())==2,"same-kind logical cancellation across list and direct values");
    release(c.get(),ref(list));
    check(syntrel_list_retain_triple(c.get(),list,nullptr,list)==SYNTREL_BLOB_MEMORY &&
          syntrel_blob_live(blob.get())==1,"failed triple leaves nested charge intact");
    check(!syntrel_list_retain_triple(c.get(),nullptr,nullptr,list) &&
          !syntrel_list_release_triple(c.get(),nullptr,list,nullptr),"sparse triple");
    check(!syntrel_list_exchange(c.get(),nullptr,b,nullptr,nullptr,nullptr,list) &&
          !syntrel_list_physical(c.get()) && syntrel_blob_data(b)[0]==x,"extract sole remaining leaf before dropping list");
    Ref release_all[]{ref(n),ref(n),ref(b)};
    check(syntrel_list_transfer(c.get(),nullptr,0,release_all,3)==0 && !syntrel_big_live(big.get()) &&
        !syntrel_blob_live(blob.get()) && !syntrel_list_live(c.get()),"all references released");
}
void builders() {
    Big big(syntrel_big_context_create(128,8),syntrel_big_context_destroy);
    Blob blob(syntrel_blob_context_create(128,3),syntrel_blob_context_destroy);
    auto c=context(2,256,512,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
    struct Slot {syntrel_big* n;syntrel_blob* b;};
    const syntrel_list_leaf leaves[]{{offsetof(Slot,n),SYNTREL_PAYLOAD_BIG},{offsetof(Slot,b),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t* p)->uint64_t{
        Slot value;std::memcpy(&value,p,sizeof value);
        return (value.n?syntrel_big_encoded_size(value.n):0)+syntrel_blob_encoded_size(value.b);
    }};
    syntrel_payload_charge desired{8,3,128};
    check(syntrel_list_preflight(c.get(),&desired)==0 && !syntrel_big_live(big.get()),"known charge preflight");
    auto* builder=syntrel_list_begin(c.get(),&d,1,nullptr);
    check(builder && syntrel_list_physical(c.get())==sizeof(Slot) && !syntrel_list_live(c.get()),"owned staging allocation");
    uint8_t nine=9;
    const uint8_t text[]{'a','b','c'};
    Slot owned{syntrel_big_from_bits(big.get(),8,0,&nine),syntrel_blob_from_bytes(blob.get(),text,3,1)};
    check(owned.n && owned.b && syntrel_list_put(c.get(),builder,bytes(owned))==0,"adopt children");
    auto* list=syntrel_list_finish(c.get(),builder);
    syntrel_payload_charge total{};
    syntrel_list_charge(list,&total);
    check(syntrel_list_encoded_size(list)==8+syntrel_big_encoded_size(owned.n)+syntrel_blob_encoded_size(owned.b),"owned builder wire cache");
    check(list && total.bigint==8 && total.blob==3 && total.list==128 &&
        syntrel_big_peak(big.get())==8 && syntrel_blob_peak(blob.get())==3 &&
        !syntrel_list_work(c.get()),"owned finish avoids temporary double-charge");
    check(load<Slot>(list,0).n==owned.n,"adopt preserves exact pointer");
    release(c.get(),ref(list));
    check(!syntrel_big_live(big.get()) && !syntrel_blob_live(blob.get()) && !syntrel_list_physical(c.get()),"adopt final release");
    // Borrowed construction uses one reusable slot plus a charge accumulator.
    Big big2(syntrel_big_context_create(128,16),syntrel_big_context_destroy);
    Blob blob2(syntrel_blob_context_create(128,6),syntrel_blob_context_destroy);
    auto b=context(2,256,512,syntrel_big_domain(big2.get()),syntrel_blob_domain(blob2.get()));
    Slot source{syntrel_big_from_bits(big2.get(),8,0,&nine),syntrel_blob_from_bytes(blob2.get(),text,3,1)};
    syntrel_payload_charge children{};
    check(syntrel_list_measure_slot(b.get(),&d,bytes(source),&children)==0 && children.bigint==8 && children.blob==3,"measure borrowed slot");
    builder=syntrel_list_begin(b.get(),&d,1,&children);
    check(builder && syntrel_list_put(b.get(),builder,bytes(source))==0,"borrowed staging");
    list=syntrel_list_finish(b.get(),builder);
    check(list && syntrel_big_live(big2.get())==16 && syntrel_blob_live(blob2.get())==6 &&
        syntrel_list_work(b.get())==139,"borrowed finish charges once");
    auto physical=syntrel_list_physical(b.get());
    check(!syntrel_list_begin(b.get(),&d,1,&children) && syntrel_list_status(b.get())==SYNTREL_BIGINT_MEMORY &&
        syntrel_list_physical(b.get())==physical,"borrowed budget before staging allocation");
    Ref outside[]{ref(source.n),ref(source.b)};
    check(syntrel_list_transfer(b.get(),nullptr,0,outside,2)==0,"release original children");
    release(b.get(),ref(list));
    // Failure after a partial owned decode: whole region cleanup drops
    // unfinished builders before child contexts, with no double free.
    builder=syntrel_list_begin(b.get(),&d,2,nullptr);
    source={syntrel_big_from_bits(big2.get(),8,0,&nine),syntrel_blob_from_bytes(blob2.get(),text,3,1)};
    check(builder && syntrel_list_put(b.get(),builder,bytes(source))==0 &&
        !syntrel_list_finish(b.get(),builder) && syntrel_list_status(b.get())==SYNTREL_INTERNAL,"partial builder never published");
    b.reset();
}

void prescan() {
    const syntrel_wire_type big_type{SYNTREL_WIRE_BIG,0,0,0,nullptr};
    const syntrel_wire_type text_type{SYNTREL_WIRE_TEXT,0,0,0,nullptr};
    const syntrel_wire_type fixed_type{SYNTREL_WIRE_FIXED,3,0,0,nullptr};
    const syntrel_wire_type* inner_child[]{&fixed_type};
    const syntrel_wire_type inner{SYNTREL_WIRE_LIST,0,0,33,inner_child};
    const syntrel_wire_type* fields[]{&big_type,&text_type,&inner};
    const syntrel_wire_type product{SYNTREL_WIRE_PRODUCT,0,3,0,fields};
    const syntrel_wire_type* child[]{&product};
    const syntrel_wire_type outer{SYNTREL_WIRE_LIST,0,0,128,child};
    std::vector<uint8_t> encoded;
    auto word=[&](uint64_t value,unsigned n) {for (unsigned i=0;i<n;++i) encoded.push_back(static_cast<uint8_t>(value>>(8*i)));};
    word(2,8);
    word(5,4);word(9,1);word(2,8);encoded.push_back(0xc3);encoded.push_back(0xa9);
    word(2,8);encoded.push_back(3);encoded.push_back(7);
    word(1,4);word(1,1);word(0,8);word(0,8);
    auto scan=[&](uint64_t elements,uint64_t bits,uint64_t big_live,uint64_t blob_value,uint64_t blob_live,uint64_t list_live,
                  int32_t expected,const std::vector<uint8_t>& input) {
        Big big(syntrel_big_context_create(static_cast<uint32_t>(bits),big_live),syntrel_big_context_destroy);
        Blob blob(syntrel_blob_context_create(blob_value,blob_live),syntrel_blob_context_destroy);
        auto c=context(elements,list_live,0,syntrel_big_domain(big.get()),syntrel_blob_domain(blob.get()));
        uint64_t offset=0;
        check(syntrel_list_prescan(c.get(),&outer,input.data(),input.size(),&offset)==expected,"prescan status");
        check(offset==(expected==0?input.size():0) && !syntrel_big_peak(big.get()) && !syntrel_blob_peak(blob.get()) &&
            !syntrel_list_peak(c.get()) && !syntrel_list_physical(c.get()) && !syntrel_list_work(c.get()),"prescan no materialization; offset transactional");
    };
    scan(2,5,16,2,3,418,SYNTREL_OK,encoded);
    scan(1,0,0,0,0,0,SYNTREL_LIST_ELEMENTS,encoded);
    scan(2,4,0,0,0,0,SYNTREL_BIGINT_BITS,encoded);
    scan(2,5,0,1,0,0,SYNTREL_BLOB_BYTES,encoded);
    scan(2,5,15,2,0,0,SYNTREL_BIGINT_MEMORY,encoded);
    scan(2,5,16,2,2,0,SYNTREL_BLOB_MEMORY,encoded);
    scan(2,5,16,2,3,417,SYNTREL_LIST_MEMORY,encoded);
    for (std::size_t n=0;n<encoded.size();++n)
        scan(2,5,16,2,3,418,SYNTREL_BAD_ARGUMENT,std::vector<uint8_t>(encoded.begin(),encoded.begin()+n));
    auto invalid=encoded;invalid[12]=1; // nonminimal 5-bit signed value
    scan(2,5,16,2,3,418,SYNTREL_BAD_ARGUMENT,invalid);
    invalid=encoded;invalid[21]=0xff; // malformed UTF-8
    scan(2,5,16,2,3,418,SYNTREL_BAD_ARGUMENT,invalid);
    invalid=encoded;invalid[31]=0xff; // nonzero padding in UInt[3]
    scan(2,5,16,2,3,418,SYNTREL_BAD_ARGUMENT,invalid);
    // A previous limit error must not leak into a later malformed read.
    {
        auto reused=context(1,65,0);
        const uint8_t input[]{0xaa,1,0,0,0,0,0,0,0,7,0xbb};
        uint64_t cursor=1;
        auto attempt=[&](uint64_t size,int32_t expected) {
            check(syntrel_list_prescan(reused.get(),&inner,input,size,&cursor)==expected,
                "prescan return code on reused context");
            check(syntrel_list_status(reused.get())==expected,"prescan must replace stale context status");
            check(cursor==(expected==SYNTREL_OK?10:1) && !syntrel_list_live(reused.get()) &&
                !syntrel_list_peak(reused.get()) && !syntrel_list_physical(reused.get()) &&
                !syntrel_list_work(reused.get()),"prescan retry preserves resources and cursor");
        };
        const uint8_t over[]{0xaa,2,0,0,0,0,0,0,0,7,7};
        check(syntrel_list_prescan(reused.get(),&inner,over,sizeof over,&cursor)==SYNTREL_LIST_ELEMENTS &&
            cursor==1 && syntrel_list_status(reused.get())==SYNTREL_LIST_ELEMENTS,"prime prescan error");
        attempt(9,SYNTREL_BAD_ARGUMENT);
        attempt(0,SYNTREL_BAD_ARGUMENT);
        attempt(sizeof input,SYNTREL_OK);
    }
    const syntrel_wire_type chr{SYNTREL_WIRE_CHAR,21,0,0,nullptr};
    const syntrel_wire_type none{SYNTREL_WIRE_VARIANT,0,0,0,nullptr};
    const syntrel_wire_type* chr_field[]{&chr};
    const syntrel_wire_type some{SYNTREL_WIRE_VARIANT,0,1,0,chr_field};
    const syntrel_wire_type* variants[]{&none,&some};
    const syntrel_wire_type option{SYNTREL_WIRE_SUM,0,2,0,variants};
    const syntrel_wire_type* option_child[]{&option};
    const syntrel_wire_type opts{SYNTREL_WIRE_LIST,0,0,99,option_child};
    auto c=context(2,230,0);
    uint64_t offset=1;
    uint8_t wire[]{0xaa,2,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0x41,0,0,0xbb};
    check(syntrel_list_prescan(c.get(),&opts,wire,sizeof wire,&offset)==0 && offset==20,"prescan active payload and exact prefix");
    wire[17]=0;wire[18]=0xd8;offset=1;
    check(syntrel_list_prescan(c.get(),&opts,wire,sizeof wire,&offset)==SYNTREL_BAD_ARGUMENT && offset==1,"prescan invalid Char");
    const syntrel_wire_type unit{SYNTREL_WIRE_UNIT,0,0,0,nullptr};
    std::array<syntrel_wire_type,257> chain{};
    std::array<const syntrel_wire_type*,257> links{};
    std::vector<uint8_t> deep;
    auto deep_context=context(1,64*chain.size(),0);
    for (unsigned i=0;i<chain.size();++i) {
        links[i]=i?&chain[i-1]:&unit;
        chain[i]={SYNTREL_WIRE_LIST,0,0,32,&links[i]};
        deep.insert(deep.end(),{1,0,0,0,0,0,0,0});
    }
    deep.push_back(0);
    offset=(chain.size()-63)*8;
    check(syntrel_list_prescan(deep_context.get(),&chain[62],deep.data(),deep.size(),&offset)==0 && offset==deep.size(),"inline and overflow traversal");
    offset=0;
    check(syntrel_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size()-1,&offset)==SYNTREL_BAD_ARGUMENT && !offset,"deep truncation");
    check(syntrel_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==0 && offset==deep.size(),"deep unit");
    offset=0;
    const syntrel_wire_type cycle{SYNTREL_WIRE_PRODUCT,0,1,0,&links[0]};
    links[0]=&cycle;
    check(syntrel_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==SYNTREL_INTERNAL && !offset,"cyclic product");
    // Indirect arrays use heap accounts without adding a wire length.
    const syntrel_wire_type u8{SYNTREL_WIRE_FIXED,8,0,0,nullptr};
    const syntrel_wire_type* octet[]{&u8};
    const syntrel_wire_type fixed{SYNTREL_WIRE_ARRAY,0,4096,33,octet};
    std::vector<uint8_t> data(4097,0x33);
    auto exact=context(4096,32+4096*33,0);
    offset=1;
    check(syntrel_list_prescan(exact.get(),&fixed,data.data(),4096,&offset)==SYNTREL_BAD_ARGUMENT &&
          offset==1,"short indirect array preserves cursor");
    check(syntrel_list_prescan(exact.get(),&fixed,data.data(),data.size(),&offset)==0 &&
          offset==4097,"indirect array wire preserves fixed length");
    auto tight=context(4096,31+4096*33,0);
    offset=1;
    check(syntrel_list_prescan(tight.get(),&fixed,data.data(),data.size(),&offset)==SYNTREL_LIST_MEMORY &&
          offset==1,"indirect array preflight accounts for storage");
    offset=0;
    const syntrel_wire_type word24{SYNTREL_WIRE_FIXED,24,0,0,nullptr};
    links[0]=&word24;
    deep.insert(deep.end(),2,255);
    check(syntrel_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==0 && offset==deep.size(),
        "deep aligned fixed elements");
    const syntrel_wire_type* words[]{&word24};
    const syntrel_wire_type triple{SYNTREL_WIRE_ARRAY,0,3,0,words};
    const syntrel_wire_type* triples[]{&triple};
    const syntrel_wire_type rows{SYNTREL_WIRE_LIST,0,0,41,triples};
    uint8_t row[]{42,1,0,0,0,0,0,0,0, 255,0,1,2,3,4,5,6,7, 42};
    offset=1;
    check(syntrel_list_prescan(deep_context.get(),&rows,row,sizeof row-2,&offset)==SYNTREL_BAD_ARGUMENT && offset==1,
        "aligned array truncation is transactional");
    check(syntrel_list_prescan(deep_context.get(),&rows,row,sizeof row,&offset)==SYNTREL_OK && offset==sizeof row-1,
        "aligned array consumes exactly three 24-bit elements");
    offset=0;
    const syntrel_wire_type* unit_child[]{&unit};
    const syntrel_wire_type saturating{SYNTREL_WIRE_LIST,0,0,UINT64_MAX,unit_child};
    auto capacity=context(2,UINT64_MAX,0);
    uint8_t singleton[]{1,0,0,0,0,0,0,0,0};
    check(syntrel_list_prescan(capacity.get(),&saturating,singleton,sizeof singleton,&offset)==SYNTREL_LIST_MEMORY && !offset,
        "saturated charge cannot pass maximum live limit");
    const syntrel_wire_type* big_child[]{&big_type};
    const syntrel_wire_type big_list{SYNTREL_WIRE_LIST,0,0,32,big_child};
    uint8_t huge_width[]{1,0,0,0,0,0,0,0,255,255,255,255};
    check(syntrel_list_prescan(capacity.get(),&big_list,huge_width,sizeof huge_width,&offset)==SYNTREL_BAD_ARGUMENT && !offset,
        "truncated maximum u32 width");

}

void deep_release() {
    constexpr uint64_t count=100000, kept=count/2;
    // The last construction temporarily owns both the old and new roots.
    auto c=context(0,64*(2*count-1+kept),0);
    syntrel_list_leaf leaf{0,SYNTREL_PAYLOAD_LIST};
    const syntrel_list_descriptor capture{sizeof(syntrel_list*),32,1,&leaf,
        [](const uint8_t*)->uint64_t{return UINT64_MAX;},2};
    syntrel_list *last=nullptr,*snapshot=nullptr;
    for (uint64_t i=1;i<=count;++i) {
        auto* next=syntrel_shared_create(c.get(),&capture,bytes(last));
        check(next!=nullptr,"build deep capture chain");
        if (last) release(c.get(),ref(last));
        last=next;
        if (i==kept) {
            snapshot=last;
            auto held=ref(snapshot);
            check(syntrel_list_transfer(c.get(),&held,1,nullptr,0)==0,"keep intermediate capture");
        }
    }
    syntrel_payload_charge total{};
    check(syntrel_list_measure_slot(c.get(),&capture,bytes(last),&total)==0 &&
          total.list==count*64,"measure deep graph");
    check(!syntrel_shared_create(c.get(),&capture,bytes(last)) && syntrel_list_status(c.get())==SYNTREL_LIST_MEMORY &&
          syntrel_list_live(c.get())==(count+kept)*64 && syntrel_list_physical(c.get())==count*sizeof(last),
          "explicit memory limit preserves deep graph");
    release(c.get(),ref(last));
    check(syntrel_list_live(c.get())==kept*64 && syntrel_list_physical(c.get())==kept*sizeof(last),
          "drain stops at retained snapshot");
    release(c.get(),ref(snapshot));
    check(!syntrel_list_live(c.get()) && !syntrel_list_physical(c.get()),"iterative cascading release");
}
void shared_slots() {
    auto c=context(0,195,0);
    const syntrel_list_descriptor d{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    uint8_t byte=7;
    auto* a=syntrel_shared_create(c.get(),&d,&byte);
    auto* b=syntrel_shared_create(c.get(),&d,&byte);
    check(a && b && a!=b && *syntrel_shared_get(a)==7,"fresh identity");
    check(syntrel_list_encoded_size(a)==UINT64_MAX && !syntrel_list_at(a,0),"no wire encoding or indexing");
    check(syntrel_list_live(c.get())==130 && syntrel_list_physical(c.get())==2 && !syntrel_list_work(c.get()),"logical occurrence and physical allocation");
    auto r=ref(a);
    check(syntrel_list_transfer(c.get(),&r,1,nullptr,0)==0,"share alias");
    check(syntrel_list_live(c.get())==195 && syntrel_list_physical(c.get())==2,"alias shares backing");
    check(!syntrel_shared_create(c.get(),&d,&byte) && syntrel_list_status(c.get())==SYNTREL_LIST_MEMORY,"preflight capacity");
    release(c.get(),r);check(*syntrel_shared_get(a)==7,"another pin keeps identity alive");
    release(c.get(),r);release(c.get(),ref(b));
    check(!syntrel_list_live(c.get()) && !syntrel_list_physical(c.get()),"all identity slots reclaimed");
}

}
int main() {
    try {cow_remove();cow_insert();cow_updates();unchanged_payloads();payload_permutations();cow_append();reserved_append();owned_append();array_repeat();array_slices();fixed();limits();mixed();direct_transfers();atomic_cross_kind();builders();prescan();shared_slots();deep_release();std::cout<<"List runtime: "<<checks<<" checks, 0 failures\n";}
    catch (const std::exception& e){std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
