#include "lang/bigint_runtime.h"
#include "lang/blob_runtime.h"
#include "lang/list_runtime.h"
#include <algorithm>
#include <cstdlib>
#include <vector>

namespace {
void require(bool ok) {
    if (!ok) std::abort();
}

// List[(Int, Text, Option[Bytes], Char)]. Only the active variant is on the wire.
using Type=new_lang_wire_type;
constexpr Type number{NEW_LANG_WIRE_BIG,0,0,0,nullptr};
constexpr Type text{NEW_LANG_WIRE_TEXT,0,0,0,nullptr};
constexpr Type bytes{NEW_LANG_WIRE_BYTES,0,0,0,nullptr};
constexpr Type character{NEW_LANG_WIRE_CHAR,21,0,0,nullptr};
constexpr const Type* payload[]={&bytes};
constexpr Type none{NEW_LANG_WIRE_VARIANT,0,0,0,nullptr};
constexpr Type some{NEW_LANG_WIRE_VARIANT,0,1,0,payload};
constexpr const Type* alternatives[]={&none,&some};
constexpr Type option{NEW_LANG_WIRE_SUM,0,2,0,alternatives};
constexpr const Type* fields[]={&number,&text,&option,&character};
constexpr Type row{NEW_LANG_WIRE_PRODUCT,0,4,0,fields};
constexpr const Type* rows[]={&row};
// Seven logical slots plus three bytes for Char (see emit-ir).
constexpr Type list{NEW_LANG_WIRE_LIST,0,0,7*32+3,rows};

struct Record {
    std::vector<uint8_t> wire{0xaa};
    unsigned bits{},longest{},big_cost{},blob_cost{};
    size_t width_at{},text_at{},tag_at{},char_at{};
    void word(uint64_t value,unsigned n) {
        for (unsigned i=0;i<n;++i) wire.push_back(uint8_t(value>>(8*i)));
    }
    void length(unsigned n) {
        word(n,8);
        longest=std::max(longest,n);
        blob_cost+=std::max(1u,n);
    }
};
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data,size_t size) {
    if (size<4) return 0;
    size_t cursor=3;
    auto next=[&](){return data[cursor++%size];};
    Record r;
    const unsigned count=1+data[0]%8;
    r.word(count,8);
    for (unsigned i=0;i<count;++i) {
        // Choose a minimal signed width. Adjacent top bits must differ.
        unsigned width=1u+next();
        r.width_at=r.wire.size();
        r.word(width,4);
        r.bits=std::max(r.bits,width);
        r.big_cost+=8*((width+63)/64);
        const auto start=r.wire.size();
        for (unsigned j=0;j<(width+7)/8;++j) r.wire.push_back(next());
        if (width%8) r.wire.back()&=(1u<<(width%8))-1;
        if (width>1) {
            unsigned sign=(r.wire.back()>>((width-1)%8))&1;
            auto& byte=r.wire[start+(width-2)/8];
            unsigned mask=1u<<((width-2)%8);
            byte=sign?byte&~mask:byte|mask;
        }
        // Keep the final Text nonempty so a targeted UTF-8 error is always possible.
        const unsigned n=next()%16+(i+1==count);
        r.length(n);
        r.text_at=r.wire.size();
        for (unsigned j=0;j<n;++j) r.wire.push_back(next()&127);
        r.tag_at=r.wire.size();
        bool present=next()&1;
        r.word(present,4);
        if (present) {
            unsigned length=next()%32;
            r.length(length);
            for (unsigned j=0;j<length;++j) r.wire.push_back(next());
        }
        r.char_at=r.wire.size();
        constexpr unsigned scalars[]={0,127,0xd7ff,0xe000,0xffff,0x10000,0x10ffff,0x1f642};
        r.word(scalars[next()%8],3);
    }
    const size_t end=r.wire.size();
    r.wire.push_back(0xbb);
    // Exact budgets and independent shortages, including simultaneous shortages.
    unsigned flags=data[1]&63;
    auto short_by_one=[&](unsigned bit){return (flags>>bit)&1;};
    auto* big=new_lang_big_context_create(r.bits-short_by_one(1),r.big_cost-short_by_one(3));
    auto* blob=new_lang_blob_context_create(r.longest-short_by_one(2),r.blob_cost-short_by_one(4));
    require(big && blob);
    auto* c=new_lang_list_context_create(count-short_by_one(0),32+count*list.logical_slot-short_by_one(5),0,
        new_lang_big_domain(big),new_lang_blob_domain(blob));
    require(c);
    auto scan=[&](size_t limit,int32_t expected) {
        uint64_t offset=1;
        require(new_lang_list_prescan(c,&list,r.wire.data(),limit,&offset)==expected);
        require(new_lang_list_status(c)==expected && offset==(expected?1:end));
        require(!new_lang_list_live(c) && !new_lang_list_peak(c) && !new_lang_list_work(c) &&
            !new_lang_list_physical(c) && !new_lang_blob_peak(blob) && !new_lang_big_peak(big));
    };
    scan(1+(data[2]+256u*data[3])%(end-1),NEW_LANG_BAD_ARGUMENT);
    auto corrupt=[&](size_t at,uint8_t value) {
        std::swap(value,r.wire[at]);
        scan(end,NEW_LANG_BAD_ARGUMENT);
        std::swap(value,r.wire[at]);
    };
    corrupt(r.width_at+3,255); // Truncated large integer.
    unsigned last_width=r.wire[r.width_at]+256u*r.wire[r.width_at+1];
    if (last_width>1) {
        size_t sign_byte=r.width_at+4+(last_width-1)/8;
        corrupt(sign_byte,r.wire[sign_byte]^(1u<<((last_width-1)%8)));
    }
    corrupt(r.text_at,255);
    corrupt(r.tag_at,2);
    corrupt(r.char_at+2,17); // Above U+10FFFF.
    scan(end+1,flags&1?NEW_LANG_LIST_ELEMENTS:flags&2?NEW_LANG_BIGINT_BITS:
        flags&4?NEW_LANG_BLOB_BYTES:flags&8?NEW_LANG_BIGINT_MEMORY:
        flags&16?NEW_LANG_BLOB_MEMORY:flags&32?NEW_LANG_LIST_MEMORY:NEW_LANG_OK);
    new_lang_list_context_destroy(c);
    new_lang_blob_context_destroy(blob);
    new_lang_big_context_destroy(big);
    return 0;
}
