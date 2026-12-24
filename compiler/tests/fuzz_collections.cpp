#include "lang/list_runtime.h"
#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {
void check(bool ok) {
    if (!ok) std::abort();
}

int64_t argument(uint8_t byte) {
    if (byte==128) return INT64_MIN;
    if (byte==127) return INT64_MAX;
    return byte<128?byte:int(byte)-256;
}

void slices(const uint8_t* data,size_t size) {
    const unsigned mask=data[0]&7;
    const auto start=argument(data[1]),stop=argument(data[2]),step=argument(data[3]);
    const int64_t n=std::min<size_t>(size-4,128);
    auto* slots=data+4;
    const new_lang_list_descriptor descriptor{1,33,0,nullptr,[](const uint8_t*)->uint64_t{return 1;}};
    auto* c=new_lang_list_context_create(128,16384,16384,nullptr,nullptr);
    check(c);
    auto* source=new_lang_list_create(c,&descriptor,slots,n,0);
    check(source);
    // Enumerate selected indices directly, without sequence::plan or signed overflow.
    int64_t delta=mask&4?step:1;
    int64_t first=mask&1?start:(delta<0?n-1:0);
    int64_t end=mask&2?stop:(delta<0?-1:n);
    int32_t status=NEW_LANG_OK;
    if (!delta) status=NEW_LANG_SLICE_STEP;
    else if (((mask&1) && (start<0 || start>n || (delta<0 && start==n))) ||
             ((mask&2) && (stop<0 || stop>n))) status=NEW_LANG_SLICE_BOUNDS;
    std::vector<uint8_t> expected;
    if (!status) {
        delta=std::clamp(delta,-n-1,n+1);
        for (auto i=first;delta>0?i<end:i>end;i+=delta) expected.push_back(slots[i]);
    }
    auto verify=[&](new_lang_list* result) {
        check(new_lang_list_status(c)==status);
        if (status) {check(!result);return;}
        check(result && new_lang_list_length(result)==expected.size());
        check(new_lang_list_encoded_size(result)==8+expected.size());
        check(!new_lang_list_at(result,-1) && !new_lang_list_at(result,expected.size()));
        for (size_t i=0;i<expected.size();++i) check(*new_lang_list_at(result,i)==expected[i]);
        new_lang_payload_ref ref{result,NEW_LANG_PAYLOAD_LIST};
        check(!new_lang_list_transfer(c,nullptr,0,&ref,1));
    };
    verify(new_lang_array_slice(c,&descriptor,slots,n,1,mask,start,stop,step));
    verify(new_lang_list_slice(c,source,mask,start,stop,step));
    check(new_lang_list_work(c)==(status?0:2*(32+33*expected.size())));
    new_lang_payload_ref ref{source,NEW_LANG_PAYLOAD_LIST};
    check(!new_lang_list_transfer(c,nullptr,0,&ref,1));
    check(!new_lang_list_live(c) && !new_lang_list_physical(c));
    new_lang_list_context_destroy(c);
}

// A list of pairs (fixed arrays) of lists of fixed-width integers.
void wire(const uint8_t* data,size_t size) {
    constexpr unsigned widths[]={5,8,16,24,32,64,127,128};
    const auto bits=widths[data[0]>>5];
    const new_lang_wire_type scalar{NEW_LANG_WIRE_FIXED,bits,0,0,nullptr};
    const new_lang_wire_type* element=&scalar;
    const new_lang_wire_type inner{NEW_LANG_WIRE_LIST,0,0,32+(bits+7)/8,&element};
    const new_lang_wire_type* member=&inner;
    const new_lang_wire_type pair_type{NEW_LANG_WIRE_ARRAY,0,2,0,&member};
    const new_lang_wire_type* pair_element=&pair_type;
    const new_lang_wire_type outer{NEW_LANG_WIRE_LIST,0,0,96,&pair_element};
    // Generate canonical values even when the corpus has no length headers.
    const unsigned pairs=data[0]%5;
    std::vector<uint8_t> bytes{0xaa};
    auto length=[&](unsigned n) {
        bytes.push_back(n);
        bytes.insert(bytes.end(),7,0);
    };
    length(pairs);
    uint64_t charge=32+96*pairs;
    unsigned largest=pairs;
    size_t cursor=1;
    auto next=[&](){return data[cursor++%size];};
    for (unsigned i=0;i<2*pairs;++i) {
        unsigned n=next()%17;
        largest=std::max(largest,n);
        length(n);
        charge+=32+inner.logical_slot*n;
        for (unsigned j=0;j<n;++j) {
            for (unsigned k=0;k<bits/8;++k) bytes.push_back(next());
            if (bits%8) bytes.push_back(next()&((1u<<(bits%8))-1));
        }
    }
    const auto end=bytes.size();
    bytes.push_back(0xbb);
    const unsigned limit=data[1]&31;
    const uint64_t budget=charge-(data[2]&1);
    auto* c=new_lang_list_context_create(limit,budget,0,nullptr,nullptr);
    check(c);
    auto scan=[&](const uint8_t* p,size_t count,uint64_t start) {
        uint64_t offset=start;
        auto code=new_lang_list_prescan(c,&outer,p,count,&offset);
        check(new_lang_list_status(c)==code);
        check(code?offset==start:offset>start && offset<=count);
        check(!new_lang_list_live(c) && !new_lang_list_peak(c) &&
              !new_lang_list_physical(c) && !new_lang_list_work(c));
        return std::pair{code,offset};
    };
    check(scan(bytes.data(),1+(data[3]+256u*data[2])%(end-1),1).first==NEW_LANG_BAD_ARGUMENT);
    auto [code,offset]=scan(bytes.data(),bytes.size(),1);
    check(code==(largest>limit?NEW_LANG_LIST_ELEMENTS:budget<charge?NEW_LANG_LIST_MEMORY:NEW_LANG_OK));
    if (!code) check(offset==end);
    // Exercise malformed internal lengths and padding as well as arbitrary raw input.
    const auto mutation=1+(data[1]+256u*data[3])%(end-1);
    bytes[mutation]^=next();
    scan(bytes.data(),end,1);
    scan(data,size,0);
    new_lang_list_context_destroy(c);
}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data,size_t size) {
    if (size>=4) {
        slices(data,size);
        wire(data,size);
    }
    return 0;
}
