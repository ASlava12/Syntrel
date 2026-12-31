#include "lang/numeric.hpp"
#include "lang/call_trace.hpp"
#include "lang/decimal.hpp"
#include "lang/float_runtime.h"
#include "lang/float_spelling.hpp"
#include <algorithm>
#include <bit>
#include <llvm/ADT/ArrayRef.h>
#include <limits>
#include <llvm/ADT/StringRef.h>

#include <llvm/Support/Error.h>

namespace lang::numeric {
namespace {
const llvm::fltSemantics& semantics(Type type) {
    return type.bits==32?llvm::APFloat::IEEEsingle():llvm::APFloat::IEEEdouble();
}
constexpr auto nearest=llvm::APFloat::rmNearestTiesToEven;

Value float_result(Type type,llvm::APFloat value) {
    if (value.isNaN()) value=llvm::APFloat::getQNaN(semantics(type));
    return Value::floating(type,value.bitcastToAPInt());
}
}
llvm::APFloat as_float(const Value& value) {
    return llvm::APFloat(semantics(value.type),value.bits);
}
void validate_float_spelling(std::string_view text,const Span& span) {
    using detail::FloatSpelling;
    switch (detail::check_float_spelling(text)) {
    case FloatSpelling::Valid: return;
    case FloatSpelling::Digit: throw Diagnostic("E_LITERAL","expected a decimal digit in Float literal",span);
    case FloatSpelling::Separator: throw Diagnostic("E_LITERAL","numeric separator must be between digits",span);
    case FloatSpelling::LeadingZero: throw Diagnostic("E_LITERAL","decimal Float literal cannot have a leading zero",span);
    case FloatSpelling::Trailing: throw Diagnostic("E_LITERAL","invalid trailing characters in Float literal",span);
    }
}
Value parse_float(std::string_view text,Type target,const Span& span) {
    if (!target.is_float() || !target.well_formed()) throw Diagnostic("E_TYPE","expected Float[32] or Float[64]",span);
    auto value=llvm::APFloat::getZero(semantics(target));
    if (text=="inf" || text=="+inf" || text=="-inf")
        value=llvm::APFloat::getInf(semantics(target),text.front()=='-');
    else if (text=="nan") value=llvm::APFloat::getQNaN(semantics(target));
    else {
        validate_float_spelling(text,span);
        const detail::FloatDecimal spelling(text);
        auto parsed=value.convertFromString(llvm::StringRef(spelling.data,spelling.size),nearest);
        if (!parsed) {
            llvm::consumeError(parsed.takeError());
            throw Diagnostic("E_LITERAL","invalid decimal Float literal",span);
        }
        if (*parsed&llvm::APFloat::opOverflow)
            throw Diagnostic("E_LITERAL","Float literal overflows "+target.str(),span);
    }
    return float_result(target,std::move(value));
}
Value parse_float_text(std::string_view text,Type target,const Span& span) {
    std::uint64_t bits=0;
    auto status=syntrel_float_parse(reinterpret_cast<const uint8_t*>(text.data()),text.size(),target.bits,&bits);
    auto result=Type::float_parse_result(target);
    if (status==SYNTREL_FLOAT_TEXT_OK)
        return Value::variant(std::move(result),0,{Value::floating(target,llvm::APInt(target.bits,bits))});
    if (status>=SYNTREL_FLOAT_TEXT_INVALID && status<=SYNTREL_FLOAT_TEXT_TOO_LONG)
        return Value::variant(std::move(result),1,{Value::variant(Type::float_parse_error(),status-1,{})});
    throw Diagnostic("E_INTERNAL","Float text conversion failed",span);
}

std::string format_float(const Value& value,const Span& span) {
    uint8_t text[SYNTREL_FLOAT_TEXT_CAPACITY];
    auto length=syntrel_float_format(value.bits.getZExtValue(),value.type.bits,text);
    if (!length) throw Diagnostic("E_INTERNAL","Float formatting failed",span);
    return {reinterpret_cast<const char*>(text),length};
}

bool domain_included(Type source,Type target) {
    if (!source.well_formed() || !target.well_formed()) return false;
    if (target.is_float()) {
        if (source.is_float()) return source.bits<=target.bits;
        const auto precision=target.bits==32?24u:53u;
        return source.is_fixed_integer() && source.bits-(source.is_signed()?1u:0u)<=precision;
    }
    if (!source.is_integer() || !target.is_integer()) return false;
    if (target.is_big_integer()) return true;
    if (source.is_big_integer()) return false;
    if (source.is_signed()) return target.is_signed() && target.bits>=source.bits;
    return target.is_signed()?target.bits>source.bits:target.bits>=source.bits;
}
std::optional<BitBound> mask_bound(const Value& mask) {
    if (!mask.type.is_fixed_integer() || (mask.type.is_signed() && mask.bits.isNegative()))
        return std::nullopt;
    return BitBound{mask.bits.getActiveBits(),false};
}
std::optional<BitBound> shift_bound(const Type& source,const Value& count) {
    if (!source.is_fixed_integer() || !count.type.is_integer() ||
        (count.type.is_signed() && count.bits.isNegative())) return std::nullopt;
    const unsigned digits=source.bits-unsigned(source.is_signed());
    const unsigned shifted=count.bits.getLimitedValue(digits);
    return BitBound{digits-shifted,source.is_signed()};
}
std::optional<unsigned> left_count(const Type& source,const Value& count) {
    if (source.kind!=TypeKind::Unsigned || !count.type.is_integer() ||
        (count.type.is_signed() && count.bits.isNegative())) return std::nullopt;
    return static_cast<unsigned>(count.bits.getLimitedValue(source.bits));
}
BitBound BitBound::joined(BitBound other) const {
    return {std::max(bits,other.bits),may_be_negative || other.may_be_negative};
}
BitBound BitBound::shifted_left(unsigned count,unsigned width) const {
    // All overflow policies agree when the shifted range fits. Otherwise
    // retain only the result type, without assuming truncation or success.
    if (!bits) return *this;
    return {count>=width || bits>=width-count ? width : bits+count,false};
}
bool BitBound::fits(const Type& target) const {
    return target.is_fixed_integer() && (!may_be_negative || target.is_signed()) &&
           bits<=target.bits-unsigned(target.is_signed());
}
bool representable(const Value& source,Type target) {
    if (!source.well_formed() || !target.well_formed()) return false;
    if (target.is_float()) {
        if (source.type.is_float()) return source.type.bits<=target.bits;
        if (!source.type.is_integer()) return false;
        auto value=llvm::APFloat::getZero(semantics(target));
        return value.convertFromAPInt(source.bits,source.type.is_signed(),nearest)==llvm::APFloat::opOK;
    }
    if (!source.type.is_integer() || !target.is_integer()) return false;
    if (target.is_big_integer()) return true;
    if (source.type.is_signed()) {
        if (target.is_signed()) return source.bits.getSignificantBits()<=target.bits;
        return !source.bits.isNegative() && source.bits.getActiveBits()<=target.bits;
    }
    // Unsigned to signed needs room for the sign bit.
    return source.bits.getActiveBits() <= target.bits-(target.is_signed()?1u:0u);
}
namespace {
int compare_mathematical(const llvm::APInt& a,bool a_signed,const llvm::APInt& b,bool b_signed) {
    bool an=a_signed && a.isNegative(),bn=b_signed && b.isNegative();
    if (an!=bn) return an?-1:1;
    auto width=[](const llvm::APInt& bits,bool sign)->std::uint64_t {
        return sign?bits.getSignificantBits():static_cast<std::uint64_t>(bits.getActiveBits())+1;
    };
    auto aw=width(a,a_signed),bw=width(b,b_signed);
    if (aw!=bw) return (aw<bw)!=an?-1:1;
    // Same canonical signed width and sign: two's complement unsigned
    // order is the mathematical order. Read only the significant words,
    // padding an originally unsigned value with its zero sign bit.
    auto word=[](const llvm::APInt& bits,std::uint64_t start,unsigned count) {
        if (start>=bits.getBitWidth()) return std::uint64_t(0);
        auto offset=static_cast<unsigned>(start);
        return bits.extractBitsAsZExtValue(std::min(count,bits.getBitWidth()-offset),offset);
    };
    for (auto w=(aw+63)/64;w>0;--w) {
        auto start=(w-1)*64;
        auto count=static_cast<unsigned>(std::min<std::uint64_t>(64,aw-start));
        auto x=word(a,start,count),y=word(b,start,count);
        if (x!=y) return x<y?-1:1;
    }
    return 0;
}
}
bool satisfies_range(const Value& source,const Type& target) {
    if (!target.range) return true;
    const auto& base=target.elements[0];
    return (!target.range->low || compare_mathematical(source.bits,source.type.is_signed(),*target.range->low,base.is_signed())>=0) &&
           (!target.range->high || compare_mathematical(source.bits,source.type.is_signed(),*target.range->high,base.is_signed())<=0);
}
Value convert_exact(const Value& source,Type target,const Span& span) {
    if (!representable(source,target)) throw Diagnostic("E_CONVERSION","value is not representable as "+target.str(),span);
    if (target.is_float()) {
        if (source.type==target) return source;
        auto value=llvm::APFloat::getZero(semantics(target));
        if (source.type.is_integer()) (void)value.convertFromAPInt(source.bits,source.type.is_signed(),nearest);
        else {
            value=as_float(source);
            bool lost=false;
            (void)value.convert(semantics(target),nearest,&lost);
        }
        return float_result(target,std::move(value));
    }
    if (target.is_big_integer()) {
        if (source.type.is_signed()) return Value::big_integer(source.bits);
        unsigned significant=source.bits.getActiveBits();
        if (significant==std::numeric_limits<unsigned>::max())
            throw Diagnostic("E_LIMIT","arbitrary Int width exceeds implementation ceiling",span);
        return Value::big_integer(source.bits.zextOrTrunc(significant+1));
    }
    auto bits=source.type.is_signed()?source.bits.sextOrTrunc(target.bits):source.bits.zextOrTrunc(target.bits);
    return Value::integer(target,std::move(bits));
}
namespace {
[[noreturn]] void bigint_limit(const Span& span) {
    throw Diagnostic("E_LIMIT","arbitrary Int exceeds bit budget",span);
}
void validate_bigint_limit(unsigned limit,const Span& span) {
    if (limit>maximum_bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling",span);
}
Value bounded_bigint(llvm::APInt bits,unsigned limit,const Span& span) {
    auto width=bits.getSignificantBits();
    if (width>limit) bigint_limit(span);
    return Value::big_integer(std::move(bits));
}
unsigned digit(char c) {
    if (c>='0' && c<='9') return static_cast<unsigned>(c-'0');
    if (c>='a' && c<='f') return static_cast<unsigned>(c-'a'+10);
    if (c>='A' && c<='F') return static_cast<unsigned>(c-'A'+10);
    return 255;
}
template<class Digit>
unsigned scan_integer_spelling(std::string_view text,const Span& span,bool& negative,Digit add) {
    auto fail=[&] { throw Diagnostic("E_LITERAL","invalid integer spelling",span); };
    negative=false;
    if (!text.empty() && (text.front()=='+' || text.front()=='-')) {
        negative=text.front()=='-';
        text.remove_prefix(1);
    }
    unsigned radix=10, floor_bits=3;
    if (text.size()>=2 && text[0]=='0') {
        switch (text[1]) {
        case 'x': case 'X': radix=16; floor_bits=4; break;
        case 'o': case 'O': radix=8; floor_bits=3; break;
        case 'b': case 'B': radix=2; floor_bits=1; break;
        default: break;
        }
        if (radix!=10) text.remove_prefix(2);
        else if (text.size()>1) fail(); // decimal leading zero
    }
    bool previous_digit=false;
    for (std::size_t i=0;i<text.size();++i) {
        char c=text[i];
        if (c=='_') {
            if (!previous_digit || i+1==text.size() || digit(text[i+1])>=radix) fail();
            previous_digit=false;
            continue;
        }
        auto d=digit(c);
        if (d>=radix) fail();
        previous_digit=true;
        add(c,d,floor_bits);
    }
    if (!previous_digit) fail();
    return radix;
}
}
void validate_integer_spelling(std::string_view text,const Span& span) {
    bool negative;
    scan_integer_spelling(text,span,negative,[](char,unsigned,unsigned){});
}
std::string format_integer(const Value& value) {
    auto width=value.bits.getBitWidth();
    if (width<=64) return decimal::word(value.bits.getZExtValue(),width,value.type.is_signed());
    std::vector<std::uint8_t> bytes((static_cast<std::size_t>(width)+7)/8);
    for (unsigned i=0;i<bytes.size();++i)
        bytes[i]=static_cast<std::uint8_t>(value.bits.extractBitsAsZExtValue(std::min(8u,width-i*8),i*8));
    return decimal::bits(bytes.data(),width,value.type.is_signed());
}
Value parse_integer(std::string_view text,unsigned limit,const Span& span) {
    validate_bigint_limit(limit,span);
    bool negative;
    std::string significant;
    auto radix=scan_integer_spelling(text,span,negative,[&](char c,unsigned d,unsigned floor_bits) {
        if (d || !significant.empty()) {
            // Bound the digit buffer before asking APInt to parse it.
            if (significant.size()>limit/floor_bits+1u) bigint_limit(span);
            significant.push_back(c);
        }
    });
    if (significant.empty()) return bounded_bigint(llvm::APInt(1,0),limit,span);
    if (significant.size()>256) {
        // Avoid repeated whole-value multiplication for large literals.
        std::vector<std::uint64_t> words;
        if (radix==10) {
            auto limbs=decimal::binary(significant);
            words.resize((limbs.size()+1)/2);
            for (std::size_t i=0;i<limbs.size();++i)
                words[i/2]|=static_cast<std::uint64_t>(limbs[i])<<(32*(i%2));
        } else {
            auto step=std::countr_zero(radix);
            std::uint64_t offset=0;
            for (auto i=significant.size();i>0;--i,offset+=step) {
                auto d=static_cast<std::uint64_t>(digit(significant[i-1]));
                auto shift=offset%64;
                if (offset/64==words.size()) words.push_back(0);
                words[offset/64]|=d<<shift;
                if (shift+step>64) words.push_back(d>>(64-shift));
            }
            if (!words.back()) words.pop_back();
        }
        auto active=64*(words.size()-1)+std::bit_width(words.back());
        if (active>limit) bigint_limit(span);
        llvm::APInt magnitude(static_cast<unsigned>(active+1),llvm::ArrayRef<std::uint64_t>(words));
        if (negative) magnitude=-magnitude;
        return bounded_bigint(std::move(magnitude),limit,span);
    }
    auto needed=llvm::APInt::getBitsNeeded(llvm::StringRef(significant),static_cast<std::uint8_t>(radix));
    llvm::APInt magnitude(needed+1,llvm::StringRef(significant),static_cast<std::uint8_t>(radix));
    if (negative) magnitude=-magnitude;
    return bounded_bigint(std::move(magnitude),limit,span);
}
namespace {
llvm::APInt boundary(Type t,bool negative) {
    if (t.is_signed()) return negative?llvm::APInt::getSignedMinValue(t.bits):llvm::APInt::getSignedMaxValue(t.bits);
    return negative?llvm::APInt(t.bits,0):llvm::APInt::getMaxValue(t.bits);
}
Value finish(Type t,llvm::APInt result,bool overflow,bool negative,const Span& span) {
    if (overflow) {
        if (t.overflow==OverflowPolicy::Checked)
            throw Diagnostic("E_OVERFLOW","checked arithmetic overflow for "+t.str(),span);
        if (t.overflow==OverflowPolicy::Saturating) result=boundary(t,negative);
    }
    return Value::integer(t,std::move(result));
}
Value arithmetic(Op op,Type t,const llvm::APInt& a,const llvm::APInt& b,const Span& span) {
    if (t.overflow==OverflowPolicy::Wrapping) {
        if (op==Op::Add) return Value::integer(t,a+b);
        if (op==Op::Sub) return Value::integer(t,a-b);
        if (op==Op::Mul) return Value::integer(t,a*b);
    }
    bool overflow=false,negative=false;
    llvm::APInt r(t.bits,0);
    switch (op) {
    case Op::Add:
        r=t.is_signed()?a.sadd_ov(b,overflow):a.uadd_ov(b,overflow);
        negative=t.is_signed()&&a.isNegative();
        break;
    case Op::Sub:
        r=t.is_signed()?a.ssub_ov(b,overflow):a.usub_ov(b,overflow);
        negative=!t.is_signed()||a.isNegative();
        break;
    case Op::Mul:
        r=t.is_signed()?a.smul_ov(b,overflow):a.umul_ov(b,overflow);
        negative=t.is_signed()&&(a.isNegative()!=b.isNegative());
        break;
    default: throw Diagnostic("E_INTERNAL","invalid arithmetic operation",span);
    }
    return finish(t,std::move(r),overflow,negative,span);
}
Value division(Op op,Type t,const llvm::APInt& a,const llvm::APInt& b,const Span& span) {
    if (b.isZero()) throw Diagnostic("E_DIVIDE_ZERO","integer division by zero",span);
    if (!t.is_signed()) return Value::integer(t,op==Op::FloorDiv?a.udiv(b):a.urem(b));
    // Avoid invoking APInt signed division on the only quotient not
    // representable in the original signed width.
    if (a.isMinSignedValue() && b.isAllOnes()) {
        if (op==Op::Mod) return Value::integer(t,llvm::APInt(t.bits,0));
        return finish(t,a,true,false,span);
    }
    auto remainder=a.srem(b);
    bool adjust=!remainder.isZero() && a.isNegative()!=b.isNegative();
    if (op==Op::Mod) return Value::integer(t,adjust?remainder+b:remainder);
    auto quotient=a.sdiv(b);
    return Value::integer(t,adjust?quotient-1:quotient);
}
Value shift(Op op,Type t,const llvm::APInt& a,const Value& count,const Span& span) {
    if (count.type.is_signed() && count.bits.isNegative())
        throw Diagnostic("E_SHIFT","negative shift count",span);
    // Never convert an arbitrary-width count to a host integer before
    // bounding it. A count beyond the bit width does not allocate memory.
    const auto n=count.bits.getLimitedValue(t.bits);
    if (op==Op::Shr) {
        if (n>=t.bits) return Value::integer(t,t.is_signed()&&a.isNegative()?llvm::APInt::getAllOnes(t.bits):llvm::APInt(t.bits,0));
        return Value::integer(t,t.is_signed()?a.ashr(static_cast<unsigned>(n)):a.lshr(static_cast<unsigned>(n)));
    }
    auto r=n>=t.bits?llvm::APInt(t.bits,0):a.shl(static_cast<unsigned>(n));
    bool overflow=n>=t.bits?!a.isZero():
        (t.is_signed()?r.ashr(static_cast<unsigned>(n)):r.lshr(static_cast<unsigned>(n)))!=a;
    return finish(t,std::move(r),overflow,t.is_signed()&&a.isNegative(),span);
}
Value arbitrary_shift(Op op,const llvm::APInt& x,const Value& count,unsigned limit,const Span& span,std::size_t available,std::size_t charged) {
    if (count.type.is_signed() && count.bits.isNegative())
        throw Diagnostic("E_SHIFT","negative shift count",span);
    if (x.isZero()) return bounded_bigint(llvm::APInt(1,0),limit,span);
    auto bits=x.getBitWidth();
    if (op==Op::Shr) {
        auto n=count.bits.getLimitedValue(bits);
        if (n>=bits) return bounded_bigint(llvm::APInt(1,x.isNegative()),limit,span);
        return bounded_bigint(x.ashr(static_cast<unsigned>(n)),limit,span);
    }
    if (bits>limit) bigint_limit(span);
    auto n=count.bits.getLimitedValue(static_cast<std::uint64_t>(limit)+1);
    if (n>limit-bits) bigint_limit(span);
    // Minimal signed width grows exactly by n for a nonzero shift.
    auto requested=((bits+n+63)/64)*8;
    if (requested>available)
        throw Diagnostic("E_LIMIT","arbitrary Int live payload budget exhausted",span,
            {{detail::live_detail(requested,charged,charged+available,detail::LiveCharge::BigInt),
              span,RelatedSpan::Kind::RuntimeDetail}});
    return bounded_bigint(x.sextOrTrunc(bits+static_cast<unsigned>(n)).shl(static_cast<unsigned>(n)),limit,span);
}
Value arbitrary(Op op,std::span<const Value* const> args,unsigned limit,const Span& span,std::size_t available,std::size_t charged) {
    const auto& x=args[0]->bits;
    auto bits=x.getBitWidth();
    if (op==Op::Neg) return bounded_bigint(-x.sext(bits+1),limit,span);
    if (op==Op::BitNot) return bounded_bigint(~x,limit,span);
    const auto& y=args[1]->bits;
    if (op==Op::Shl || op==Op::Shr) return arbitrary_shift(op,x,*args[1],limit,span,available,charged);
    auto widest=std::max(bits,y.getBitWidth());
    if (op==Op::Mul) {
        if (x.isZero() || y.isZero()) return bounded_bigint(llvm::APInt(1,0),limit,span);
        auto sum=static_cast<std::uint64_t>(bits)+y.getBitWidth();
        // A conservative lower bound for the signed width of a nonzero
        // product; never allocate a massively oversized intermediate.
        if (sum>static_cast<std::uint64_t>(limit)+3 || sum>UINT32_MAX) bigint_limit(span);
        auto total=static_cast<unsigned>(sum);
        // A single set bit can also be the sign bit (including Int -1).
        // Widen before shifting and negating so both signs are exact.
        auto scale=[&](const llvm::APInt& factor,const llvm::APInt& value) {
            auto product=value.sext(total).shl(factor.logBase2());
            if (factor.isNegative()) product=-product;
            return bounded_bigint(std::move(product),limit,span);
        };
        if (x.isPowerOf2()) return scale(x,y);
        if (y.isPowerOf2()) return scale(y,x);
        return bounded_bigint(x.sext(total)*y.sext(total),limit,span);
    }
    // Use one extra signed bit for carry/borrow or MIN / -1. Comparisons
    // and bitwise operations require only sign-extension to equal widths.
    bool extend=op==Op::Add || op==Op::Sub || op==Op::FloorDiv || op==Op::Mod;
    auto width=widest+static_cast<unsigned>(extend);
    auto a=x.sextOrTrunc(width),b=y.sextOrTrunc(width);
    switch (op) {
    case Op::Add: return bounded_bigint(a+b,limit,span);
    case Op::Sub: return bounded_bigint(a-b,limit,span);
    case Op::BitAnd: return bounded_bigint(a&b,limit,span);
    case Op::BitOr: return bounded_bigint(a|b,limit,span);
    case Op::BitXor: return bounded_bigint(a^b,limit,span);
    case Op::Equal: return Value::boolean(a==b);
    case Op::NotEqual: return Value::boolean(a!=b);
    case Op::Less: return Value::boolean(a.slt(b));
    case Op::LessEqual: return Value::boolean(a.sle(b));
    case Op::Greater: return Value::boolean(a.sgt(b));
    case Op::GreaterEqual: return Value::boolean(a.sge(b));
    case Op::FloorDiv: case Op::Mod: {
        if (b.isZero()) throw Diagnostic("E_DIVIDE_ZERO","integer division by zero",span);
        auto r=a.srem(b);
        bool adjust=!r.isZero() && a.isNegative()!=b.isNegative();
        if (op==Op::Mod) return bounded_bigint(adjust?r+b:r,limit,span);
        auto q=a.sdiv(b);
        return bounded_bigint(adjust?q-1:q,limit,span);
    }
    default: throw Diagnostic("E_INTERNAL","unexpected arbitrary Int operation",span);
    }
}

}
Value evaluate(Op op,Type result,std::span<const Value* const> args,const Span& span,unsigned limit,std::size_t available,std::size_t charged) {
    const auto& a=*args[0];
    if (op==Op::ConvertExact) {
        if (result.is_big_integer()) {
            std::uint64_t required=a.type.is_signed()?a.bits.getSignificantBits():
                static_cast<std::uint64_t>(a.bits.getActiveBits())+1;
            if (required>limit) bigint_limit(span);
        }
        auto converted=convert_exact(a,result,span);
        if (result.is_big_integer() && converted.bits.getBitWidth()>limit) bigint_limit(span);
        return converted;
    }
    if (a.type.is_float()) {
        if (op==Op::FloatPower) {
            auto bits=syntrel_float_pow(a.bits.getZExtValue(),args[1]->bits.getZExtValue(),result.bits);
            return Value::floating(result,llvm::APInt(result.bits,bits));
        }
        auto lhs=as_float(a);
        if (op==Op::Neg) {
            lhs.changeSign();
            return float_result(result,std::move(lhs));
        }
        const auto rhs=as_float(*args[1]);
        switch (op) {
        case Op::Add: lhs.add(rhs,nearest);break;
        case Op::Sub: lhs.subtract(rhs,nearest);break;
        case Op::Mul: lhs.multiply(rhs,nearest);break;
        case Op::FloatDiv: lhs.divide(rhs,nearest);break;
        case Op::Equal: return Value::boolean(lhs.compare(rhs)==llvm::APFloat::cmpEqual);
        case Op::NotEqual: return Value::boolean(lhs.compare(rhs)!=llvm::APFloat::cmpEqual);
        case Op::Less: return Value::boolean(lhs.compare(rhs)==llvm::APFloat::cmpLessThan);
        case Op::LessEqual: return Value::boolean(lhs<=rhs);
        case Op::Greater: return Value::boolean(lhs.compare(rhs)==llvm::APFloat::cmpGreaterThan);
        case Op::GreaterEqual: return Value::boolean(lhs>=rhs);
        default: throw Diagnostic("E_INTERNAL","invalid verified Float operation",span);
        }
        return float_result(result,std::move(lhs));
    }
    if (op==Op::RangeAdvance) {
        unsigned width=1;
        for (auto* operand:args)
            width=std::max(width,operand->bits.getBitWidth()+static_cast<unsigned>(!operand->type.is_signed()));
        width+=args.size()==4?65:1;
        auto extend=[&](const Value& v) {return v.type.is_signed()?v.bits.sext(width):v.bits.zext(width);};
        auto current=extend(a),stop=extend(*args[1]),step=extend(*args[2]);
        if (step.isZero()) throw Diagnostic("E_RANGE_STEP","range step must not be zero",span);
        bool descending=step.isNegative();
        if (args.size()==4) step*=extend(*args[3]);
        auto candidate=current+step;
        if (descending?(current.sle(stop)||candidate.sle(stop)):(current.sge(stop)||candidate.sge(stop)))
            candidate=stop;
        return result.is_big_integer()?Value::big_integer(std::move(candidate)):
            Value::integer(result,candidate.trunc(result.bits));
    }
    if (a.type.is_big_integer()) return arbitrary(op,args,limit,span,available,charged);
    const auto& x=a.bits;
    switch (op) {
    case Op::Not: return Value::boolean(x.isZero());
    case Op::Neg: return arithmetic(Op::Sub,result,llvm::APInt(result.bits,0),x,span);
    case Op::BitNot: return Value::integer(result,~x);
    default: break;
    }
    const auto& b=*args[1];
    const auto& y=b.bits;
    switch (op) {
    case Op::Equal: return Value::boolean(x==y);
    case Op::NotEqual: return Value::boolean(x!=y);
    case Op::Less: return Value::boolean(a.type.is_signed()?x.slt(y):x.ult(y));
    case Op::LessEqual: return Value::boolean(a.type.is_signed()?x.sle(y):x.ule(y));
    case Op::Greater: return Value::boolean(a.type.is_signed()?x.sgt(y):x.ugt(y));
    case Op::GreaterEqual: return Value::boolean(a.type.is_signed()?x.sge(y):x.uge(y));
    case Op::Add: case Op::Sub: case Op::Mul: return arithmetic(op,result,x,y,span);
    case Op::FloorDiv: case Op::Mod: return division(op,result,x,y,span);
    case Op::BitAnd: return Value::integer(result,x&y);
    case Op::BitOr: return Value::integer(result,x|y);
    case Op::BitXor: return Value::integer(result,x^y);
    case Op::Shl: case Op::Shr: return shift(op,result,x,b,span);
    default: throw Diagnostic("E_INTERNAL","unimplemented verified numeric operation",span);
    }
}
} // namespace lang::numeric
