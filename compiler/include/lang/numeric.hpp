#pragma once
#include "lang/mir.hpp"
#include <span>
#include <llvm/ADT/APFloat.h>

namespace lang::numeric {
// Type-domain proof and literal-value proof for value-preserving 'as'.
// Policy does not alter an integer type's mathematical domain.
bool domain_included(Type source,Type target);
bool representable(const Value& source,Type target);
// A nonnegative fixed mask bounds x & mask in [0, mask].
std::optional<unsigned> mask_bits(const Value& mask);
bool mask_fits(unsigned bits,const Type& target);
// Compare the original integer to distinct bounds, without materializing
// a converted value (including when the successful type would be BigInt).
bool satisfies_range(const Value& source,const Type& target);
Value convert_exact(const Value& source,Type target,const Span& span={});
// Parse an integer value (source lexer handles the unary sign separately).
// Base prefixes and separators follow Syntax 1.0. No truncation.
void validate_integer_spelling(std::string_view text,const Span& span);
std::string format_integer(const Value& value);
Value parse_integer(std::string_view text,unsigned bit_limit=default_bigint_bits,const Span& span={});

void validate_float_spelling(std::string_view text,const Span& span);
Value parse_float(std::string_view text,Type target,const Span& span={});
llvm::APFloat as_float(const Value&);
Value parse_float_text(std::string_view text,Type target,const Span& span={});
std::string format_float(const Value&,const Span& span={});

// Scalar numeric evaluation for verified operands. These operations are
// independent of LLVM IR lowering, which has a separate implementation.
Value evaluate(Op op,Type result,std::span<const Value* const> args,const Span& span,
               unsigned bigint_bits=default_bigint_bits,std::size_t bigint_available=SIZE_MAX);
} // namespace lang::numeric
