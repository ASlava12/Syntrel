#include "task_memory.hpp"
#include "lang/bigint_runtime.h"
#include "lang/data_profile.hpp"
#include "lang/decimal.hpp"
#include "lang/execution_limits.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace {
using Word=uint32_t;
using Wide=uint64_t;
using Magnitude=std::vector<Word>;
using Words=std::span<const Word>;
struct NumberView {
    bool neg;
    Words mag;
};
using lang::maximum_bigint_bits;
struct Number {
    bool neg{};
    Magnitude mag;
};
void trim(Magnitude& m) { while (!m.empty() && m.back()==0) m.pop_back(); }
void normalize(Number& n) { trim(n.mag); if (n.mag.empty()) n.neg=false; }
uint32_t magnitude_bits(Words a) {
    if (a.empty()) return 0;
    return static_cast<uint32_t>((a.size()-1)*32+std::bit_width(a.back()));
}
bool power_of_two(Words a) {
    unsigned found=0;
    for (Word w:a) {
        if (!w) continue;
        if (found || !std::has_single_bit(w)) return false;
        found=1;
    }
    return found!=0;
}
uint32_t signed_bits(const Number& n) {
    auto bits=magnitude_bits(n.mag);
    if (!bits) return 1;
    return bits+static_cast<uint32_t>(!n.neg || !power_of_two(n.mag));
}
uint64_t payload(uint32_t bits) { return ((static_cast<uint64_t>(bits)+63)/64)*8; }
int compare_mag(Words a,Words b) {
    if (a.size()!=b.size()) return a.size()<b.size()?-1:1;
    for (std::size_t i=a.size();i>0;--i)
        if (a[i-1]!=b[i-1]) return a[i-1]<b[i-1]?-1:1;
    return 0;
}
Magnitude add_mag(Words a,Words b,Magnitude out) {
    out.resize(std::max(a.size(),b.size()));
    Wide carry=0;
    for (std::size_t i=0;i<out.size();++i) {
        Wide sum=carry+(i<a.size()?a[i]:0u)+(i<b.size()?b[i]:0u);
        out[i]=static_cast<Word>(sum);
        carry=sum>>32;
    }
    if (carry) out.push_back(static_cast<Word>(carry));
    return out;
}
// Preconditions: a >= b, nonnegative magnitudes.
void sub_in_place(Magnitude& a,Words b) {
    Wide borrow=0;
    for (std::size_t i=0;i<a.size();++i) {
        Wide sub=borrow+(i<b.size()?b[i]:0u);
        Wide x=a[i];
        a[i]=static_cast<Word>(x-sub);
        borrow=x<sub;
    }
    trim(a);
}
Magnitude sub_mag(Words a,Words b,Magnitude out={}) {
    out.assign(a.begin(),a.end());
    sub_in_place(out,b);
    return out;
}
void increment(Magnitude& a) {
    for (auto& w:a) { ++w; if (w) return; }
    a.push_back(1);
}
// The caller has checked that the canonical magnitude has at most two limbs.
Wide as_word(Words m) {
    return (m.empty()?0:static_cast<Wide>(m[0]))|(m.size()==2?static_cast<Wide>(m[1])<<32:0);
}
Number word_result(bool negative,Wide low,Magnitude out,Wide high=0) {
    if (!high && !low) return {};
    out.resize(high?(high>>32?4:3):(low>>32?2:1));
    out[0]=static_cast<Word>(low);
    if (out.size()>1) out[1]=static_cast<Word>(low>>32);
    if (high) {
        out[2]=static_cast<Word>(high);
        if (out.size()==4) out[3]=static_cast<Word>(high>>32);
    }
    return {negative,std::move(out)};
}
Number add_words(const Number& a,bool negative,Words b,Magnitude scratch={}) {
    if (a.neg==negative) return {a.neg,add_mag(a.mag,b,std::move(scratch))};
    auto order=compare_mag(a.mag,b);
    if (!order) return {};
    return order>0?Number{a.neg,sub_mag(a.mag,b,std::move(scratch))}:
                   Number{negative,sub_mag(b,a.mag,std::move(scratch))};
}
Number add(const Number& a,const Number& b,bool subtract=false,Magnitude scratch={}) {
    return add_words(a,(b.neg!=subtract) && !b.mag.empty(),b.mag,std::move(scratch));
}
int compare_number(const Number& a,const Number& b) {
    if (a.neg!=b.neg) return a.neg?-1:1;
    int order=compare_mag(a.mag,b.mag);
    return a.neg?-order:order;
}
Magnitude left_mag(Words a,uint32_t n) {
    if (a.empty()) return {};
    auto whole=n/32, bits=n%32;
    Magnitude out(a.size()+whole+(bits?1:0),0);
    Wide carry=0;
    for (std::size_t i=0;i<a.size();++i) {
        Wide part=(static_cast<Wide>(a[i])<<bits)|carry;
        out[i+whole]=static_cast<Word>(part);
        carry=part>>32;
    }
    if (bits) out[a.size()+whole]=static_cast<Word>(carry);
    trim(out); return out;
}
Magnitude multiply_mag(Words a,Words b) {
    if (a.empty() || b.empty()) return {};
    // Powers of two occur repeatedly during exponentiation by squaring.
    if (power_of_two(a)) return left_mag(b,magnitude_bits(a)-1);
    if (power_of_two(b)) return left_mag(a,magnitude_bits(b)-1);
    Magnitude out(a.size()+b.size(),0);
    for (std::size_t i=0;i<a.size();++i) {
        Wide carry=0;
        for (std::size_t j=0;j<b.size();++j) {
            Wide sum=static_cast<Wide>(a[i])*b[j]+out[i+j]+carry;
            out[i+j]=static_cast<Word>(sum);
            carry=sum>>32;
        }
        out[i+b.size()]=static_cast<Word>(carry);
    }
    trim(out);
    return out;
}
Number range_advance(const Number& current,const Number& stop,const Number& step,uint64_t count) {
    // Check remaining mathematical distance before adding, avoiding even
    // an out-of-domain temporary candidate on the terminating step.
    auto order=compare_number(current,stop);
    if (step.neg?order<=0:order>=0) return stop;
    auto distance=step.neg?add(current,stop,true):add(stop,current,true);
    if (!count) return current;
    if (count!=1) {
        Magnitude factor{static_cast<Word>(count),static_cast<Word>(count>>32)};
        trim(factor);
        Number delta{step.neg,multiply_mag(step.mag,factor)};
        if (compare_mag(delta.mag,distance.mag)>=0) return stop;
        return add(current,delta);
    }
    if (compare_mag(step.mag,distance.mag)>=0) return stop;
    return add(current,step);
}
// The running remainder fits the divisor. A partial adds one 32-bit limb.
template<class Partial,bool Pair>
Number divide_word(const Number& a,NumberView b,bool modulo,Magnitude out,Number* residue) {
    auto divisor=as_word(b.mag);
    bool negative=a.neg!=b.neg;
    Wide r=0;
    auto digits=a.mag.size();
    if (b.mag.size()==2) r=a.mag[--digits];
    if (!modulo) out.resize(digits);
    for (auto i=digits;i>0;--i) {
        auto partial=(static_cast<Partial>(r)<<32)|a.mag[i-1];
        if (!modulo) out[i-1]=static_cast<Word>(partial/divisor);
        r=static_cast<Wide>(partial%divisor);
    }
    if (modulo) return word_result(b.neg,negative && r?divisor-r:r,std::move(out));
    if constexpr (Pair) *residue=word_result(b.neg,negative && r?divisor-r:r,std::move(residue->mag));
    if (negative && r) increment(out);
    return {negative,std::move(out)};
}

// One quotient digit of normalized long division (Knuth's Algorithm D).
// u contains the current n+1 digit window, with u[n] <= v[n-1].
Word divide_digit(std::span<Word> u,Words v) {
    constexpr Wide base=Wide{1}<<32;
    auto n=v.size();
    Wide top=(static_cast<Wide>(u[n])<<32)|u[n-1];
    Wide digit=std::min(top/v[n-1],base-1);
    Wide rem=top-digit*v[n-1];
    while (rem<base && digit*v[n-2]>(rem<<32)+u[n-2]) {
        --digit;
        rem+=v[n-1];
    }
    Wide borrow=0;
    for (std::size_t k=0;k<n;++k) {
        Wide product=digit*v[k]+borrow;
        Word low=static_cast<Word>(product);
        borrow=(product>>32)+(u[k]<low);
        u[k]-=low;
    }
    // The top-three-digit estimate can still be one too high. Restore
    // the low n digits. The high digit is discarded with this window.
    if (u[n]<borrow) {
        --digit;
        Wide carry=0;
        for (std::size_t k=0;k<n;++k) {
            Wide sum=carry+u[k]+v[k];
            u[k]=static_cast<Word>(sum);
            carry=sum>>32;
        }
    }
    return static_cast<Word>(digit);
}

// Pair mode returns the quotient and writes the remainder to residue.
template<bool Pair=false>
Number divide(const Number& a,NumberView b,bool modulo,Magnitude out,Number* residue=nullptr) {
    bool negative=a.neg!=b.neg;
    if (compare_mag(a.mag,b.mag)<0) {
        if (a.mag.empty()) return {};
        if constexpr (Pair) *residue=negative?Number{b.neg,sub_mag(b.mag,a.mag)}:a;
        if (!modulo) return negative?word_result(true,1,std::move(out)):Number{};
        if (negative) return {b.neg,sub_mag(b.mag,a.mag,std::move(out))};
        return a;
    }
    if (b.mag.size()==1) return divide_word<Wide,Pair>(a,b,modulo,std::move(out),residue);
    // clang-cl exposes 128-bit integers but the MSVC runtime lacks
    // the division helpers. Use the existing multi-limb path on that ABI.
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
    if (b.mag.size()==2) return divide_word<__uint128_t,Pair>(a,b,modulo,std::move(out),residue);
#endif
    // Shift both operands so the most significant divisor bit is set.
    auto shift=std::countl_zero(b.mag.back());
    Magnitude normalized,u;
    Words v=b.mag;
    if (shift) {
        normalized=left_mag(b.mag,shift);
        v=normalized;
        u=left_mag(a.mag,shift);
        u.resize(a.mag.size()+1);
    } else {
        u.resize(a.mag.size()+1);
        std::copy(a.mag.begin(),a.mag.end(),u.begin());
    }
    auto n=v.size(),digits=u.size()-n;
    if (!modulo) out.resize(digits);
    for (auto j=digits;j>0;--j) {
        auto digit=divide_digit(std::span<Word>(u).subspan(j-1,n+1),v);
        if (!modulo) out[j-1]=digit;
    }
    u.resize(n);
    trim(u);
    if (!modulo) {
        if (negative && !u.empty()) increment(out);
        if constexpr (!Pair) return {negative,std::move(out)};
    }
    if (shift) {
        Word carry=0;
        for (auto i=u.size();i>0;--i) {
            auto word=u[i-1];
            u[i-1]=(word>>shift)|carry;
            carry=word<<(32-shift);
        }
        trim(u);
    }
    if constexpr (Pair) {
        *residue={b.neg,negative && !u.empty()?sub_mag(b.mag,u,std::move(residue->mag)):std::move(u)};
        return {negative,std::move(out)};
    }
    if (negative && !u.empty()) return {b.neg,sub_mag(b.mag,u,std::move(out))};
    return {b.neg,std::move(u)};
}
Number right(const Number& a,uint64_t n) {
    if (a.mag.empty()) return {};
    if (n>=magnitude_bits(a.mag)) return a.neg?Number{true,{1}}:Number{};
    auto whole=static_cast<std::size_t>(n/32);
    auto bits=static_cast<unsigned>(n%32);
    bool lost=false;
    for (std::size_t i=0;i<whole;++i) lost|=a.mag[i]!=0;
    if (bits) lost|=(a.mag[whole]&((Word(1)<<bits)-1))!=0;
    Magnitude out(a.mag.size()-whole,0);
    for (std::size_t i=whole;i<a.mag.size();++i) {
        out[i-whole]=a.mag[i]>>bits;
        if (bits && i+1<a.mag.size()) out[i-whole]|=a.mag[i+1]<<(32-bits);
    }
    trim(out);
    if (a.neg && lost) increment(out);
    Number result{a.neg,std::move(out)}; normalize(result); return result;
}
void mask_width(Magnitude& m,uint32_t width) {
    if (width%32 && !m.empty()) m.back()&=(Word(1)<<(width%32))-1;
}
void twos_negate(Magnitude& m,uint32_t width) {
    Word carry=1;
    for (auto& w:m) {
        Wide v=static_cast<Wide>(~w)+carry;
        w=static_cast<Word>(v); carry=static_cast<Word>(v>>32);
    }
    mask_width(m,width);
}
Magnitude twos(const Number& a,uint32_t width) {
    Magnitude out((static_cast<uint64_t>(width)+31)/32,0);
    std::copy(a.mag.begin(),a.mag.end(),out.begin());
    if (a.neg) twos_negate(out,width);
    return out;
}
Number from_twos(Magnitude m,uint32_t width,bool sign) {
    bool neg=sign && ((m[(width-1)/32]>>((width-1)%32))&1u);
    if (neg) twos_negate(m,width);
    Number n{neg,std::move(m)}; normalize(n); return n;
}
Number bitwise(const Number& a,const Number* b,int32_t op) {
    uint32_t width=b?std::max(signed_bits(a),signed_bits(*b)):signed_bits(a);
    auto out=twos(a,width);
    if (b) {
        auto other=twos(*b,width);
        for (std::size_t i=0;i<out.size();++i) {
            if (op==SYNTREL_BIG_AND) out[i]&=other[i];
            else if (op==SYNTREL_BIG_OR) out[i]|=other[i];
            else out[i]^=other[i];
        }
    } else for (auto& w:out) w=~w;
    mask_width(out,width);
    return from_twos(std::move(out),width,true);
}
// Callers validate width and zero padding before reading the little-endian input.
Number from_bytes(uint32_t width,bool sign,const uint8_t* bytes,Magnitude scratch={}) {
    auto size=(static_cast<uint64_t>(width)+7)/8;
    if (width<=64) {
        Wide raw=0;
        if (width==64 && std::endian::native==std::endian::little)
            std::memcpy(&raw,bytes,sizeof(raw));
        else
            for (std::size_t i=0;i<size;++i) raw|=static_cast<Wide>(bytes[i])<<(8*i);
        const bool negative=sign && (raw>>(width-1));
        if (negative) raw=(-raw)&(UINT64_MAX>>(64-width));
        return word_result(negative,raw,std::move(scratch));
    }
    scratch.assign((static_cast<uint64_t>(width)+31)/32,0);
    for (std::size_t i=0;i<size;++i) scratch[i/4]|=static_cast<Word>(bytes[i])<<((i%4)*8);
    return from_twos(std::move(scratch),width,sign);
}
bool valid_padding(uint32_t width,const uint8_t* bytes) {
    return width%8==0 || bytes[(width-1)/8]<(1u<<(width%8));
}
bool bit(const uint8_t* bytes,uint32_t i) { return ((bytes[i/8]>>(i%8))&1u)!=0; }
uint64_t limited(const Magnitude& m) {
    return m.size()>2?std::numeric_limits<uint64_t>::max():as_word(m);
}
}
struct syntrel_big {
    Number number;
    uint32_t bits;
    uint64_t refs{1};
    syntrel_big* prev{};
    syntrel_big* next{};
};
struct syntrel_big_context {
    uint32_t bits;
    syntrel_payload_account account;
    syntrel_payload_domain domain{};
    int32_t status{SYNTREL_OK};
    uint64_t rejected{},charged{};
    syntrel_big* head{};
    // Detached from the live list, so task publication never adopts this storage.
    static constexpr std::size_t spare_words=8;
    std::unique_ptr<syntrel_big> spare{},second_spare{};
    // Delay allocating the second small result until after the next step check.
    struct PendingWord { bool negative; Wide magnitude; };
    std::variant<std::monostate,PendingWord,Number> pending_division{};
    Magnitude scratch() {
        return spare?std::move(spare->number.mag):Magnitude{};
    }
    Magnitude second_scratch() {
        return second_spare?std::move(second_spare->number.mag):Magnitude{};
    }
};
namespace {
syntrel_big* fail(syntrel_big_context* ctx,int32_t status) {
    ctx->rejected=0;
    ctx->status=status;
    return nullptr;
}
syntrel_big* deny_live(syntrel_big_context* ctx,uint64_t requested,uint64_t charged) {
    ctx->rejected=requested;
    ctx->charged=charged;
    ctx->status=SYNTREL_BIGINT_MEMORY;
    return nullptr;
}
void unlink(syntrel_big_context* ctx,syntrel_big* value) {
    if (value->prev) value->prev->next=value->next;
    else ctx->head=value->next;
    if (value->next) value->next->prev=value->prev;
    // Keep room for both divmod results, only after the last alias is gone.
    if (!value->refs && value->number.mag.capacity()<=syntrel_big_context::spare_words) {
        value->prev=value->next=nullptr;
        value->number.mag.clear();
        if (!ctx->spare) { ctx->spare.reset(value); return; }
        if (!ctx->second_spare) { ctx->second_spare.reset(value); return; }
    }
    delete value;
}
syntrel_big* make(syntrel_big_context* ctx,Number result) {
    normalize(result);
    auto width=signed_bits(result);
    if (width>ctx->bits) return fail(ctx,SYNTREL_BIGINT_BITS);
    auto bytes=payload(width);
    if (bytes>ctx->account.limit-ctx->account.live) return deny_live(ctx,bytes,ctx->account.live);
    // A cancellation/bitwise operation must not retain the capacity of a
    // much wider intermediate under a tiny logical charge.
    if (result.mag.capacity()>2*result.mag.size()) {
        Magnitude exact(result.mag.begin(),result.mag.end());
        result.mag.swap(exact);
    }
    auto* value=ctx->spare?ctx->spare.release():new syntrel_big;
    *value=syntrel_big{std::move(result),width,1,nullptr,ctx->head};
    if (ctx->head) ctx->head->prev=value;
    ctx->head=value;
    ctx->account.live+=bytes;
    ctx->account.peak=std::max(ctx->account.peak,ctx->account.live);
    ctx->status=SYNTREL_OK;
    return value;
}
std::pair<Wide,Wide> floor_words(Wide dividend,Wide divisor,bool negative) {
    auto q=dividend/divisor,r=dividend%divisor;
    // A nonzero remainder guarantees room for q+1.
    if (negative && r) { ++q; r=divisor-r; }
    return {q,r};
}
syntrel_big* division_pair(syntrel_big_context* ctx,const Number& x,NumberView y,bool modulo_first) {
    if (y.mag.empty()) return fail(ctx,SYNTREL_DIVIDE_ZERO);
    if (x.mag.size()<=2 && y.mag.size()<=2) {
        bool negative=x.neg!=y.neg;
        auto [q,r]=floor_words(as_word(x.mag),as_word(y.mag),negative);
        // A zero needs no limbs. Save the allocated buffer for its partner.
        if (ctx->spare && ctx->second_spare && (!q || !r)) {
            bool first_zero=(modulo_first?r:q)==0;
            auto first=ctx->spare->number.mag.capacity(),second=ctx->second_spare->number.mag.capacity();
            if (first_zero?first>second:first<second) ctx->spare.swap(ctx->second_spare);
        }
        auto* value=make(ctx,word_result(modulo_first?y.neg:negative,modulo_first?r:q,ctx->scratch()));
        if (value) ctx->pending_division=syntrel_big_context::PendingWord{modulo_first?negative:y.neg,modulo_first?q:r};
        return value;
    }
    Number second;
    auto quotient=ctx->scratch();
    if (y.mag.size()<=2) {
        second.mag=ctx->second_scratch();
        // Release order need not match result order. Only the quotient
        // can need more than two limbs for a word divisor.
        if (second.mag.capacity()>quotient.capacity()) second.mag.swap(quotient);
    } else if (x.neg!=y.neg && y.mag.size()<=syntrel_big_context::spare_words) {
        // A wide quotient may not fit the cache. Use the available buffer
        // for the corrected remainder instead of growing it on every step.
        if (x.mag.size()>=y.mag.size()+syntrel_big_context::spare_words) second.mag.swap(quotient);
        else second.mag=ctx->second_scratch();
    }
    auto first=divide<true>(x,y,false,std::move(quotient),&second);
    if (modulo_first) std::swap(first,second);
    auto* value=make(ctx,std::move(first));
    if (value) ctx->pending_division=std::move(second);
    return value;
}
// Dynamic handles and compiler constants share the same arithmetic and limits.
template<class Right>
syntrel_big* product_or_division(syntrel_big_context* ctx,int32_t op,const syntrel_big* a,
                                  const Right& y,uint32_t bits) {
    const auto& x=a->number;
    switch (op) {
    case SYNTREL_BIG_MUL:
        if (!x.mag.empty() && !y.mag.empty() && static_cast<uint64_t>(a->bits)+bits>ctx->bits+3u)
            return fail(ctx,SYNTREL_BIGINT_BITS);
#if defined(__SIZEOF_INT128__)
        if (x.mag.size()<=2 && y.mag.size()<=2) {
            auto product=static_cast<__uint128_t>(as_word(x.mag))*as_word(y.mag);
            return make(ctx,word_result(x.neg!=y.neg,static_cast<Wide>(product),ctx->scratch(),product>>64));
        }
#else
        if (x.mag.size()<=1 && y.mag.size()<=1)
            return make(ctx,word_result(x.neg!=y.neg,as_word(x.mag)*as_word(y.mag),ctx->scratch()));
#endif
        return make(ctx,Number{x.neg!=y.neg,multiply_mag(x.mag,y.mag)});
    case SYNTREL_BIG_DIV_PAIR: case SYNTREL_BIG_MOD_PAIR:
        return division_pair(ctx,x,{y.neg,y.mag},op==SYNTREL_BIG_MOD_PAIR);
    case SYNTREL_BIG_DIV: case SYNTREL_BIG_MOD:
        if (y.mag.empty()) return fail(ctx,SYNTREL_DIVIDE_ZERO);
        if (x.mag.size()<=2 && y.mag.size()<=2) {
            bool negative=x.neg!=y.neg;
            auto [q,r]=floor_words(as_word(x.mag),as_word(y.mag),negative);
            return make(ctx,op==SYNTREL_BIG_MOD?word_result(y.neg,r,ctx->scratch()):
                                                word_result(negative,q,ctx->scratch()));
        }
        return make(ctx,divide(x,{y.neg,y.mag},op==SYNTREL_BIG_MOD,ctx->scratch()));
    default: return fail(ctx,SYNTREL_INTERNAL);
    }
}
template<class F> syntrel_big* guarded(syntrel_big_context* ctx,F&& fn) noexcept {
    try { return fn(); }
    catch (const std::bad_alloc&) { return fail(ctx,SYNTREL_BIGINT_MEMORY); }
    catch (const std::length_error&) { return fail(ctx,SYNTREL_BIGINT_MEMORY); }
    catch (...) { return fail(ctx,SYNTREL_INTERNAL); }
}
}
extern "C" {
syntrel_big_context* syntrel_big_context_create(uint32_t bit_limit,uint64_t live_limit) {
    if (bit_limit>maximum_bigint_bits) return nullptr;
    auto* ctx=new(std::nothrow) syntrel_big_context{bit_limit,{live_limit,0,0}};
    if (ctx) {
        static const syntrel_payload_ops ops{
            [](const void* v){return syntrel_big_payload(static_cast<const syntrel_big*>(v));},
            [](void* v){++static_cast<syntrel_big*>(v)->refs;},
            [](void* c,void* v){auto* p=static_cast<syntrel_big*>(v);if (--p->refs==0) unlink(static_cast<syntrel_big_context*>(c),p);}
        };
        ctx->domain={ctx,&ctx->account,&ops,bit_limit};
    }
    return ctx;
}
uint32_t syntrel_big_context_bits(const syntrel_big_context* ctx) { return ctx->bits; }
void syntrel_big_context_destroy(syntrel_big_context* ctx) {
    if (!ctx) return;
    while (ctx->head) unlink(ctx,ctx->head);
    delete ctx;
}
const syntrel_payload_domain* syntrel_big_domain(syntrel_big_context* ctx) {return &ctx->domain;}
int32_t syntrel_big_status(const syntrel_big_context* ctx) { return ctx->status; }
uint32_t syntrel_big_live_error(const syntrel_big_context* ctx,uint64_t* requested,uint64_t* charged,uint64_t* limit) {
    if (ctx->status!=SYNTREL_BIGINT_MEMORY || !ctx->rejected) return 0;
    *requested=ctx->rejected;
    *charged=ctx->charged;
    *limit=ctx->account.limit;
    return static_cast<uint32_t>(lang::detail::LiveCharge::BigInt);
}
uint64_t syntrel_big_live(const syntrel_big_context* ctx) { return ctx->account.live; }
uint64_t syntrel_big_peak(const syntrel_big_context* ctx) { return ctx->account.peak; }
uint64_t syntrel_big_payload(const syntrel_big* value) { return value?payload(value->bits):0; }
uint64_t syntrel_big_encoded_size(const syntrel_big* value) { return 4+(static_cast<uint64_t>(value->bits)+7)/8; }
syntrel_big* syntrel_big_from_bits(syntrel_big_context* ctx,uint32_t width,int32_t sign,const uint8_t* bytes) {
    return guarded(ctx,[&]()->syntrel_big* {
        if (!width || width>maximum_bigint_bits || !bytes || !valid_padding(width,bytes)) return fail(ctx,SYNTREL_BAD_ARGUMENT);
        return make(ctx,from_bytes(width,sign!=0,bytes,ctx->scratch()));
    });
}
syntrel_big* syntrel_big_decode(syntrel_big_context* ctx,const uint8_t* bytes,uint64_t size,uint64_t* offset) {
    return guarded(ctx,[&]()->syntrel_big* {
        if (!bytes || !offset || size>SIZE_MAX || *offset>size || size-*offset<4) return fail(ctx,SYNTREL_BAD_ARGUMENT);
        auto start=*offset;
        uint32_t width=0;
        for (unsigned i=0;i<4;++i) width|=static_cast<uint32_t>(bytes[start+i])<<(8*i);
        uint64_t count=(static_cast<uint64_t>(width)+7)/8;
        if (!width || count>size-start-4) return fail(ctx,SYNTREL_BAD_ARGUMENT);
        auto* data=bytes+start+4;
        if (!valid_padding(width,data) || (width>1 && bit(data,width-1)==bit(data,width-2))) return fail(ctx,SYNTREL_BAD_ARGUMENT);
        if (width>ctx->bits) return fail(ctx,SYNTREL_BIGINT_BITS);
        auto* value=make(ctx,from_bytes(width,true,data,ctx->scratch()));
        if (value) *offset=start+4+count;
        return value;
    });
}
int32_t syntrel_big_encode(const syntrel_big* value,uint8_t* bytes,uint64_t capacity) {
    auto count=(static_cast<uint64_t>(value->bits)+7)/8;
    if (!bytes || capacity<4+count) return SYNTREL_OUTPUT_SIZE;
    auto width=value->bits;
    for (unsigned i=0;i<4;++i) bytes[i]=static_cast<uint8_t>(width>>(8*i));
    syntrel_big_write_fixed(value,width,bytes+4);
    return SYNTREL_OK;
}
void syntrel_big_write_fixed(const syntrel_big* value,uint32_t width,uint8_t* bytes) {
    auto count=(static_cast<uint64_t>(width)+7)/8;
    const auto& n=value->number;
    if (width==64 && n.mag.size()<=2 && std::endian::native==std::endian::little) {
        Wide raw=as_word(n.mag);
        if (n.neg) raw=-raw;
        std::memcpy(bytes,&raw,sizeof(raw));
        return;
    }
    unsigned carry=1;
    for (uint64_t i=0;i<count;++i) {
        unsigned byte=i/4<n.mag.size()?static_cast<uint8_t>(n.mag[i/4]>>((i%4)*8)):0;
        if (n.neg) { auto v=(byte^255u)+carry; byte=v&255u; carry=v>>8; }
        if (i+1==count && width%8) byte&=(1u<<(width%8))-1;
        bytes[i]=static_cast<uint8_t>(byte);
    }
}

syntrel_big* syntrel_big_unary(syntrel_big_context* ctx,int32_t op,const syntrel_big* a) {
    return guarded(ctx,[&]()->syntrel_big* {
        if (op==SYNTREL_BIG_NEG) return make(ctx,Number{!a->number.neg,a->number.mag});
        if (op==SYNTREL_BIG_NOT) return make(ctx,bitwise(a->number,nullptr,op));
        return fail(ctx,SYNTREL_INTERNAL);
    });
}
syntrel_big* syntrel_big_add_constant(syntrel_big_context* ctx,const syntrel_big* a,int32_t negative,
                                      uint32_t count,const uint32_t* words) {
    return guarded(ctx,[&]{return make(ctx,add_words(a->number,negative!=0,{words,count},ctx->scratch()));});
}
syntrel_big* syntrel_big_product_or_division_constant(syntrel_big_context* ctx,int32_t op,const syntrel_big* a,
        int32_t negative,uint32_t bits,uint32_t count,const uint32_t* words) {
    return guarded(ctx,[&]{return product_or_division(ctx,op,a,NumberView{negative!=0,{words,count}},bits);});
}
syntrel_big* syntrel_big_division_finish(syntrel_big_context* ctx) {
    // Only the second instruction needs the extra slot. Keep ordinary
    // allocations on the same single-slot path as unpaired arithmetic.
    if (!ctx->spare) ctx->spare=std::move(ctx->second_spare);
    auto& pending=ctx->pending_division;
    if (auto* word=std::get_if<syntrel_big_context::PendingWord>(&pending)) {
        auto result=*word;
        pending=std::monostate{};
        return guarded(ctx,[&]{return make(ctx,word_result(result.negative,result.magnitude,ctx->scratch()));});
    }
    auto* number=std::get_if<Number>(&pending);
    if (!number) return fail(ctx,SYNTREL_INTERNAL);
    auto result=std::move(*number);
    pending=std::monostate{};
    return guarded(ctx,[&]{return make(ctx,std::move(result));});
}
syntrel_big* syntrel_big_binary(syntrel_big_context* ctx,int32_t op,const syntrel_big* a,const syntrel_big* b) {
    return guarded(ctx,[&]()->syntrel_big* {
        const auto& x=a->number; const auto& y=b->number;
        switch (op) {
        case SYNTREL_BIG_ADD: return make(ctx,add(x,y,false,ctx->scratch()));
        case SYNTREL_BIG_SUB: return make(ctx,add(x,y,true,ctx->scratch()));
        case SYNTREL_BIG_DIV_PAIR: case SYNTREL_BIG_MOD_PAIR:
        case SYNTREL_BIG_MUL: case SYNTREL_BIG_DIV: case SYNTREL_BIG_MOD:
            return product_or_division(ctx,op,a,y,b->bits);
        case SYNTREL_BIG_AND: case SYNTREL_BIG_OR: case SYNTREL_BIG_XOR:
            return make(ctx,bitwise(x,&y,op));
        default: return fail(ctx,SYNTREL_INTERNAL);
        }
    });
}
syntrel_big* syntrel_big_shift(syntrel_big_context* ctx,int32_t left,const syntrel_big* a,uint64_t count) {
    return guarded(ctx,[&]()->syntrel_big* {
        if (!left) return make(ctx,right(a->number,count));
        if (a->number.mag.empty()) return make(ctx,{});
        if (a->bits>ctx->bits || count>ctx->bits-a->bits) return fail(ctx,SYNTREL_BIGINT_BITS);
        // The signed width grows by exactly count bits for nonzero input.
        auto bytes=payload(a->bits+static_cast<uint32_t>(count));
        if (bytes>ctx->account.limit-ctx->account.live) return deny_live(ctx,bytes,ctx->account.live);
        return make(ctx,Number{a->number.neg,left_mag(a->number.mag,static_cast<uint32_t>(count))});
    });
}
syntrel_big* syntrel_big_range_advance(syntrel_big_context* ctx,const syntrel_big* current,
    const syntrel_big* stop,const syntrel_big* step,uint32_t step_width,int32_t step_signed,const uint8_t* fixed_step) {
    return syntrel_big_range_advance_by(ctx,current,stop,step,step_width,step_signed,fixed_step,1);
}
int32_t syntrel_big_range_advance_fixed(const syntrel_big* step,uint32_t width,int32_t sign,
    const uint8_t* current,const uint8_t* stop,uint8_t* output) {
    return syntrel_big_range_advance_fixed_by(step,width,sign,current,stop,output,1);
}
syntrel_big* syntrel_big_range_advance_by(syntrel_big_context* ctx,const syntrel_big* current,
    const syntrel_big* stop,const syntrel_big* step,uint32_t step_width,int32_t step_signed,const uint8_t* fixed_step,uint64_t count) {
    return guarded(ctx,[&]()->syntrel_big* {
        if (!current || !stop || (!step && (!step_width || step_width>maximum_bigint_bits || !fixed_step ||
            !valid_padding(step_width,fixed_step)))) return fail(ctx,SYNTREL_BAD_ARGUMENT);
        Number converted;
        if (!step) converted=from_bytes(step_width,step_signed!=0,fixed_step);
        const auto& stride=step?step->number:converted;
        if (stride.mag.empty()) return fail(ctx,SYNTREL_RANGE_STEP);
        return make(ctx,range_advance(current->number,stop->number,stride,count));
    });
}
int32_t syntrel_big_range_advance_fixed_by(const syntrel_big* step,uint32_t width,int32_t sign,
    const uint8_t* current,const uint8_t* stop,uint8_t* output,uint64_t count) {
    if (!step || !width || width>maximum_bigint_bits || !current || !stop || !output ||
        !valid_padding(width,current) || !valid_padding(width,stop)) return SYNTREL_BAD_ARGUMENT;
    if (step->number.mag.empty()) return SYNTREL_RANGE_STEP;
    try {
        auto n=range_advance(from_bytes(width,sign!=0,current),from_bytes(width,sign!=0,stop),step->number,count);
        auto bits=signed_bits(n);
        syntrel_big value{std::move(n),bits};
        syntrel_big_write_fixed(&value,width,output);return SYNTREL_OK;
    } catch (const std::bad_alloc&) {return SYNTREL_BIGINT_MEMORY;}
      catch (const std::length_error&) {return SYNTREL_BIGINT_MEMORY;}
      catch (...) {return SYNTREL_INTERNAL;}
}
int32_t syntrel_big_compare(const syntrel_big* a,const syntrel_big* b) {
    if (a->number.neg!=b->number.neg) return a->number.neg?-1:1;
    int order=compare_mag(a->number.mag,b->number.mag);
    return a->number.neg?-order:order;
}
int32_t syntrel_big_compare_constant(const syntrel_big* a,int32_t negative,uint32_t size,const uint8_t* magnitude) {
    const auto& n=a->number;
    bool neg=negative!=0;
    if (n.neg!=neg) return n.neg?-1:1;
    auto bytes=(magnitude_bits(n.mag)+7u)/8u;
    int order=0;
    if (bytes!=size) order=bytes<size?-1:1;
    else for (uint32_t i=bytes;i>0;--i) {
        auto b=i-1;
        auto x=static_cast<uint8_t>(n.mag[b/4]>>((b%4)*8));
        if (x!=magnitude[b]) { order=x<magnitude[b]?-1:1; break; }
    }
    return neg?-order:order;
}
syntrel_blob* syntrel_big_to_decimal(const syntrel_big* value,syntrel_blob_context* blob,
                                      syntrel_make_text_fn make_text,int32_t* status) {
    try {
        auto text=lang::decimal::magnitude(value->number.mag,value->number.neg);
        *status=SYNTREL_OK;
        return make_text(blob,reinterpret_cast<const uint8_t*>(text.data()),text.size(),1);
    } catch (const std::bad_alloc&) {
        *status=SYNTREL_BLOB_MEMORY;
        return nullptr;
    }
}
int32_t syntrel_big_negative(const syntrel_big* a) { return a->number.neg?1:0; }
uint64_t syntrel_big_count(const syntrel_big* a) { return limited(a->number.mag); }
int32_t syntrel_big_transfer(syntrel_big_context* ctx,syntrel_big* const* acquire,uint64_t n,
                              syntrel_big* const* release,uint64_t m) {
    uint64_t post=ctx->account.live;
    for (uint64_t i=0;i<m;++i) {
        if (!release[i]) continue; // inactive leaf of a compiler-owned tagged value
        auto bytes=payload(release[i]->bits);
        if (bytes>post) { ctx->status=SYNTREL_INTERNAL; return ctx->status; }
        post-=bytes;
    }
    for (uint64_t i=0;i<n;++i) {
        if (!acquire[i]) continue;
        auto bytes=payload(acquire[i]->bits);
        if (bytes>ctx->account.limit-post) { deny_live(ctx,bytes,post); return ctx->status; }
        post+=bytes;
    }
    for (uint64_t i=0;i<n;++i) if (acquire[i]) ++acquire[i]->refs;
    for (uint64_t i=0;i<m;++i) if (release[i] && --release[i]->refs==0) unlink(ctx,release[i]);
    ctx->account.live=post;
    ctx->account.peak=std::max(ctx->account.peak,post);
    ctx->status=SYNTREL_OK;
    return ctx->status;
}
}

extern "C" const void* syntrel_big_task_ops() {
    using namespace lang::tasks;
    static const Domain ops{
        [](void* p,Memory& m,unsigned i,unsigned n)->void* {
            auto* parent=static_cast<syntrel_big_context*>(p);
            auto* c=syntrel_big_context_create(parent->bits,credit(parent->account,i,n));
            if (c) m.leaves[0]=&c->domain;
            if (c) {m.parents[0]=&parent->account;m.accounts[0]=&c->account;}
            return c;
        },
        [](void* ctx,Memory& m,const void* input)->void* {
            auto* c=static_cast<syntrel_big_context*>(ctx);
            auto* source=static_cast<const syntrel_big*>(input);
            auto* v=guarded(c,[&]{return make(c,source->number);});
            if (!v) m.status=c->status;
            return v;
        },
        [](void* ctx,void* value) {
            auto* v=static_cast<syntrel_big*>(value);
            syntrel_big_transfer(static_cast<syntrel_big_context*>(ctx),nullptr,0,&v,1);
        },
        [](void* p,void* ctx,bool publish,bool) {
            auto* c=static_cast<syntrel_big_context*>(ctx);
            if (publish) adopt(static_cast<syntrel_big_context*>(p),c,&syntrel_big::prev);
            syntrel_big_context_destroy(c);
        }
    };
    return &ops;
}
