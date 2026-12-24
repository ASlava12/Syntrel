#include "lang/list_runtime.h"
#include "lang/bigint_runtime.h"
#include "lang/blob_runtime.h"
#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
std::size_t checks;
void check(bool ok,const char* what) {++checks;if (!ok) throw std::runtime_error(what);}
using Context=std::unique_ptr<new_lang_list_context,decltype(&new_lang_list_context_destroy)>;
using Big=std::unique_ptr<new_lang_big_context,decltype(&new_lang_big_context_destroy)>;
using Blob=std::unique_ptr<new_lang_blob_context,decltype(&new_lang_blob_context_destroy)>;
Context context(uint64_t max,uint64_t live,uint64_t work,const new_lang_payload_domain* big=nullptr,const new_lang_payload_domain* blob=nullptr) {
    return {new_lang_list_context_create(max,live,work,big,blob),new_lang_list_context_destroy};
}
using Ref=new_lang_payload_ref;
Ref ref(new_lang_list* l) {return {l,NEW_LANG_PAYLOAD_LIST};}
Ref ref(new_lang_big* v) {return {v,NEW_LANG_PAYLOAD_BIG};}
Ref ref(new_lang_blob* v) {return {v,NEW_LANG_PAYLOAD_BLOB};}
void release(new_lang_list_context* c,Ref r) {
    check(new_lang_list_transfer(c,nullptr,0,&r,1)==NEW_LANG_OK,"release");
}
template<class T> const uint8_t* bytes(const T& value) {return reinterpret_cast<const uint8_t*>(&value);}
template<class T> T load(const new_lang_list* list,int64_t i) {
    T value{};
    auto* p=new_lang_list_at(list,i);
    if (!p) throw std::runtime_error("missing slot");
    std::memcpy(&value,p,sizeof value);return value;
}
void array_slices() {
    const new_lang_list_descriptor d{sizeof(uint32_t),36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    const uint32_t values[]{7,8,9,10};
    auto c=context(2,104,104);
    auto slice=[&](uint64_t stride,int64_t step) {
        return new_lang_array_slice(c.get(),&d,bytes(values),4,stride,4,0,0,step);
    };
    check(!slice(1,2) && new_lang_list_status(c.get())==NEW_LANG_INTERNAL,"reject mismatched physical stride");
    check(!slice(4,0) && new_lang_list_status(c.get())==NEW_LANG_SLICE_STEP,"array zero step");
    check(!slice(4,1) && new_lang_list_status(c.get())==NEW_LANG_LIST_ELEMENTS,"check output length");
    check(!new_lang_list_live(c.get()) && !new_lang_list_work(c.get()),"failed array slice charges nothing");
    auto* out=slice(4,-2);
    check(out && new_lang_list_length(out)==2 && load<uint32_t>(out,0)==10 && load<uint32_t>(out,1)==8,
          "array reverse stride under exact result budget");
    check(new_lang_list_live(c.get())==104 && new_lang_list_work(c.get())==104,"charge only selected elements");
}
void owned_append() {
    const new_lang_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto c=context(8,1024,32+5*36);
    auto* a=new_lang_list_create(c.get(),&d,nullptr,0,1);
    for (uint32_t i=0;i<5;++i) {
        auto slot=i==2?new_lang_list_at(a,1):bytes(i);
        check(new_lang_list_append_owned(c.get(),a,slot)==a,"append reuses exclusive header");
        check(load<uint32_t>(a,i)==(i==2?1:i),"append accepts a slot in the growing buffer");
    }
    check(new_lang_list_encoded_size(a)==28 && new_lang_list_physical(c.get())==32,"wire size excludes spare slots");
    check(new_lang_list_work(c.get())==212 && new_lang_list_live(c.get())==212,"only one charge per slot");
    uint32_t n=6;
    auto r=ref(a);
    check(new_lang_list_transfer(c.get(),&r,1,nullptr,0)==0,"pin another owner");
    check(!new_lang_list_append_owned(c.get(),a,bytes(n)) && new_lang_list_status(c.get())==NEW_LANG_INTERNAL,"reject nonexclusive append");
    release(c.get(),r);
    check(!new_lang_list_append_owned(c.get(),a,bytes(n)) && new_lang_list_status(c.get())==NEW_LANG_LIST_WORK,"enforce work budget");
    check(new_lang_list_length(a)==5 && new_lang_list_live(c.get())==212 && new_lang_list_work(c.get())==212,"failure preserves original");
    release(c.get(),r);
    check(!new_lang_list_physical(c.get()) && !new_lang_list_live(c.get()),"release capacity");
}
void cow_append() {
    const new_lang_list_descriptor d{4,36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    uint32_t initial=7,next=8;
    {
        auto c=context(8,104,172);
        auto* a=new_lang_list_create(c.get(),&d,bytes(initial),1,1);
        // Detaching a non-local value must be independent of host pins.
        auto* b=new_lang_list_append_cow(c.get(),a,new_lang_list_at(a,0),0);
        check(b && load<uint32_t>(b,1)==7 && new_lang_list_work(c.get())==172,"external storage pays for one detach");
        check(new_lang_list_live(c.get())==104 && new_lang_list_physical(c.get())==8,"release the last external pin");
        release(c.get(),ref(b));
    }
    for (auto work:{171u,208u}) {
        auto c=context(8,208,work);
        auto* a=new_lang_list_create(c.get(),&d,bytes(initial),1,1);
        auto r=ref(a);
        check(new_lang_list_transfer(c.get(),&r,1,nullptr,0)==0,"pin list snapshot");
        auto* b=new_lang_list_append_cow(c.get(),a,new_lang_list_at(a,0),1);
        check(new_lang_list_length(a)==1 && load<uint32_t>(a,0)==7,"snapshot survives detach");
        if (work==171) {
            check(!b && new_lang_list_status(c.get())==NEW_LANG_LIST_WORK,"charge detach before copying");
            check(new_lang_list_live(c.get())==136 && new_lang_list_work(c.get())==68 &&
                  new_lang_list_physical(c.get())==4,"failed detach preserves both owners and counters");
            release(c.get(),r);
        } else {
            check(b && b!=a && load<uint32_t>(b,1)==7 && new_lang_list_encoded_size(b)==16,"detach shared list");
            check(new_lang_list_live(c.get())==172 && new_lang_list_work(c.get())==172,"charge one copy");
            check(new_lang_list_append_cow(c.get(),b,bytes(next),1)==b,"second write reuses detached buffer");
            check(new_lang_list_work(c.get())==208 && new_lang_list_peak(c.get())==208,"linear work and no double billing");
            release(c.get(),ref(b));
        }
        release(c.get(),r);
        check(!new_lang_list_live(c.get()) && !new_lang_list_physical(c.get()),"release both COW owners");
    }
}
void cow_updates() {
    const new_lang_list_descriptor d{1,33,0,nullptr,[](const uint8_t* v)->uint64_t{return *v==255?UINT64_MAX:*v;}};
    uint8_t one=1,two=2;
    std::vector<uint8_t> data(65,1);
    data[33]=255;
    auto c=context(512,65536,65536);
    auto* a=new_lang_list_create(c.get(),&d,data.data(),data.size(),1);
    check(new_lang_list_encoded_size(a)==UINT64_MAX,"initial saturated size");
    check(new_lang_list_replace_cow(c.get(),a,33,&one,1)==a && new_lang_list_encoded_size(a)==73,
          "replacement removes a saturated length");
    auto* b=new_lang_list_create(c.get(),&d,data.data(),data.size(),1);
    check(new_lang_list_concat_cow(c.get(),a,b,1)==a && new_lang_list_encoded_size(a)==UINT64_MAX,
          "concat extends the indexed prefix");
    check(new_lang_list_replace_cow(c.get(),a,98,&two,1)==a && new_lang_list_encoded_size(a)==139,
          "rebuild summary after concatenation");
    auto r=ref(a);
    check(new_lang_list_transfer(c.get(),&r,1,nullptr,0)==0,"keep snapshot");
    auto* changed=new_lang_list_replace_cow(c.get(),a,0,&two,1);
    check(changed && changed!=a && load<uint8_t>(a,0)==1 && load<uint8_t>(changed,0)==2,"detach indexed write");
    check(new_lang_list_transfer(c.get(),&r,1,nullptr,0)==0,"retain second snapshot");
    auto* joined=new_lang_list_concat_cow(c.get(),a,a,1);
    check(joined && joined!=a && new_lang_list_length(a)==130 && new_lang_list_length(joined)==260 &&
          new_lang_list_encoded_size(joined)==270,"detach equal operands");
    release(c.get(),r);release(c.get(),ref(changed));release(c.get(),ref(joined));release(c.get(),ref(b));
    check(!new_lang_list_live(c.get()) && !new_lang_list_physical(c.get()),"reclaim summary storage");
    auto tight=context(4,1000,97);
    auto* item=new_lang_list_create(tight.get(),&d,&one,1,1);
    check(!new_lang_list_replace_cow(tight.get(),item,0,&two,1) && new_lang_list_status(tight.get())==NEW_LANG_LIST_WORK,
          "insufficient work for replacement");
    check(!new_lang_list_concat_cow(tight.get(),item,item,1) && new_lang_list_status(tight.get())==NEW_LANG_LIST_WORK,
          "insufficient work for concatenation");
    check(load<uint8_t>(item,0)==1 && new_lang_list_length(item)==1 && new_lang_list_work(tight.get())==65,
          "failed operations leave input and work intact");
    release(tight.get(),ref(item));
}
void fixed() {
    const new_lang_list_descriptor d{sizeof(uint32_t),36,0,nullptr,[](const uint8_t*)->uint64_t{return 4;}};
    auto c=context(5,1024,4096);
    check(static_cast<bool>(c),"context");
    const uint32_t values[]{1,2,3};
    auto* a=new_lang_list_create(c.get(),&d,bytes(values),3,1);
    check(a && new_lang_list_length(a)==3 && load<uint32_t>(a,1)==2,"create");
    check(new_lang_list_encoded_size(a)==20,"cached fixed wire size");
    check(new_lang_list_live(c.get())==140 && new_lang_list_work(c.get())==140 && new_lang_list_physical(c.get())==12,"constructor charge");
    check(!new_lang_list_at(a,-1) && !new_lang_list_at(a,3) && !new_lang_list_at(a,INT64_MAX),"index bounds");
    uint32_t four=4;
    auto* b=new_lang_list_append(c.get(),a,bytes(four));
    check(b && new_lang_list_length(b)==4 && load<uint32_t>(b,3)==4 && new_lang_list_length(a)==3,"append immutable");
    auto* c1=new_lang_list_replace(c.get(),b,1,bytes(four));
    check(c1 && load<uint32_t>(c1,1)==4 && load<uint32_t>(b,1)==2,"replace immutable");
    check(!new_lang_list_replace(c.get(),b,-1,bytes(four)) && new_lang_list_status(c.get())==NEW_LANG_INDEX,"replace checked");
    auto* reversed=new_lang_list_slice(c.get(),a,4,0,0,-1);
    check(reversed && load<uint32_t>(reversed,0)==3 && load<uint32_t>(reversed,2)==1,"reverse");
    auto* every=new_lang_list_slice(c.get(),b,4,0,0,2);
    check(every && new_lang_list_length(every)==2 && load<uint32_t>(every,1)==3,"stride");
    check(!new_lang_list_slice(c.get(),b,4,0,0,0) && new_lang_list_status(c.get())==NEW_LANG_SLICE_STEP,"zero step");
    check(!new_lang_list_slice(c.get(),b,1,-1,0,1) && new_lang_list_status(c.get())==NEW_LANG_SLICE_BOUNDS,"slice bounds");
    check(!new_lang_list_concat(c.get(),a,b) && new_lang_list_status(c.get())==NEW_LANG_LIST_ELEMENTS,"concat element limit");
    auto* both=new_lang_list_concat(c.get(),a,every);
    check(both && load<uint32_t>(both,4)==3 && new_lang_list_length(both)==5,"concat");
    check(new_lang_list_encoded_size(both)==28 && new_lang_list_encoded_size(every)==16,"cache concat and slice");
    auto live=new_lang_list_live(c.get());
    Ref pair[]={ref(a),ref(a)};
    auto work=new_lang_list_work(c.get());
    check(new_lang_list_compare_work(c.get(),pair,2)==0 && new_lang_list_work(c.get())==work+280,"comparison charged once");
    check(new_lang_list_transfer(c.get(),pair,2,&pair[0],1)==NEW_LANG_LIST_MEMORY &&
        new_lang_list_live(c.get())==live,"atomic rejected retain");
    for (auto* x:{a,b,c1,reversed,every,both}) release(c.get(),ref(x));
    check(!new_lang_list_live(c.get()) && !new_lang_list_physical(c.get()),"all storage reclaimed");
    const new_lang_list_descriptor empty_slot{1,32,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    auto* empty=new_lang_list_create(c.get(),&empty_slot,nullptr,0,0);
    check(empty && new_lang_list_live(c.get())==32 && !new_lang_list_at(empty,0),"empty nonzero logical charge");
    release(c.get(),ref(empty));
}
void limits() {
    const new_lang_list_descriptor d{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    uint8_t byte=2;
    auto c=context(1,66,64);
    check(!new_lang_list_create(c.get(),&d,&byte,2,1) && new_lang_list_status(c.get())==NEW_LANG_LIST_ELEMENTS,"length before read");
    check(!new_lang_list_create(c.get(),&d,&byte,1,1) && new_lang_list_status(c.get())==NEW_LANG_LIST_WORK,"work limit");
    check(!new_lang_list_live(c.get()) && !new_lang_list_work(c.get()) && !new_lang_list_physical(c.get()),"work failure atomic");
    auto no_list=context(1,0,0);
    check(!new_lang_list_begin(no_list.get(),&d,1,nullptr) &&
        new_lang_list_status(no_list.get())==NEW_LANG_LIST_MEMORY && !new_lang_list_physical(no_list.get()),"owned base before allocation");
    auto* a=new_lang_list_create(c.get(),&d,&byte,1,0);
    check(a && !new_lang_list_work(c.get()) && new_lang_list_live(c.get())==65,"wire constant skips work");
    check(!new_lang_list_create(c.get(),&d,&byte,1,1) && new_lang_list_status(c.get())==NEW_LANG_LIST_MEMORY,"live priority");
    release(c.get(),ref(a));
    const new_lang_list_descriptor enormous{64*1024*1024,64,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    auto large=context(4,10000,10000);
    check(!new_lang_list_create(large.get(),&enormous,&byte,2,1) &&
        new_lang_list_status(large.get())==NEW_LANG_LIST_PHYSICAL,"physical ceiling before reading");
    const new_lang_list_leaf invalid_leaf{1,NEW_LANG_PAYLOAD_LIST};
    const new_lang_list_descriptor invalid{sizeof(void*),32,1,&invalid_leaf,[](const uint8_t*)->uint64_t{return 1;}};
    check(!new_lang_list_create(large.get(),&invalid,nullptr,0,0) && new_lang_list_status(large.get())==NEW_LANG_INTERNAL,"descriptor bounds");
    check(!context(UINT64_MAX,100,100),"configuration ceiling");
    auto app=context(1ull<<40,UINT64_MAX,UINT64_MAX);
    check(app && !new_lang_list_create(app.get(),&enormous,&byte,1ull<<40,1) &&
          new_lang_list_status(app.get())==NEW_LANG_LIST_PHYSICAL,"stride overflow before reading");
    const new_lang_list_descriptor wide{1024,1056,0,nullptr,[](const uint8_t*)->uint64_t{return 1024;}};
    auto* builder=new_lang_list_begin(app.get(),&wide,65537,nullptr);
    check(builder && new_lang_list_physical(app.get())>64*1024*1024,"grow past former physical quota");
}
void mixed() {
    Big big(new_lang_big_context_create(128,64),new_lang_big_context_destroy);
    Blob blob(new_lang_blob_context_create(128,64),new_lang_blob_context_destroy);
    auto c=context(10,2048,4096,new_lang_big_domain(big.get()),new_lang_blob_domain(blob.get()));
    uint8_t nine=9;
    auto* number=new_lang_big_from_bits(big.get(),8,0,&nine);
    const uint8_t text[]{'x','y','z'};
    auto* word=new_lang_blob_from_bytes(blob.get(),text,3,1);
    struct Slot {new_lang_big* n;new_lang_blob* b;};
    const new_lang_list_leaf leaves[]{{offsetof(Slot,n),NEW_LANG_PAYLOAD_BIG},{offsetof(Slot,b),NEW_LANG_PAYLOAD_BLOB}};
    const new_lang_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t* p)->uint64_t{
        Slot value;std::memcpy(&value,p,sizeof value);
        return (value.n?new_lang_big_encoded_size(value.n):0)+new_lang_blob_encoded_size(value.b);
    }};
    // The second slot models an inactive variant's null BigInt leaf.
    Slot slots[]{{number,word},{nullptr,word}};
    auto* inner=new_lang_list_create(c.get(),&d,bytes(slots),2,1);
    new_lang_payload_charge q{};
    new_lang_list_charge(inner,&q);
    check(inner && q.bigint==8 && q.blob==6 && q.list==224,"mixed cached charge");
    check(new_lang_big_live(big.get())==16 && new_lang_blob_live(blob.get())==9,"child logical copies");
    Ref originals[]{ref(number),ref(word)};
    check(new_lang_list_transfer(c.get(),nullptr,0,originals,2)==0 && new_lang_big_live(big.get())==8 &&
        new_lang_blob_live(blob.get())==6,"children retained physically by list");
    // Physical pins are *not* per logical alias, but all recursive
    // occurrences contribute to the three logical accounts.
    const new_lang_list_leaf nested_leaf{0,NEW_LANG_PAYLOAD_LIST};
    const new_lang_list_descriptor nested{sizeof(new_lang_list*),32,1,&nested_leaf,[](const uint8_t* p)->uint64_t {
        new_lang_list* value;std::memcpy(&value,p,sizeof value);return new_lang_list_encoded_size(value);
    }};
    new_lang_list* repeated[]{inner,inner};
    auto* outer=new_lang_list_create(c.get(),&nested,bytes(repeated),2,1);
    new_lang_list_charge(outer,&q);
    check(outer && q.bigint==16 && q.blob==12 && q.list==544,"nested cached charge with repeated child");
    check(new_lang_list_encoded_size(outer)==8+2*new_lang_list_encoded_size(inner),"cached nested wire without graph traversal");
    check(new_lang_big_live(big.get())==24 && new_lang_blob_live(blob.get())==18 &&
        new_lang_list_live(c.get())==768,"nested logical copies");
    release(c.get(),ref(inner));
    auto* borrowed=load<new_lang_list*>(outer,1);
    auto leaf=load<Slot>(borrowed,0);
    check(new_lang_big_compare_constant(leaf.n,0,1,&nine)==0 && new_lang_blob_byte_length(leaf.b)==3,
        "nested borrowed handles still alive");
    // Keep the inner list and a direct child simultaneously, while
    // releasing both outer occurrences. Preflight the final triple before
    // dropping the physical owner; acquired children survive cascading free.
    Ref acquire[]{ref(borrowed),ref(leaf.n),ref(leaf.b)};
    Ref drop[]{ref(outer)};
    check(new_lang_list_transfer(c.get(),acquire,3,drop,1)==0 &&
        new_lang_big_live(big.get())==16 && new_lang_blob_live(blob.get())==9 &&
        new_lang_list_live(c.get())==224,"cross-kind simultaneous move");
    release(c.get(),ref(borrowed));
    check(new_lang_big_compare_constant(leaf.n,0,1,&nine)==0 && new_lang_blob_byte_length(leaf.b)==3,
        "direct child survives final container pin");
    release(c.get(),ref(leaf.n));release(c.get(),ref(leaf.b));
    check(!new_lang_big_live(big.get()) && !new_lang_blob_live(blob.get()) && !new_lang_list_live(c.get()) &&
        !new_lang_list_physical(c.get()),"recursive release");
}
void array_repeat() {
    constexpr uint64_t count=4096, amount=32+count*32;
    Blob blob(new_lang_blob_context_create(128,count+1),new_lang_blob_context_destroy);
    auto c=context(count+1,amount+32,amount+count,nullptr,new_lang_blob_domain(blob.get()));
    const uint8_t x=42;
    auto* value=new_lang_blob_from_bytes(blob.get(),&x,1,0);
    const new_lang_list_leaf leaf{0,NEW_LANG_PAYLOAD_BLOB};
    const new_lang_list_descriptor d{sizeof(void*),32,1,&leaf,[](const uint8_t* p)->uint64_t {
        new_lang_blob* item;std::memcpy(&item,p,sizeof item);return new_lang_blob_encoded_size(item);
    }};
    check(!new_lang_list_repeat(c.get(),&d,bytes(value),count+1) &&
          new_lang_list_status(c.get())==NEW_LANG_BLOB_MEMORY,"array.fill measures all repeated payloads");
    check(new_lang_blob_live(blob.get())==1 && !new_lang_list_physical(c.get()) &&
          !new_lang_list_work(c.get()),"failed array.fill leaves all accounts unchanged");
    auto* a=new_lang_list_repeat(c.get(),&d,bytes(value),count);
    check(a && new_lang_list_live(c.get())==amount && new_lang_blob_live(blob.get())==count+1 &&
          new_lang_list_work(c.get())==amount+count,"array.fill exact budget");
    release(c.get(),ref(value));
    check(load<new_lang_blob*>(a,count-1)==value && new_lang_blob_live(blob.get())==count,
          "array.fill pins the source after the caller releases it");
    release(c.get(),ref(a));
    check(!new_lang_list_live(c.get()) && !new_lang_blob_live(blob.get()) &&
          !new_lang_list_physical(c.get()),"array.fill releases all occurrences");
}
void atomic_cross_kind() {
    Big big(new_lang_big_context_create(128,16),new_lang_big_context_destroy);
    Blob blob(new_lang_blob_context_create(128,2),new_lang_blob_context_destroy);
    auto c=context(10,256,1024,new_lang_big_domain(big.get()),new_lang_blob_domain(blob.get()));
    uint8_t x=1;
    auto* n=new_lang_big_from_bits(big.get(),8,0,&x);
    auto* b=new_lang_blob_from_bytes(blob.get(),&x,1,0);
    const new_lang_list_leaf leaf{0,NEW_LANG_PAYLOAD_BLOB};
    const new_lang_list_descriptor d{sizeof(void*),32,1,&leaf,[](const uint8_t* p)->uint64_t {
        new_lang_blob* value;std::memcpy(&value,p,sizeof value);return new_lang_blob_encoded_size(value);
    }};
    auto* list=new_lang_list_create(c.get(),&d,bytes(b),1,0);
    check(list && new_lang_blob_live(blob.get())==2,"initial blob budget");
    Ref acquire[]{ref(n),ref(list)};
    auto big_peak=new_lang_big_peak(big.get()),list_peak=new_lang_list_peak(c.get());
    check(new_lang_list_transfer(c.get(),acquire,2,nullptr,0)==NEW_LANG_BLOB_MEMORY &&
        new_lang_big_live(big.get())==8 && new_lang_big_peak(big.get())==big_peak &&
        new_lang_list_peak(c.get())==list_peak,"all-kind failed transfer leaves accounts and peaks unchanged");
    Ref drop[]{ref(b)};
    check(new_lang_list_transfer(c.get(),acquire,2,drop,1)==0 && new_lang_big_live(big.get())==16 &&
        new_lang_blob_live(blob.get())==2,"same-kind logical cancellation across list and direct values");
    Ref release_all[]{ref(n),ref(n),ref(list),ref(list)};
    check(new_lang_list_transfer(c.get(),nullptr,0,release_all,4)==0 && !new_lang_big_live(big.get()) &&
        !new_lang_blob_live(blob.get()) && !new_lang_list_live(c.get()),"all references released");
}
void builders() {
    Big big(new_lang_big_context_create(128,8),new_lang_big_context_destroy);
    Blob blob(new_lang_blob_context_create(128,3),new_lang_blob_context_destroy);
    auto c=context(2,256,512,new_lang_big_domain(big.get()),new_lang_blob_domain(blob.get()));
    struct Slot {new_lang_big* n;new_lang_blob* b;};
    const new_lang_list_leaf leaves[]{{offsetof(Slot,n),NEW_LANG_PAYLOAD_BIG},{offsetof(Slot,b),NEW_LANG_PAYLOAD_BLOB}};
    const new_lang_list_descriptor d{sizeof(Slot),96,2,leaves,[](const uint8_t* p)->uint64_t{
        Slot value;std::memcpy(&value,p,sizeof value);
        return (value.n?new_lang_big_encoded_size(value.n):0)+new_lang_blob_encoded_size(value.b);
    }};
    new_lang_payload_charge desired{8,3,128};
    check(new_lang_list_preflight(c.get(),&desired)==0 && !new_lang_big_live(big.get()),"known charge preflight");
    auto* builder=new_lang_list_begin(c.get(),&d,1,nullptr);
    check(builder && new_lang_list_physical(c.get())==sizeof(Slot) && !new_lang_list_live(c.get()),"owned staging allocation");
    uint8_t nine=9;
    const uint8_t text[]{'a','b','c'};
    Slot owned{new_lang_big_from_bits(big.get(),8,0,&nine),new_lang_blob_from_bytes(blob.get(),text,3,1)};
    check(owned.n && owned.b && new_lang_list_put(c.get(),builder,bytes(owned))==0,"adopt children");
    auto* list=new_lang_list_finish(c.get(),builder);
    new_lang_payload_charge total{};
    new_lang_list_charge(list,&total);
    check(new_lang_list_encoded_size(list)==8+new_lang_big_encoded_size(owned.n)+new_lang_blob_encoded_size(owned.b),"owned builder wire cache");
    check(list && total.bigint==8 && total.blob==3 && total.list==128 &&
        new_lang_big_peak(big.get())==8 && new_lang_blob_peak(blob.get())==3 &&
        !new_lang_list_work(c.get()),"owned finish avoids temporary double-charge");
    check(load<Slot>(list,0).n==owned.n,"adopt preserves exact pointer");
    release(c.get(),ref(list));
    check(!new_lang_big_live(big.get()) && !new_lang_blob_live(blob.get()) && !new_lang_list_physical(c.get()),"adopt final release");
    // Borrowed construction uses one reusable slot plus a charge accumulator.
    Big big2(new_lang_big_context_create(128,16),new_lang_big_context_destroy);
    Blob blob2(new_lang_blob_context_create(128,6),new_lang_blob_context_destroy);
    auto b=context(2,256,512,new_lang_big_domain(big2.get()),new_lang_blob_domain(blob2.get()));
    Slot source{new_lang_big_from_bits(big2.get(),8,0,&nine),new_lang_blob_from_bytes(blob2.get(),text,3,1)};
    new_lang_payload_charge children{};
    check(new_lang_list_measure_slot(b.get(),&d,bytes(source),&children)==0 && children.bigint==8 && children.blob==3,"measure borrowed slot");
    builder=new_lang_list_begin(b.get(),&d,1,&children);
    check(builder && new_lang_list_put(b.get(),builder,bytes(source))==0,"borrowed staging");
    list=new_lang_list_finish(b.get(),builder);
    check(list && new_lang_big_live(big2.get())==16 && new_lang_blob_live(blob2.get())==6 &&
        new_lang_list_work(b.get())==139,"borrowed finish charges once");
    auto physical=new_lang_list_physical(b.get());
    check(!new_lang_list_begin(b.get(),&d,1,&children) && new_lang_list_status(b.get())==NEW_LANG_BIGINT_MEMORY &&
        new_lang_list_physical(b.get())==physical,"borrowed budget before staging allocation");
    Ref outside[]{ref(source.n),ref(source.b)};
    check(new_lang_list_transfer(b.get(),nullptr,0,outside,2)==0,"release original children");
    release(b.get(),ref(list));
    // Failure after a partial owned decode: whole region cleanup drops
    // unfinished builders before child contexts, with no double free.
    builder=new_lang_list_begin(b.get(),&d,2,nullptr);
    source={new_lang_big_from_bits(big2.get(),8,0,&nine),new_lang_blob_from_bytes(blob2.get(),text,3,1)};
    check(builder && new_lang_list_put(b.get(),builder,bytes(source))==0 &&
        !new_lang_list_finish(b.get(),builder) && new_lang_list_status(b.get())==NEW_LANG_INTERNAL,"partial builder never published");
    b.reset();
}

void prescan() {
    const new_lang_wire_type big_type{NEW_LANG_WIRE_BIG,0,0,0,nullptr};
    const new_lang_wire_type text_type{NEW_LANG_WIRE_TEXT,0,0,0,nullptr};
    const new_lang_wire_type fixed_type{NEW_LANG_WIRE_FIXED,3,0,0,nullptr};
    const new_lang_wire_type* inner_child[]{&fixed_type};
    const new_lang_wire_type inner{NEW_LANG_WIRE_LIST,0,0,33,inner_child};
    const new_lang_wire_type* fields[]{&big_type,&text_type,&inner};
    const new_lang_wire_type product{NEW_LANG_WIRE_PRODUCT,0,3,0,fields};
    const new_lang_wire_type* child[]{&product};
    const new_lang_wire_type outer{NEW_LANG_WIRE_LIST,0,0,128,child};
    std::vector<uint8_t> encoded;
    auto word=[&](uint64_t value,unsigned n) {for (unsigned i=0;i<n;++i) encoded.push_back(static_cast<uint8_t>(value>>(8*i)));};
    word(2,8);
    word(5,4);word(9,1);word(2,8);encoded.push_back(0xc3);encoded.push_back(0xa9);
    word(2,8);encoded.push_back(3);encoded.push_back(7);
    word(1,4);word(1,1);word(0,8);word(0,8);
    auto scan=[&](uint64_t elements,uint64_t bits,uint64_t big_live,uint64_t blob_value,uint64_t blob_live,uint64_t list_live,
                  int32_t expected,const std::vector<uint8_t>& input) {
        Big big(new_lang_big_context_create(static_cast<uint32_t>(bits),big_live),new_lang_big_context_destroy);
        Blob blob(new_lang_blob_context_create(blob_value,blob_live),new_lang_blob_context_destroy);
        auto c=context(elements,list_live,0,new_lang_big_domain(big.get()),new_lang_blob_domain(blob.get()));
        uint64_t offset=0;
        check(new_lang_list_prescan(c.get(),&outer,input.data(),input.size(),&offset)==expected,"prescan status");
        check(offset==(expected==0?input.size():0) && !new_lang_big_peak(big.get()) && !new_lang_blob_peak(blob.get()) &&
            !new_lang_list_peak(c.get()) && !new_lang_list_physical(c.get()) && !new_lang_list_work(c.get()),"prescan no materialization; offset transactional");
    };
    scan(2,5,16,2,3,418,NEW_LANG_OK,encoded);
    scan(1,0,0,0,0,0,NEW_LANG_LIST_ELEMENTS,encoded);
    scan(2,4,0,0,0,0,NEW_LANG_BIGINT_BITS,encoded);
    scan(2,5,0,1,0,0,NEW_LANG_BLOB_BYTES,encoded);
    scan(2,5,15,2,0,0,NEW_LANG_BIGINT_MEMORY,encoded);
    scan(2,5,16,2,2,0,NEW_LANG_BLOB_MEMORY,encoded);
    scan(2,5,16,2,3,417,NEW_LANG_LIST_MEMORY,encoded);
    for (std::size_t n=0;n<encoded.size();++n)
        scan(2,5,16,2,3,418,NEW_LANG_BAD_ARGUMENT,std::vector<uint8_t>(encoded.begin(),encoded.begin()+n));
    auto invalid=encoded;invalid[12]=1; // nonminimal 5-bit signed value
    scan(2,5,16,2,3,418,NEW_LANG_BAD_ARGUMENT,invalid);
    invalid=encoded;invalid[21]=0xff; // malformed UTF-8
    scan(2,5,16,2,3,418,NEW_LANG_BAD_ARGUMENT,invalid);
    invalid=encoded;invalid[31]=0xff; // nonzero padding in UInt[3]
    scan(2,5,16,2,3,418,NEW_LANG_BAD_ARGUMENT,invalid);
    // A previous limit error must not leak into a later malformed read.
    {
        auto reused=context(1,65,0);
        const uint8_t input[]{0xaa,1,0,0,0,0,0,0,0,7,0xbb};
        uint64_t cursor=1;
        auto attempt=[&](uint64_t size,int32_t expected) {
            check(new_lang_list_prescan(reused.get(),&inner,input,size,&cursor)==expected,
                "prescan return code on reused context");
            check(new_lang_list_status(reused.get())==expected,"prescan must replace stale context status");
            check(cursor==(expected==NEW_LANG_OK?10:1) && !new_lang_list_live(reused.get()) &&
                !new_lang_list_peak(reused.get()) && !new_lang_list_physical(reused.get()) &&
                !new_lang_list_work(reused.get()),"prescan retry preserves resources and cursor");
        };
        const uint8_t over[]{0xaa,2,0,0,0,0,0,0,0,7,7};
        check(new_lang_list_prescan(reused.get(),&inner,over,sizeof over,&cursor)==NEW_LANG_LIST_ELEMENTS &&
            cursor==1 && new_lang_list_status(reused.get())==NEW_LANG_LIST_ELEMENTS,"prime prescan error");
        attempt(9,NEW_LANG_BAD_ARGUMENT);
        attempt(0,NEW_LANG_BAD_ARGUMENT);
        attempt(sizeof input,NEW_LANG_OK);
    }
    const new_lang_wire_type chr{NEW_LANG_WIRE_CHAR,21,0,0,nullptr};
    const new_lang_wire_type none{NEW_LANG_WIRE_VARIANT,0,0,0,nullptr};
    const new_lang_wire_type* chr_field[]{&chr};
    const new_lang_wire_type some{NEW_LANG_WIRE_VARIANT,0,1,0,chr_field};
    const new_lang_wire_type* variants[]{&none,&some};
    const new_lang_wire_type option{NEW_LANG_WIRE_SUM,0,2,0,variants};
    const new_lang_wire_type* option_child[]{&option};
    const new_lang_wire_type opts{NEW_LANG_WIRE_LIST,0,0,99,option_child};
    auto c=context(2,230,0);
    uint64_t offset=1;
    uint8_t wire[]{0xaa,2,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0x41,0,0,0xbb};
    check(new_lang_list_prescan(c.get(),&opts,wire,sizeof wire,&offset)==0 && offset==20,"prescan active payload and exact prefix");
    wire[17]=0;wire[18]=0xd8;offset=1;
    check(new_lang_list_prescan(c.get(),&opts,wire,sizeof wire,&offset)==NEW_LANG_BAD_ARGUMENT && offset==1,"prescan invalid Char");
    const new_lang_wire_type unit{NEW_LANG_WIRE_UNIT,0,0,0,nullptr};
    std::array<new_lang_wire_type,257> chain{};
    std::array<const new_lang_wire_type*,257> links{};
    std::vector<uint8_t> deep;
    auto deep_context=context(1,64*chain.size(),0);
    for (unsigned i=0;i<chain.size();++i) {
        links[i]=i?&chain[i-1]:&unit;
        chain[i]={NEW_LANG_WIRE_LIST,0,0,32,&links[i]};
        deep.insert(deep.end(),{1,0,0,0,0,0,0,0});
    }
    deep.push_back(0);
    offset=(chain.size()-63)*8;
    check(new_lang_list_prescan(deep_context.get(),&chain[62],deep.data(),deep.size(),&offset)==0 && offset==deep.size(),"inline and overflow traversal");
    offset=0;
    check(new_lang_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size()-1,&offset)==NEW_LANG_BAD_ARGUMENT && !offset,"deep truncation");
    check(new_lang_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==0 && offset==deep.size(),"deep unit");
    offset=0;
    const new_lang_wire_type cycle{NEW_LANG_WIRE_PRODUCT,0,1,0,&links[0]};
    links[0]=&cycle;
    check(new_lang_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==NEW_LANG_INTERNAL && !offset,"cyclic product");
    // Indirect arrays use heap accounts without adding a wire length.
    const new_lang_wire_type u8{NEW_LANG_WIRE_FIXED,8,0,0,nullptr};
    const new_lang_wire_type* octet[]{&u8};
    const new_lang_wire_type fixed{NEW_LANG_WIRE_ARRAY,0,4096,33,octet};
    std::vector<uint8_t> data(4097,0x33);
    auto exact=context(4096,32+4096*33,0);
    offset=1;
    check(new_lang_list_prescan(exact.get(),&fixed,data.data(),4096,&offset)==NEW_LANG_BAD_ARGUMENT &&
          offset==1,"short indirect array preserves cursor");
    check(new_lang_list_prescan(exact.get(),&fixed,data.data(),data.size(),&offset)==0 &&
          offset==4097,"indirect array wire preserves fixed length");
    auto tight=context(4096,31+4096*33,0);
    offset=1;
    check(new_lang_list_prescan(tight.get(),&fixed,data.data(),data.size(),&offset)==NEW_LANG_LIST_MEMORY &&
          offset==1,"indirect array preflight accounts for storage");
    offset=0;
    const new_lang_wire_type word24{NEW_LANG_WIRE_FIXED,24,0,0,nullptr};
    links[0]=&word24;
    deep.insert(deep.end(),2,255);
    check(new_lang_list_prescan(deep_context.get(),&chain.back(),deep.data(),deep.size(),&offset)==0 && offset==deep.size(),
        "deep aligned fixed elements");
    const new_lang_wire_type* words[]{&word24};
    const new_lang_wire_type triple{NEW_LANG_WIRE_ARRAY,0,3,0,words};
    const new_lang_wire_type* triples[]{&triple};
    const new_lang_wire_type rows{NEW_LANG_WIRE_LIST,0,0,41,triples};
    uint8_t row[]{42,1,0,0,0,0,0,0,0, 255,0,1,2,3,4,5,6,7, 42};
    offset=1;
    check(new_lang_list_prescan(deep_context.get(),&rows,row,sizeof row-2,&offset)==NEW_LANG_BAD_ARGUMENT && offset==1,
        "aligned array truncation is transactional");
    check(new_lang_list_prescan(deep_context.get(),&rows,row,sizeof row,&offset)==NEW_LANG_OK && offset==sizeof row-1,
        "aligned array consumes exactly three 24-bit elements");
    offset=0;
    const new_lang_wire_type* unit_child[]{&unit};
    const new_lang_wire_type saturating{NEW_LANG_WIRE_LIST,0,0,UINT64_MAX,unit_child};
    auto capacity=context(2,UINT64_MAX,0);
    uint8_t singleton[]{1,0,0,0,0,0,0,0,0};
    check(new_lang_list_prescan(capacity.get(),&saturating,singleton,sizeof singleton,&offset)==NEW_LANG_LIST_MEMORY && !offset,
        "saturated charge cannot pass maximum live limit");
    const new_lang_wire_type* big_child[]{&big_type};
    const new_lang_wire_type big_list{NEW_LANG_WIRE_LIST,0,0,32,big_child};
    uint8_t huge_width[]{1,0,0,0,0,0,0,0,255,255,255,255};
    check(new_lang_list_prescan(capacity.get(),&big_list,huge_width,sizeof huge_width,&offset)==NEW_LANG_BAD_ARGUMENT && !offset,
        "truncated maximum u32 width");

}

void deep_release() {
    constexpr uint64_t count=100000, kept=count/2;
    // The last construction temporarily owns both the old and new roots.
    auto c=context(0,64*(2*count-1+kept),0);
    new_lang_list_leaf leaf{0,NEW_LANG_PAYLOAD_LIST};
    const new_lang_list_descriptor capture{sizeof(new_lang_list*),32,1,&leaf,
        [](const uint8_t*)->uint64_t{return UINT64_MAX;},2};
    new_lang_list *last=nullptr,*snapshot=nullptr;
    for (uint64_t i=1;i<=count;++i) {
        auto* next=new_lang_shared_create(c.get(),&capture,bytes(last));
        check(next!=nullptr,"build deep capture chain");
        if (last) release(c.get(),ref(last));
        last=next;
        if (i==kept) {
            snapshot=last;
            auto held=ref(snapshot);
            check(new_lang_list_transfer(c.get(),&held,1,nullptr,0)==0,"keep intermediate capture");
        }
    }
    new_lang_payload_charge total{};
    check(new_lang_list_measure_slot(c.get(),&capture,bytes(last),&total)==0 &&
          total.list==count*64,"measure deep graph");
    check(!new_lang_shared_create(c.get(),&capture,bytes(last)) && new_lang_list_status(c.get())==NEW_LANG_LIST_MEMORY &&
          new_lang_list_live(c.get())==(count+kept)*64 && new_lang_list_physical(c.get())==count*sizeof(last),
          "explicit memory limit preserves deep graph");
    release(c.get(),ref(last));
    check(new_lang_list_live(c.get())==kept*64 && new_lang_list_physical(c.get())==kept*sizeof(last),
          "drain stops at retained snapshot");
    release(c.get(),ref(snapshot));
    check(!new_lang_list_live(c.get()) && !new_lang_list_physical(c.get()),"iterative cascading release");
}
void shared_slots() {
    auto c=context(0,195,0);
    const new_lang_list_descriptor d{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    uint8_t byte=7;
    auto* a=new_lang_shared_create(c.get(),&d,&byte);
    auto* b=new_lang_shared_create(c.get(),&d,&byte);
    check(a && b && a!=b && *new_lang_shared_get(a)==7,"fresh identity");
    check(new_lang_list_encoded_size(a)==UINT64_MAX && !new_lang_list_at(a,0),"no wire encoding or indexing");
    check(new_lang_list_live(c.get())==130 && new_lang_list_physical(c.get())==2 && !new_lang_list_work(c.get()),"logical occurrence and physical allocation");
    auto r=ref(a);
    check(new_lang_list_transfer(c.get(),&r,1,nullptr,0)==0,"share alias");
    check(new_lang_list_live(c.get())==195 && new_lang_list_physical(c.get())==2,"alias shares backing");
    check(!new_lang_shared_create(c.get(),&d,&byte) && new_lang_list_status(c.get())==NEW_LANG_LIST_MEMORY,"preflight capacity");
    release(c.get(),r);check(*new_lang_shared_get(a)==7,"another pin keeps identity alive");
    release(c.get(),r);release(c.get(),ref(b));
    check(!new_lang_list_live(c.get()) && !new_lang_list_physical(c.get()),"all identity slots reclaimed");
}

}
int main() {
    try {cow_updates();cow_append();owned_append();array_repeat();array_slices();fixed();limits();mixed();atomic_cross_kind();builders();prescan();shared_slots();deep_release();std::cout<<"List runtime: "<<checks<<" checks, 0 failures\n";}
    catch (const std::exception& e){std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
