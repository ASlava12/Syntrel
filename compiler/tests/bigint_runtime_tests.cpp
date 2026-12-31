#include "lang/bigint_runtime.h"
#include "lang/execution_limits.hpp"
#include "lang/decimal.hpp"
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>
#include <algorithm>
#include <random>

namespace {
std::size_t checks{};
void check(bool condition,const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
using Context=std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>;
Context context(uint32_t bits,uint64_t live) {
    return {syntrel_big_context_create(bits,live),syntrel_big_context_destroy};
}
std::vector<uint8_t> encode(syntrel_big* value) {
    std::vector<uint8_t> bytes(1024,0xab);
    check(syntrel_big_encode(value,bytes.data(),bytes.size())==SYNTREL_OK,"encode");
    uint32_t bits=0;
    for (unsigned i=0;i<4;++i) bits|=static_cast<uint32_t>(bytes[i])<<(i*8);
    bytes.resize(4+(bits+7)/8);
    return bytes;
}
void ownership() {
    auto ctx=context(1024,24);
    uint8_t two=2,three=3;
    auto* a=syntrel_big_from_bits(ctx.get(),3,0,&two);
    auto* b=syntrel_big_from_bits(ctx.get(),3,0,&three);
    check(a && b && syntrel_big_live(ctx.get())==16,"two initial references");
    syntrel_big* acquire[]={a,a};
    syntrel_big* release[]={a,b};
    check(syntrel_big_transfer(ctx.get(),acquire,2,release,2)==SYNTREL_OK,"aliased simultaneous transfer");
    check(syntrel_big_live(ctx.get())==16,"logical duplicate slots");
    check(encode(a)==std::vector<uint8_t>({3,0,0,0,2}),"alias remains live");
    syntrel_big* too_many[]={a,a};
    check(syntrel_big_transfer(ctx.get(),too_many,2,nullptr,0)==SYNTREL_BIGINT_MEMORY,"transfer over budget rejected");
    check(syntrel_big_live(ctx.get())==16,"failed transfer atomic");
    uint64_t requested=0,charged=0,limit=0;
    check(syntrel_big_live_error(ctx.get(),&requested,&charged,&limit) &&
          requested==8 && charged==24 && limit==24,"denied second alias after simulated first retain");
    auto* sum=syntrel_big_binary(ctx.get(),SYNTREL_BIG_ADD,a,a);
    check(sum && syntrel_big_peak(ctx.get())==24,"third slot");
    check(!syntrel_big_live_error(ctx.get(),&requested,&charged,&limit),"no stale denial on success");
    check(encode(sum)==std::vector<uint8_t>({4,0,0,0,4}),"sum");
    syntrel_big* outgoing[]={a,a,sum};
    check(syntrel_big_transfer(ctx.get(),nullptr,0,outgoing,3)==SYNTREL_OK,"all slots released");
    check(syntrel_big_live(ctx.get())==0,"no live slots");
    syntrel_big* inactive[]={nullptr,nullptr,nullptr};
    check(syntrel_big_transfer(ctx.get(),inactive,3,inactive,3)==SYNTREL_OK && syntrel_big_live(ctx.get())==0,"inactive sum slots have no charge");
    check(syntrel_big_payload(nullptr)==0,"inactive payload query has zero charge");
    auto* active=syntrel_big_from_bits(ctx.get(),3,0,&three);
    syntrel_big* mixed[]={nullptr,active,nullptr,active};
    check(syntrel_big_transfer(ctx.get(),mixed,4,&active,1)==SYNTREL_OK && syntrel_big_live(ctx.get())==16,"mixed active alias transfer");
    check(syntrel_big_transfer(ctx.get(),inactive,3,mixed,4)==SYNTREL_OK && syntrel_big_live(ctx.get())==0,"mixed active slots released exactly once per occurrence");
    // Reuse exactly the same context for many allocations: live payload
    // must not accumulate when detached storage is reused.
    for (unsigned i=0;i<10000;++i) {
        auto* v=syntrel_big_from_bits(ctx.get(),3,0,&three);
        check(v!=nullptr,"repeated create");
        check(syntrel_big_transfer(ctx.get(),nullptr,0,&v,1)==SYNTREL_OK,"repeated release");
    }
    check(syntrel_big_live(ctx.get())==0 && syntrel_big_peak(ctx.get())==24,"bounded repeated operations");
}
void fixed_imports() {
    auto owner=context(65,32);
    auto* ctx=owner.get();
    std::mt19937_64 random(742);
    for (uint32_t width=1;width<=64;++width) {
        const auto mask=UINT64_MAX>>(64-width);
        const auto top=uint64_t{1}<<(width-1);
        for (auto raw:std::vector<uint64_t>{0,1,top-1,top,mask,random()&mask}) {
            std::vector<uint8_t> bytes;
            for (unsigned shift=0;shift<width;shift+=8)
                bytes.push_back(static_cast<uint8_t>(raw>>shift));
            for (int sign:{0,1}) {
                auto* n=syntrel_big_from_bits(ctx,width,sign,bytes.data());
                const bool negative=sign && raw>=top;
                check(n && syntrel_big_negative(n)==negative &&
                      syntrel_big_count(n)==(negative?mask-raw+1:raw),"fixed input sign and magnitude");
                uint8_t output[10]{};
                output[0]=output[9]=0xa5;
                syntrel_big_write_fixed(n,64,output+1);
                const auto extended=negative?(raw|~mask):raw;
                for (unsigned i=0;i<8;++i)
                    check(output[i+1]==static_cast<uint8_t>(extended>>(8*i)),"unaligned 64-bit export");
                check(output[0]==0xa5 && output[9]==0xa5,"fixed output bounds");
                auto wire=encode(n);
                uint64_t offset=0;
                auto* copy=syntrel_big_decode(ctx,wire.data(),wire.size(),&offset);
                check(copy && offset==wire.size() && syntrel_big_compare(n,copy)==0,"canonical import");
                syntrel_big* drop[]={n,copy};
                check(syntrel_big_transfer(ctx,nullptr,0,drop,2)==SYNTREL_OK &&
                      !syntrel_big_live(ctx),"release converted values");
            }
        }
        if (width%8) {
            uint8_t invalid[8]{};
            invalid[width/8]=static_cast<uint8_t>(1u<<(width%8));
            check(!syntrel_big_from_bits(ctx,width,1,invalid) &&
                  syntrel_big_status(ctx)==SYNTREL_BAD_ARGUMENT && !syntrel_big_live(ctx),
                  "reject nonzero padding before reuse");
        }
    }
    check(syntrel_big_peak(ctx)==32,"unsigned maximum requires 65 signed bits");
}
void recycled_storage() {
    auto owner=context(65,16);
    auto* ctx=owner.get();
    uint8_t one=1;
    auto* a=syntrel_big_from_bits(ctx,1,0,&one);
    auto* minus=syntrel_big_from_bits(ctx,1,1,&one);
    check(a && minus && syntrel_big_compare(minus,a)<0,"distinct live signed operands");
    auto address=reinterpret_cast<uintptr_t>(minus);
    check(syntrel_big_transfer(ctx,&a,1,&minus,1)==SYNTREL_OK,"replace negative with second alias");
    uint32_t step=1;
    check(!syntrel_big_add_constant(ctx,a,0,1,&step) && syntrel_big_status(ctx)==SYNTREL_BIGINT_MEMORY,
          "cached storage does not bypass live budget");
    check(syntrel_big_transfer(ctx,nullptr,0,&a,1)==SYNTREL_OK,"release only one alias");
    uint32_t wide[]={0,0,1};
    check(!syntrel_big_add_constant(ctx,a,0,3,wide) && syntrel_big_status(ctx)==SYNTREL_BIGINT_BITS,
          "failed growth while reusing scratch");
    check(syntrel_big_live(ctx)==8 && syntrel_big_peak(ctx)==16,"failed operations leave accounting unchanged");
    auto other=context(65,16);
    auto* independent=syntrel_big_from_bits(other.get(),1,0,&one);
    check(independent && reinterpret_cast<uintptr_t>(independent)!=address,"detached node is private to context");
    auto* sum=syntrel_big_binary(ctx,SYNTREL_BIG_ADD,a,a);
    check(sum && reinterpret_cast<uintptr_t>(sum)==address && syntrel_big_status(ctx)==SYNTREL_OK,
          "recycle detached node after failed operations");
    check(syntrel_big_count(sum)==2 && syntrel_big_compare(a,independent)==0,"old sign reset and surviving alias intact");
    check(syntrel_big_transfer(ctx,nullptr,0,&a,1)==SYNTREL_OK,"last alias released");
    for (unsigned i=0;i<10000;++i) {
        auto* next=syntrel_big_add_constant(ctx,sum,i%2==0,1,&step);
        check(next && syntrel_big_count(next)==1+i%2 && syntrel_big_live(ctx)==16,"alternating recycled sums");
        check(syntrel_big_transfer(ctx,nullptr,0,&sum,1)==SYNTREL_OK,"release previous sum");
        sum=next;
    }
    check(syntrel_big_transfer(ctx,nullptr,0,&sum,1)==SYNTREL_OK && !syntrel_big_live(ctx),"release final sum");
}
void paired_storage() {
    auto owner=context(64,32);
    auto* ctx=owner.get();
    uint8_t minus_seven=249,three=3;
    auto* x=syntrel_big_from_bits(ctx,8,1,&minus_seven);
    auto* y=syntrel_big_from_bits(ctx,8,1,&three);
    check(x && y,"paired inputs");
    for (unsigned i=0;i<32;++i) {
        bool qr=i%2==0,exact=i%4<2;
        auto* first=syntrel_big_binary(ctx,qr?SYNTREL_BIG_DIV_PAIR:SYNTREL_BIG_MOD_PAIR,exact?y:x,y);
        check(first && syntrel_big_live(ctx)==24,"second payload is deferred");
        auto* second=syntrel_big_division_finish(ctx);
        check(second && first!=second && syntrel_big_live(ctx)==32,"distinct live paired results");
        auto* q=qr?first:second;
        auto* r=qr?second:first;
        check(encode(q)==(exact?std::vector<uint8_t>{2,0,0,0,1}:std::vector<uint8_t>{3,0,0,0,5}),
              "quotient sign and width reset");
        check(encode(r)==(exact?std::vector<uint8_t>{1,0,0,0,0}:std::vector<uint8_t>{3,0,0,0,2}),
              "canonical zero and positive remainder");
        syntrel_big* drop[]={i%8<4?q:r,i%8<4?r:q};
        check(!syntrel_big_transfer(ctx,nullptr,0,drop,2) && syntrel_big_live(ctx)==16,"release both results");
    }
    auto* first=syntrel_big_binary(ctx,SYNTREL_BIG_DIV_PAIR,x,y);
    check(first && !syntrel_big_transfer(ctx,&first,1,nullptr,0),"alias first result before finish");
    check(!syntrel_big_division_finish(ctx) && syntrel_big_status(ctx)==SYNTREL_BIGINT_MEMORY &&
          syntrel_big_live(ctx)==32,"second payload respects remaining budget");
    check(!syntrel_big_division_finish(ctx) && syntrel_big_status(ctx)==SYNTREL_INTERNAL,"failure clears pending word");
    syntrel_big* aliases[]={first,first};
    check(!syntrel_big_transfer(ctx,nullptr,0,aliases,2),"drop both aliases");
    check(syntrel_big_binary(ctx,SYNTREL_BIG_MOD_PAIR,x,y)!=nullptr,"context destruction with pending word");
}
void wide_values() {
    auto ctx=context(lang::maximum_bigint_bits,16);
    uint8_t one=1;
    auto* a=syntrel_big_from_bits(ctx.get(),1,0,&one);
    check(a && !syntrel_big_shift(ctx.get(),1,a,lang::maximum_bigint_bits-2) &&
          syntrel_big_status(ctx.get())==SYNTREL_BIGINT_MEMORY,"preflight large live charge");
    check(!syntrel_big_shift(ctx.get(),1,a,lang::maximum_bigint_bits-1) &&
          syntrel_big_status(ctx.get())==SYNTREL_BIGINT_BITS,"width before live charge");
    check(syntrel_big_peak(ctx.get())==8,"failed shifts leave peak unchanged");
    std::mt19937 gen(338);
    for (auto size:{31,32,33,63,64,65,127,128,129,2049,4097}) {
        for (auto fill:{0u,UINT32_MAX,1u}) {
            std::vector<uint32_t> words(size,fill);
            if (fill==1) for (auto& word:words) word=gen();
            if (!fill) words.back()=1;
            auto digits=lang::decimal::magnitude(words,false);
            check(lang::decimal::binary(digits)==words,"wide decimal round trip");
        }
    }
}
void encoding_and_limits() {
    auto ctx=context(8,1024);
    uint8_t minus128[]={128},one[]={1},zero[]={0};
    auto* a=syntrel_big_from_bits(ctx.get(),8,1,minus128);
    auto* b=syntrel_big_from_bits(ctx.get(),1,0,one);
    check(encode(a)==std::vector<uint8_t>({8,0,0,0,128}),"negative endpoint encoding");
    check(encode(b)==std::vector<uint8_t>({2,0,0,0,1}),"unsigned one canonicalized");
    check(syntrel_big_unary(ctx.get(),SYNTREL_BIG_NEG,a)==nullptr
          && syntrel_big_status(ctx.get())==SYNTREL_BIGINT_BITS,"negation resource limit");
    auto* z=syntrel_big_from_bits(ctx.get(),1,0,zero);
    check(syntrel_big_binary(ctx.get(),SYNTREL_BIG_DIV,a,z)==nullptr
          && syntrel_big_status(ctx.get())==SYNTREL_DIVIDE_ZERO,"division zero");
    check(!syntrel_big_binary(ctx.get(),SYNTREL_BIG_MOD,a,z) &&
          syntrel_big_status(ctx.get())==SYNTREL_DIVIDE_ZERO,"modulo zero");
    auto* minus_one=syntrel_big_from_bits(ctx.get(),1,1,one);
    auto live=syntrel_big_live(ctx.get());
    for (auto op:{SYNTREL_BIG_DIV,SYNTREL_BIG_MUL}) {
        check(!syntrel_big_binary(ctx.get(),op,a,minus_one) &&
              syntrel_big_status(ctx.get())==SYNTREL_BIGINT_BITS,"positive endpoint exceeds signed width");
        check(syntrel_big_live(ctx.get())==live,"failed word operation leaves live payload unchanged");
    }
    auto* exact=syntrel_big_binary(ctx.get(),SYNTREL_BIG_MOD,a,minus_one);
    check(exact && syntrel_big_compare(exact,z)==0,"modulo does not materialize out-of-budget quotient");
    check(syntrel_big_shift(ctx.get(),1,b,1000)==nullptr
          && syntrel_big_status(ctx.get())==SYNTREL_BIGINT_BITS,"large shift rejected before materialization");
    auto* shifted_zero=syntrel_big_shift(ctx.get(),1,z,UINT64_MAX);
    check(shifted_zero && encode(shifted_zero)==std::vector<uint8_t>({1,0,0,0,0}),"zero huge shift");
    std::vector<uint8_t> output(4,0x55),snapshot=output;
    check(syntrel_big_encode(a,output.data(),output.size())==SYNTREL_OUTPUT_SIZE && output==snapshot,"output unchanged on failure");
    std::vector<uint8_t> malformed{2,0,0,0,0};
    uint64_t offset=0;
    check(!syntrel_big_decode(ctx.get(),malformed.data(),malformed.size(),&offset)
          && syntrel_big_status(ctx.get())==SYNTREL_BAD_ARGUMENT && offset==0,"noncanonical encoded width");
    malformed={1,0,0,0,0xff};
    check(!syntrel_big_decode(ctx.get(),malformed.data(),malformed.size(),&offset)
          && offset==0,"nonzero encoded padding");
    std::vector<uint8_t> valid{8,0,0,0,128};
#if SIZE_MAX == UINT32_MAX
    check(!syntrel_big_decode(ctx.get(),valid.data(),(1ull<<32)+valid.size(),&offset) &&
          !offset && syntrel_big_status(ctx.get())==SYNTREL_BAD_ARGUMENT,"oversized 32-bit wire buffer");
#endif
    auto* decoded=syntrel_big_decode(ctx.get(),valid.data(),valid.size(),&offset);
    check(decoded && offset==5 && syntrel_big_compare(decoded,a)==0,"decode offset and value");
    // Deliberately leave live values. Destruction is the critical-failure
    // region cleanup path; normal paths above release each reference.
}
void limb_boundaries() {
    // Exercise allocation sizes and physical limb boundaries under sanitizers.
    // Correct mathematical results are checked by the independent native
    // differential/Python corpus, not by this allocation stress test.
    auto ctx=context(8192,65536);
    std::mt19937 random(110);
    for (unsigned repeat=0;repeat<256;++repeat) {
        unsigned aw=1+random()%2048,bw=1+random()%2048;
        std::vector<uint8_t> ab((aw+7)/8),bb((bw+7)/8);
        for (auto& x:ab) x=static_cast<uint8_t>(random());
        for (auto& x:bb) x=static_cast<uint8_t>(random());
        if (aw%8) ab.back()&=static_cast<uint8_t>((1u<<(aw%8))-1);
        if (bw%8) bb.back()&=static_cast<uint8_t>((1u<<(bw%8))-1);
        auto* a=syntrel_big_from_bits(ctx.get(),aw,1,ab.data());
        auto* b=syntrel_big_from_bits(ctx.get(),bw,1,bb.data());
        check(a && b,"random canonical input");
        for (auto op:{SYNTREL_BIG_ADD,SYNTREL_BIG_SUB,SYNTREL_BIG_MUL,SYNTREL_BIG_DIV,
                      SYNTREL_BIG_MOD,SYNTREL_BIG_AND,SYNTREL_BIG_OR,SYNTREL_BIG_XOR}) {
            auto* result=syntrel_big_binary(ctx.get(),op,a,b);
            if (!result) {
                check(syntrel_big_status(ctx.get())==SYNTREL_DIVIDE_ZERO,"only zero division may fail");
                continue;
            }
            auto bytes=encode(result);
            uint64_t offset=0;
            auto* copy=syntrel_big_decode(ctx.get(),bytes.data(),bytes.size(),&offset);
            check(copy && offset==bytes.size() && syntrel_big_compare(copy,result)==0,"encoded canonical roundtrip");
            syntrel_big* release[]={copy,result};
            check(syntrel_big_transfer(ctx.get(),nullptr,0,release,2)==SYNTREL_OK,"release roundtrip");
        }
        for (auto op:{SYNTREL_BIG_NEG,SYNTREL_BIG_NOT}) {
            auto* result=syntrel_big_unary(ctx.get(),op,a);
            check(result!=nullptr,"unary boundary allocation");
            check(syntrel_big_transfer(ctx.get(),nullptr,0,&result,1)==SYNTREL_OK,"release unary");
        }
        for (int left:{0,1}) {
            auto* result=syntrel_big_shift(ctx.get(),left,a,random()%4096);
            check(result!=nullptr,"shift boundary allocation");
            check(syntrel_big_transfer(ctx.get(),nullptr,0,&result,1)==SYNTREL_OK,"release shift");
        }
        syntrel_big* release[]={a,b};
        check(syntrel_big_transfer(ctx.get(),nullptr,0,release,2)==SYNTREL_OK && syntrel_big_live(ctx.get())==0,
              "all random iteration values released");
    }
}

void constant_comparisons() {
    auto ctx=context(64,8); // exactly one live register, no room for a second value
    std::vector<int64_t> values{INT64_MIN,INT64_MIN+1,INT32_MIN,-65536,-257,-256,-255,-129,-128,-127,-2,-1,0,1,2,127,128,255,256,257,65536,INT32_MAX,INT64_MAX};
    for (auto a:values) {
        uint8_t bits[8];
        for (unsigned i=0;i<8;++i) bits[i]=static_cast<uint8_t>(static_cast<uint64_t>(a)>>(i*8));
        auto* handle=syntrel_big_from_bits(ctx.get(),64,1,bits);
        check(handle!=nullptr,"constant comparison input");
        for (auto b:values) {
            uint64_t mag=b<0?uint64_t(0)-static_cast<uint64_t>(b):static_cast<uint64_t>(b);
            std::vector<uint8_t> bytes;
            while (mag) { bytes.push_back(static_cast<uint8_t>(mag)); mag>>=8; }
            int expected=a==b?0:(a<b?-1:1);
            check(syntrel_big_compare_constant(handle,b<0,static_cast<uint32_t>(bytes.size()),bytes.data())==expected,"mathematical signed constant comparison");
            check(syntrel_big_live(ctx.get())==8 && syntrel_big_peak(ctx.get())==8,"comparison does not charge a temporary");
        }
        check(syntrel_big_transfer(ctx.get(),nullptr,0,&handle,1)==SYNTREL_OK,"comparison input released");
    }
}

void bounded_ranges() {
    auto ctx=context(9,32); // four 8-byte registers, no fifth temporary
    std::mt19937 random(133);
    for (unsigned n=0;n<1024;++n) {
        int a=int(random()%256)-128,b=int(random()%256)-128,s=int(random()%512)-256;
        uint8_t ab=static_cast<uint8_t>(a),bb=static_cast<uint8_t>(b);
        uint16_t sb=static_cast<uint16_t>(s)&511u;
        uint8_t step[]={static_cast<uint8_t>(sb),static_cast<uint8_t>(sb>>8)};
        auto* av=syntrel_big_from_bits(ctx.get(),8,1,&ab);
        auto* bv=syntrel_big_from_bits(ctx.get(),8,1,&bb);
        auto* sv=syntrel_big_from_bits(ctx.get(),9,1,step);
        check(av && bv && sv,"range inputs");
        int expected=s<0?(a<=b?b:std::max(b,a+s)):(a>=b?b:std::min(b,a+s));
        uint8_t output=0x55;
        auto status=syntrel_big_range_advance_fixed(sv,8,1,&ab,&bb,&output);
        check(status==(s?SYNTREL_OK:SYNTREL_RANGE_STEP),"mixed range status");
        check(output==(s?static_cast<uint8_t>(expected):uint8_t(0x55)),"mixed range exact output and failure atomicity");
        check(syntrel_big_live(ctx.get())==24,"fixed result does not charge temporary BigInt");
        for (bool dynamic:{false,true}) {
            auto* result=syntrel_big_range_advance(ctx.get(),av,bv,dynamic?sv:nullptr,9,1,step);
            if (!s) {
                check(!result && syntrel_big_status(ctx.get())==SYNTREL_RANGE_STEP,"dynamic zero stride rejected");
                continue;
            }
            check(result!=nullptr && syntrel_big_live(ctx.get())==32,"clamped result fits actual bit/live budget");
            syntrel_big_write_fixed(result,8,&output);
            check(output==static_cast<uint8_t>(expected),"dynamic range exact output");
            check(syntrel_big_transfer(ctx.get(),nullptr,0,&result,1)==SYNTREL_OK,"range result released");
        }
        // A short signed range always ends within 255 single steps.
        for (uint64_t count:{uint64_t(2),uint64_t(7),UINT64_MAX}) {
            int target=a;
            for (uint64_t i=0;i<count && target!=b && s;++i)
                target=s<0?std::max(b,target+s):std::min(b,target+s);
            output=0x55;
            status=syntrel_big_range_advance_fixed_by(sv,8,1,&ab,&bb,&output,count);
            check(status==(s?SYNTREL_OK:SYNTREL_RANGE_STEP),"multi-step mixed range status");
            check(output==(s?static_cast<uint8_t>(target):uint8_t(0x55)),"multi-step mixed range result");
            auto* result=syntrel_big_range_advance_by(ctx.get(),av,bv,sv,0,0,nullptr,count);
            if (!s) {
                check(!result && syntrel_big_status(ctx.get())==SYNTREL_RANGE_STEP,"multi-step zero stride");
                continue;
            }
            check(result && syntrel_big_live(ctx.get())==32,"wide delta within register budget");
            syntrel_big_write_fixed(result,8,&output);
            check(output==static_cast<uint8_t>(target),"multi-step exact output");
            check(syntrel_big_transfer(ctx.get(),nullptr,0,&result,1)==SYNTREL_OK,"multi-step result released");
        }
        syntrel_big* all[]={av,bv,sv};
        check(syntrel_big_transfer(ctx.get(),nullptr,0,all,3)==SYNTREL_OK &&
            syntrel_big_live(ctx.get())==0,"range context reuse bounded");
    }
}

}
int main() {
    try {
        ownership(); fixed_imports(); recycled_storage(); paired_storage(); wide_values(); encoding_and_limits(); limb_boundaries(); constant_comparisons(); bounded_ranges();
        std::cout<<"BigInt runtime ownership: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
