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
using Context=std::unique_ptr<new_lang_big_context,decltype(&new_lang_big_context_destroy)>;
Context context(uint32_t bits,uint64_t live) {
    return {new_lang_big_context_create(bits,live),new_lang_big_context_destroy};
}
std::vector<uint8_t> encode(new_lang_big* value) {
    std::vector<uint8_t> bytes(1024,0xab);
    check(new_lang_big_encode(value,bytes.data(),bytes.size())==NEW_LANG_OK,"encode");
    uint32_t bits=0;
    for (unsigned i=0;i<4;++i) bits|=static_cast<uint32_t>(bytes[i])<<(i*8);
    bytes.resize(4+(bits+7)/8);
    return bytes;
}
void ownership() {
    auto ctx=context(1024,24);
    uint8_t two=2,three=3;
    auto* a=new_lang_big_from_bits(ctx.get(),3,0,&two);
    auto* b=new_lang_big_from_bits(ctx.get(),3,0,&three);
    check(a && b && new_lang_big_live(ctx.get())==16,"two initial references");
    new_lang_big* acquire[]={a,a};
    new_lang_big* release[]={a,b};
    check(new_lang_big_transfer(ctx.get(),acquire,2,release,2)==NEW_LANG_OK,"aliased simultaneous transfer");
    check(new_lang_big_live(ctx.get())==16,"logical duplicate slots");
    check(encode(a)==std::vector<uint8_t>({3,0,0,0,2}),"alias remains live");
    new_lang_big* too_many[]={a,a};
    check(new_lang_big_transfer(ctx.get(),too_many,2,nullptr,0)==NEW_LANG_BIGINT_MEMORY,"transfer over budget rejected");
    check(new_lang_big_live(ctx.get())==16,"failed transfer atomic");
    auto* sum=new_lang_big_binary(ctx.get(),NEW_LANG_BIG_ADD,a,a);
    check(sum && new_lang_big_peak(ctx.get())==24,"third slot");
    check(encode(sum)==std::vector<uint8_t>({4,0,0,0,4}),"sum");
    new_lang_big* outgoing[]={a,a,sum};
    check(new_lang_big_transfer(ctx.get(),nullptr,0,outgoing,3)==NEW_LANG_OK,"all slots released");
    check(new_lang_big_live(ctx.get())==0,"no live slots");
    new_lang_big* inactive[]={nullptr,nullptr,nullptr};
    check(new_lang_big_transfer(ctx.get(),inactive,3,inactive,3)==NEW_LANG_OK && new_lang_big_live(ctx.get())==0,"inactive sum slots have no charge");
    check(new_lang_big_payload(nullptr)==0,"inactive payload query has zero charge");
    auto* active=new_lang_big_from_bits(ctx.get(),3,0,&three);
    new_lang_big* mixed[]={nullptr,active,nullptr,active};
    check(new_lang_big_transfer(ctx.get(),mixed,4,&active,1)==NEW_LANG_OK && new_lang_big_live(ctx.get())==16,"mixed active alias transfer");
    check(new_lang_big_transfer(ctx.get(),inactive,3,mixed,4)==NEW_LANG_OK && new_lang_big_live(ctx.get())==0,"mixed active slots released exactly once per occurrence");
    // Reuse exactly the same context for many allocations: live payload
    // should not accumulate and old physical nodes must have been deleted.
    for (unsigned i=0;i<10000;++i) {
        auto* v=new_lang_big_from_bits(ctx.get(),3,0,&three);
        check(v!=nullptr,"repeated create");
        check(new_lang_big_transfer(ctx.get(),nullptr,0,&v,1)==NEW_LANG_OK,"repeated release");
    }
    check(new_lang_big_live(ctx.get())==0 && new_lang_big_peak(ctx.get())==24,"bounded repeated operations");
}
void wide_values() {
    auto ctx=context(lang::maximum_bigint_bits,16);
    uint8_t one=1;
    auto* a=new_lang_big_from_bits(ctx.get(),1,0,&one);
    check(a && !new_lang_big_shift(ctx.get(),1,a,lang::maximum_bigint_bits-2) &&
          new_lang_big_status(ctx.get())==NEW_LANG_BIGINT_MEMORY,"preflight large live charge");
    check(!new_lang_big_shift(ctx.get(),1,a,lang::maximum_bigint_bits-1) &&
          new_lang_big_status(ctx.get())==NEW_LANG_BIGINT_BITS,"width before live charge");
    check(new_lang_big_peak(ctx.get())==8,"failed shifts leave peak unchanged");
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
    auto* a=new_lang_big_from_bits(ctx.get(),8,1,minus128);
    auto* b=new_lang_big_from_bits(ctx.get(),1,0,one);
    check(encode(a)==std::vector<uint8_t>({8,0,0,0,128}),"negative endpoint encoding");
    check(encode(b)==std::vector<uint8_t>({2,0,0,0,1}),"unsigned one canonicalized");
    check(new_lang_big_unary(ctx.get(),NEW_LANG_BIG_NEG,a)==nullptr
          && new_lang_big_status(ctx.get())==NEW_LANG_BIGINT_BITS,"negation resource limit");
    auto* z=new_lang_big_from_bits(ctx.get(),1,0,zero);
    check(new_lang_big_binary(ctx.get(),NEW_LANG_BIG_DIV,a,z)==nullptr
          && new_lang_big_status(ctx.get())==NEW_LANG_DIVIDE_ZERO,"division zero");
    check(new_lang_big_shift(ctx.get(),1,b,1000)==nullptr
          && new_lang_big_status(ctx.get())==NEW_LANG_BIGINT_BITS,"large shift rejected before materialization");
    auto* shifted_zero=new_lang_big_shift(ctx.get(),1,z,UINT64_MAX);
    check(shifted_zero && encode(shifted_zero)==std::vector<uint8_t>({1,0,0,0,0}),"zero huge shift");
    std::vector<uint8_t> output(4,0x55),snapshot=output;
    check(new_lang_big_encode(a,output.data(),output.size())==NEW_LANG_OUTPUT_SIZE && output==snapshot,"output unchanged on failure");
    std::vector<uint8_t> malformed{2,0,0,0,0};
    uint64_t offset=0;
    check(!new_lang_big_decode(ctx.get(),malformed.data(),malformed.size(),&offset)
          && new_lang_big_status(ctx.get())==NEW_LANG_BAD_ARGUMENT && offset==0,"noncanonical encoded width");
    malformed={1,0,0,0,0xff};
    check(!new_lang_big_decode(ctx.get(),malformed.data(),malformed.size(),&offset)
          && offset==0,"nonzero encoded padding");
    std::vector<uint8_t> valid{8,0,0,0,128};
    auto* decoded=new_lang_big_decode(ctx.get(),valid.data(),valid.size(),&offset);
    check(decoded && offset==5 && new_lang_big_compare(decoded,a)==0,"decode offset and value");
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
        auto* a=new_lang_big_from_bits(ctx.get(),aw,1,ab.data());
        auto* b=new_lang_big_from_bits(ctx.get(),bw,1,bb.data());
        check(a && b,"random canonical input");
        for (auto op:{NEW_LANG_BIG_ADD,NEW_LANG_BIG_SUB,NEW_LANG_BIG_MUL,NEW_LANG_BIG_DIV,
                      NEW_LANG_BIG_MOD,NEW_LANG_BIG_AND,NEW_LANG_BIG_OR,NEW_LANG_BIG_XOR}) {
            auto* result=new_lang_big_binary(ctx.get(),op,a,b);
            if (!result) {
                check(new_lang_big_status(ctx.get())==NEW_LANG_DIVIDE_ZERO,"only zero division may fail");
                continue;
            }
            auto bytes=encode(result);
            uint64_t offset=0;
            auto* copy=new_lang_big_decode(ctx.get(),bytes.data(),bytes.size(),&offset);
            check(copy && offset==bytes.size() && new_lang_big_compare(copy,result)==0,"encoded canonical roundtrip");
            new_lang_big* release[]={copy,result};
            check(new_lang_big_transfer(ctx.get(),nullptr,0,release,2)==NEW_LANG_OK,"release roundtrip");
        }
        for (auto op:{NEW_LANG_BIG_NEG,NEW_LANG_BIG_NOT}) {
            auto* result=new_lang_big_unary(ctx.get(),op,a);
            check(result!=nullptr,"unary boundary allocation");
            check(new_lang_big_transfer(ctx.get(),nullptr,0,&result,1)==NEW_LANG_OK,"release unary");
        }
        for (int left:{0,1}) {
            auto* result=new_lang_big_shift(ctx.get(),left,a,random()%4096);
            check(result!=nullptr,"shift boundary allocation");
            check(new_lang_big_transfer(ctx.get(),nullptr,0,&result,1)==NEW_LANG_OK,"release shift");
        }
        new_lang_big* release[]={a,b};
        check(new_lang_big_transfer(ctx.get(),nullptr,0,release,2)==NEW_LANG_OK && new_lang_big_live(ctx.get())==0,
              "all random iteration values released");
    }
}

void constant_comparisons() {
    auto ctx=context(64,8); // exactly one live register, no room for a second value
    std::vector<int64_t> values{INT64_MIN,INT64_MIN+1,INT32_MIN,-65536,-257,-256,-255,-129,-128,-127,-2,-1,0,1,2,127,128,255,256,257,65536,INT32_MAX,INT64_MAX};
    for (auto a:values) {
        uint8_t bits[8];
        for (unsigned i=0;i<8;++i) bits[i]=static_cast<uint8_t>(static_cast<uint64_t>(a)>>(i*8));
        auto* handle=new_lang_big_from_bits(ctx.get(),64,1,bits);
        check(handle!=nullptr,"constant comparison input");
        for (auto b:values) {
            uint64_t mag=b<0?uint64_t(0)-static_cast<uint64_t>(b):static_cast<uint64_t>(b);
            std::vector<uint8_t> bytes;
            while (mag) { bytes.push_back(static_cast<uint8_t>(mag)); mag>>=8; }
            int expected=a==b?0:(a<b?-1:1);
            check(new_lang_big_compare_constant(handle,b<0,static_cast<uint32_t>(bytes.size()),bytes.data())==expected,"mathematical signed constant comparison");
            check(new_lang_big_live(ctx.get())==8 && new_lang_big_peak(ctx.get())==8,"comparison does not charge a temporary");
        }
        check(new_lang_big_transfer(ctx.get(),nullptr,0,&handle,1)==NEW_LANG_OK,"comparison input released");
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
        auto* av=new_lang_big_from_bits(ctx.get(),8,1,&ab);
        auto* bv=new_lang_big_from_bits(ctx.get(),8,1,&bb);
        auto* sv=new_lang_big_from_bits(ctx.get(),9,1,step);
        check(av && bv && sv,"range inputs");
        int expected=s<0?(a<=b?b:std::max(b,a+s)):(a>=b?b:std::min(b,a+s));
        uint8_t output=0x55;
        auto status=new_lang_big_range_advance_fixed(sv,8,1,&ab,&bb,&output);
        check(status==(s?NEW_LANG_OK:NEW_LANG_RANGE_STEP),"mixed range status");
        check(output==(s?static_cast<uint8_t>(expected):uint8_t(0x55)),"mixed range exact output and failure atomicity");
        check(new_lang_big_live(ctx.get())==24,"fixed result does not charge temporary BigInt");
        for (bool dynamic:{false,true}) {
            auto* result=new_lang_big_range_advance(ctx.get(),av,bv,dynamic?sv:nullptr,9,1,step);
            if (!s) {
                check(!result && new_lang_big_status(ctx.get())==NEW_LANG_RANGE_STEP,"dynamic zero stride rejected");
                continue;
            }
            check(result!=nullptr && new_lang_big_live(ctx.get())==32,"clamped result fits actual bit/live budget");
            new_lang_big_write_fixed(result,8,&output);
            check(output==static_cast<uint8_t>(expected),"dynamic range exact output");
            check(new_lang_big_transfer(ctx.get(),nullptr,0,&result,1)==NEW_LANG_OK,"range result released");
        }
        new_lang_big* all[]={av,bv,sv};
        check(new_lang_big_transfer(ctx.get(),nullptr,0,all,3)==NEW_LANG_OK &&
            new_lang_big_live(ctx.get())==0,"range context reuse bounded");
    }
}

}
int main() {
    try {
        ownership(); wide_values(); encoding_and_limits(); limb_boundaries(); constant_comparisons(); bounded_ranges();
        std::cout<<"BigInt runtime ownership: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
