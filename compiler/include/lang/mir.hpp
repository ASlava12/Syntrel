#pragma once

#include <llvm/ADT/APInt.h>
#include "lang/execution_limits.hpp"
#include "lang/list_summary.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <memory>
#include <mutex>
#include "lang/utf8.hpp"
#include <stdexcept>
#include <string>
#include <string_view>
#include <span>
#include <vector>

namespace lang {

// Stable source-byte coordinates. Empty file means an internally built node.
struct Span {
    std::string file;
    std::uint64_t begin{};
    std::uint64_t end{};
    friend bool operator==(const Span&, const Span&) = default;
};

struct RelatedSpan {
    std::string label;
    Span span;
    // Keep diagnostic presentation separate from the interpreter's runtime
    // trace policy. The CLI can fold long groups of related positions.
    enum class Kind { Note, ConstantCall, ConstantDependency, PatternCoverage, BindingConflict, RuntimeDetail };
    Kind kind{Kind::Note};
    friend bool operator==(const RelatedSpan&, const RelatedSpan&) = default;
};
class Diagnostic : public std::runtime_error {
public:
    Diagnostic(std::string code, std::string message, Span span = {},
               std::vector<RelatedSpan> related = {});
    const std::string code;
    const Span span;
    const std::vector<RelatedSpan> related;
};

// Closed vocabulary for the sequential prototype. Ambient effects propagate
// through calls; mutate is a caller-visible inout capability, not ambient state.
using EffectMask=std::uint8_t;
inline constexpr EffectMask effect_identity=1, effect_mutate=2, effect_io=4, effect_suspend=8;
inline constexpr EffectMask effect_ambient=effect_identity|effect_io|effect_suspend;
inline constexpr EffectMask effect_all=effect_ambient|effect_mutate;
std::optional<EffectMask> effect_named(std::string_view name);
std::string effects_str(EffectMask mask);
enum class ParameterMode { Value, Borrow, Inout, Take, Share };
enum class TypeKind { Unit, Bool, Signed, Unsigned, BigInt, Tuple, Record, Struct, Named, Enum, GenericParam, Distinct, Text, Bytes, Char, Array, List, Shared, Callable, Float };
enum class OverflowPolicy { Checked, Wrapping, Saturating };
struct IntegerRange {
    // Fixed integers have two exact-width endpoints. Int endpoints are
    // optional, canonical signed mathematical integers (no artificial infinity).
    std::optional<llvm::APInt> low, high;
    friend bool operator==(const IntegerRange& a,const IntegerRange& b) {
        auto equal=[](const auto& x,const auto& y) {
            return x.has_value()==y.has_value() && (!x || (x->getBitWidth()==y->getBitWidth() && *x==*y));
        };
        return equal(a.low,b.low) && equal(a.high,b.high);
    }
};
enum class Relation { Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, Empty, NonEmpty };
enum class FieldMeasure : std::uint8_t { Value, ByteLength, ScalarLength };
struct FieldInvariant {
    std::uint32_t left{};
    std::optional<std::uint32_t> right;
    std::optional<llvm::APInt> constant;
    Relation relation{Relation::Equal};
    FieldMeasure left_measure{FieldMeasure::Value},right_measure{FieldMeasure::Value};
    bool checks_emptiness() const {return relation==Relation::Empty || relation==Relation::NonEmpty;}
    friend bool operator==(const FieldInvariant& a,const FieldInvariant& b) {
        if (a.left_measure!=b.left_measure || a.right_measure!=b.right_measure) return false;
        if (a.left!=b.left || a.right!=b.right || a.relation!=b.relation || a.constant.has_value()!=b.constant.has_value()) return false;
        return !a.constant || (a.constant->getBitWidth()==b.constant->getBitWidth() && *a.constant==*b.constant);
    }
};
struct Type {
    TypeKind kind{TypeKind::Unit};
    unsigned bits{};
    OverflowPolicy overflow{OverflowPolicy::Checked};
    std::vector<Type> elements{};
    std::vector<std::string> fields{}; // canonical record order / declared struct order
    std::string nominal{}; // identity, or unresolved Named reference / Array length in HIR input
    std::vector<bool> mutable_fields{}; // struct field permissions
    // Enum: fields are variant names; elements are payload tuple types (Unit
    // for a nullary variant). The nested vectors hold declared field names.
    std::vector<std::vector<std::string>> variant_fields{};
    std::vector<Type> type_arguments{}; // nominal specialization identity; not physical storage
    std::optional<IntegerRange> range{}; // distinct integer refinement
    std::vector<FieldInvariant> invariants{}; // conjunction of checked nominal field relations
    std::uint32_t extent{}; // fixed Array element count; zero for every other kind
    std::vector<ParameterMode> callable_modes{}; // empty = all value
    EffectMask callable_effects{}; // known upper bound, not an inference hole
    static Type callable(std::vector<Type> params,Type result,std::vector<ParameterMode> modes={},EffectMask effects=0) {
        Type t{TypeKind::Callable};t.elements=std::move(params);t.elements.push_back(std::move(result));
        for (auto mode:modes) if (mode!=ParameterMode::Value) {t.callable_modes=std::move(modes);break;}
        t.callable_effects=effects;return t;
    }
    bool is_callable() const {return kind==TypeKind::Callable;}
    std::size_t parameter_count() const {return elements.size()-1;}
    ParameterMode parameter_mode(std::size_t i) const {return callable_modes.empty()?ParameterMode::Value:callable_modes.at(i);}
    const Type& callable_result() const {return elements.back();}
    Type callable_abi_result() const;
    bool contains_callable() const;
    bool contains_reader() const;
    bool equality_defined() const;
    bool callable_widens_to(const Type& target) const;
    static Type array(Type element,std::uint32_t count) {
        Type t{TypeKind::Array}; t.elements.push_back(std::move(element)); t.extent=count; return t;
    }
    static Type list(Type element) {Type t{TypeKind::List}; t.elements.push_back(std::move(element)); return t;}
    static Type shared(Type element) {Type t{TypeKind::Shared};t.elements.push_back(std::move(element));return t;}
    bool is_shared() const {return kind==TypeKind::Shared;}
    bool indirect_array() const;
    bool heap_sequence() const {return is_list() || indirect_array();}
    bool is_heap_slots() const {return heap_sequence() || is_shared();}
    bool contains_shared() const;
    bool has_list_equality() const;
    bool has_float_equality() const;
    bool is_list() const {return kind==TypeKind::List;}
    bool is_collection() const {return is_array() || is_list();}
    bool is_array() const { return kind==TypeKind::Array; }
    // Physical slots, unlike elements (compact structural type metadata).
    std::size_t storage_count() const {return is_array()?extent:is_heap_slots() || is_callable()?0:elements.size();}
    const Type& storage_element(std::size_t i) const {return elements.at(is_array()?0:i);}
    Type sequence_element() const {return is_collection()?elements.at(0):is_text()?character():natural(8);}
    static Type unit() { return {}; }
    static Type boolean() { return {TypeKind::Bool, 1}; }
    static Type floating(unsigned width) { return {TypeKind::Float, width}; }
    static Type integer(unsigned width, OverflowPolicy policy = OverflowPolicy::Checked) { return {TypeKind::Signed, width, policy}; }
    static Type natural(unsigned width, OverflowPolicy policy = OverflowPolicy::Checked) { return {TypeKind::Unsigned, width, policy}; }
    static Type character() { return {TypeKind::Char,21}; }
    bool is_char() const { return kind==TypeKind::Char; }
    static Type option(Type payload);
    static Type sequence_error();
    static Type slice_result(Type payload);
    Type slice_type() const { return is_array()?list(elements.at(0)):*this; }
    static Type text() { return {TypeKind::Text}; }
    static Type bytes() { return {TypeKind::Bytes}; }
    static Type integer_parse_error();
    static Type integer_parse_result(Type target);
    static Type float_parse_error();
    static Type float_parse_result(Type target);
    static Type encoding_error();
    static Type console_error();
    static Type console_result();
    static Type file_error();
    static Type process_error();
    static Type process_status();
    static Type process_output();
    static Type process_result();
    static Type pipeline_result();
    static Type decode_result();
    static Type big_integer() { return {TypeKind::BigInt,0}; }
    static Type tuple(std::vector<Type> elements) { return {TypeKind::Tuple,0,OverflowPolicy::Checked,std::move(elements)}; }
    static Type record(std::vector<std::string> fields,std::vector<Type> elements);
    static Type structure(std::string name,std::vector<std::string> fields,std::vector<Type> elements,
                          std::vector<bool> mutable_fields={});
    static Type named(std::string name,std::vector<Type> args={}) { return {TypeKind::Named,0,OverflowPolicy::Checked,{}, {},std::move(name),{}, {},std::move(args)}; }
    static Type generic_parameter(unsigned index) { return {TypeKind::GenericParam,index}; }
    static Type conversion_error();
    static Type conversion_result(Type target);
    static Type construction_error();
    static Type construction_result(Type target);
    static Type result(Type success,Type error);
    static Type distinct(std::string name,Type underlying,std::optional<IntegerRange> range={});
    static Type sum(std::string name,std::vector<std::string> variants,std::vector<std::vector<std::string>> fields,
                    std::vector<std::vector<Type>> payloads);
    bool is_tuple() const { return kind==TypeKind::Tuple; }
    bool is_named_product() const { return kind==TypeKind::Record || kind==TypeKind::Struct; }
    bool is_product() const { return is_tuple() || is_named_product(); }
    // Internal nominal identity. Only the lexical stream binder can create
    // this capability in source programs.
    static Type reader_of(Type item) {
        auto result=distinct("$Reader",natural(64));
        result.type_arguments.push_back(std::move(item));
        return result;
    }
    static Type reader(bool bytes) { return reader_of(bytes?Type::bytes():text()); }
    bool is_reader() const { return kind==TypeKind::Distinct && nominal=="$Reader"; }
    bool is_distinct() const { return kind==TypeKind::Distinct; }
    bool is_storage_product() const { return is_product() || is_distinct() || is_array(); }
    bool accepts_range(const llvm::APInt& payload) const;
    bool is_sum() const { return kind==TypeKind::Enum; }
    bool is_result() const;
    bool is_reader_wrapper() const {
        return is_sum() && !type_arguments.empty() && type_arguments[0].is_reader() &&
            ((nominal=="Option" && type_arguments.size()==1) || is_result());
    }
    bool returns_reader() const {return is_reader() || is_reader_wrapper();}
    unsigned reader_tag() const {return nominal=="Option"?1u:0u;}
    bool contains_result() const;
    std::size_t bigint_leaves() const;
    std::size_t blob_leaves() const;
    std::size_t list_leaves() const;
    bool is_blob() const { return kind==TypeKind::Text || kind==TypeKind::Bytes; }
    bool is_text() const { return kind==TypeKind::Text; }
    bool variable_encoding() const;
    bool is_big_integer() const { return kind == TypeKind::BigInt; }
    bool is_fixed_integer() const { return kind == TypeKind::Signed || kind == TypeKind::Unsigned; }
    bool is_float() const { return kind==TypeKind::Float; }
    bool is_fixed_number() const { return is_fixed_integer() || is_float(); }
    bool is_integer() const { return is_fixed_integer() || is_big_integer(); }
    bool is_signed() const { return kind == TypeKind::Signed || is_big_integer(); }
    bool well_formed() const;
    std::string str() const; // canonical identity used by specialization and ABI keys
    std::string display() const; // source-facing type name for diagnostics and inspection
    friend bool operator==(const Type&, const Type&) = default;
private:
    std::string format_name(bool human) const;
};

struct ValueResources {
    std::size_t bigint{},blob{},list{};
    unsigned max_bits{};
    std::size_t max_blob{},max_list{};
    std::size_t wire_bytes{}; // exact packed value encoding size, saturating
    ValueResources& operator+=(const ValueResources& other);
};
namespace detail { class MIRCharge; class ListWriter; }
// Copies of a MIR value retain its immutable bytes. The UTF-8 scan is shared
// by snapshots, including those evaluated concurrently by different sessions.
class BlobData {
    struct Storage {
        explicit Storage(std::string value):bytes(std::move(value)) {}
        const std::string bytes;
        mutable std::once_flag scanned;
        mutable utf8::Scan scan{};
    };
    std::shared_ptr<const Storage> storage_;
    friend class detail::MIRCharge;
public:
    BlobData()=default;
    BlobData(std::string bytes);
    BlobData(const char* bytes):BlobData(std::string(bytes)) {}
    const std::string& bytes() const noexcept {
        static const std::string empty;
        return storage_?storage_->bytes:empty;
    }
    operator std::string_view() const noexcept {return bytes();}
    const char* data() const noexcept {return bytes().data();}
    auto begin() const noexcept {return bytes().begin();}
    auto end() const noexcept {return bytes().end();}
    std::size_t size() const noexcept {return bytes().size();}
    bool empty() const noexcept {return !storage_;}
    utf8::Scan scan() const;
    friend bool operator==(const BlobData& a,const BlobData& b) {
        return a.storage_==b.storage_ || a.bytes()==b.bytes();
    }
};

class ListStorage;
struct Value {
    Type type;
    // Fixed integer or Float: exact N-bit pattern. Arbitrary Int: canonical minimal
    // signed two's-complement width (at least one bit). Unit: one-bit zero.
    llvm::APInt bits;
    // Products carry ordered children and a canonical one-bit zero sentinel.
    // Sums carry the active variant's fields only and a 32-bit tag in bits.
    std::vector<Value> elements{};
    BlobData data{}; // exact UTF-8 (Text) or arbitrary bytes (Bytes)
    std::shared_ptr<const ListStorage> list_storage{};
    static Value list(Type type,std::vector<Value> elements);
    static Value shared(Type type,Value payload);
    static Value callable(Type type,std::uint64_t target);
    static Value closure(Type type,std::uint64_t target,Value environment);
    const Value& shared_value() const;
    std::span<const Value> items() const;
    ValueResources resources() const;
    static Value blob(Type type,BlobData data);
    static Value character(std::uint32_t scalar);
    static Value unit();
    static Value boolean(bool value);
    static Value floating(Type type,llvm::APInt bits);
    static Value integer(Type type, llvm::APInt bits);
    static Value big_integer(llvm::APInt signed_bits);
    static Value tuple(std::vector<Value> elements);
    static Value product(Type type,std::vector<Value> elements);
    static Value array(Type type,std::vector<Value> elements);
    static Value distinct(Type type,Value underlying);
    static Value variant(Type type,std::uint32_t tag,std::vector<Value> elements);
    bool well_formed() const;
    std::string str() const;
    using DisplayOverride=std::function<std::optional<std::string>(const Value&)>;
    std::string format(const DisplayOverride& display) const;
    friend bool operator==(const Value& a,const Value& b);

};

// User equality differs from representation equality for floats.
bool language_equal(const Value&,const Value&);

// Deterministic logical storage charge, including fixed-size child values.
std::size_t list_base_charge(const Type& element,std::size_t count);
class ListStorage {
    friend struct Value;
    friend class detail::MIRCharge;
    friend class detail::ListWriter;
    Type element_;
    std::vector<Value> values_;
    ValueResources resources_;
    detail::ListSummary<ValueResources> summary_;
    bool identity_{};
    // An interpreter result can later re-enter as host input. Only storage
    // modified during this execution may rely on its physical reference count.
    std::shared_ptr<const void> write_domain_;
    ListStorage* pending_next_{};
    static void dispose(ListStorage*) noexcept;
    ListStorage(Type element,std::vector<Value> values,bool identity=false);
};
bool invariants_hold(const Type& type,std::span<const Value* const> fields);

using Reg = std::uint32_t;
using BlockId = std::uint32_t;
struct Binding {
    Reg id;
    Type type;
    friend bool operator==(const Binding&, const Binding&) = default;
};

enum class Op {
    Constant, Add, Sub, Mul, Equal, Less, Not, Call,
    Neg, FloorDiv, Mod, BitNot, BitAnd, BitOr, BitXor, Shl, Shr,
    NotEqual, LessEqual, Greater, GreaterEqual, ConvertExact, Tuple, Project, Product, ReplaceField,
    MakeVariant, IsVariant, VariantProject, Require, Ensure, Assert, WrapDistinct, UnwrapDistinct, TryConvert, TryConstruct, ByteLength, ScalarLength, EncodeUtf8, DecodeUtf8, DecodeRange, Index, GetIndex, Slice, TrySlice, CodePoint, CharText, Array, ArrayLength, ArrayFill, CheckIndex, ReplaceIndex, List, ListLength, ListAppend, TextNext, RangeAdvance, SharedCreate, SharedGet, FunctionRef, CallIndirect, FunctionWiden, ClosureCreate, ConsoleWrite, ConsoleWriteLine, TextJoin, IntegerText, FloatDiv, FloatText, ParseFloat, FilesReadText, FilesReadBytes, FilesReadAt, FilesWriteText, FilesWriteBytes, FilesAppendBytes, FilesReplaceBytes, ProcessCapture, ProcessPipeline, ReadGroup, TaskGroup, ViewIndex, CheckedViewIndex, ListAppendCow, ListInsert, ListRemove, CountByte, StreamBegin, StreamNext, StreamEnd, StdinBegin,
    ConsoleWriteBytes, StderrWrite, StderrWriteLine, StderrWriteBytes, StreamLineNext, FindAnyByte, StreamBind, ReaderNext, StreamEndParent, FloatPower, FindBytes, JoinList, ListToArray, BytesToArray, ArrayToBytes, ReadLE, ReadBE, WriteLE, WriteBE, TextBounds, SearchBound, RelativeHit, ClampOffset, SkipAnyByte, JsonQuote, JsonReadString, VariantText, RFindBytes, Tcp, AsciiLower, EqIgnoreAsciiCase, ParseInt, SplitOnce, RSplitOnce, StartsWith, EndsWith, ContainsText, StripPrefix, StripSuffix, TrimText, TextByteSlice, PreviousField, TcpClient, VirtUartStatus, VirtUartWrite, VirtTime, VirtCompare, VirtUserWrite, VirtProcessId, VirtSignal, VirtClearIpi,
    AtomicLoad, AtomicStore, AtomicAdd, AtomicSwap, AtomicCas, VirtUartRead, VirtUserRead, VirtUserBatch, Child
};
inline bool atomic_lock_cell(const Type& type) {
    return type.kind==TypeKind::Struct && type.nominal=="std::atomic::LockCell";
}
inline bool atomic_target(const Type& type) {
    if (type==Type::natural(6)) return true;
    if (type.kind!=TypeKind::Struct || type.elements.size()!=1 || type.type_arguments.size()!=1)
        return false;
    if (atomic_lock_cell(type)) {
        if (type.elements[0]!=Type::unit()) return false;
    } else if (type.nominal!="std::atomic::Named" || type.elements[0]!=Type::natural(6)) return false;
    const auto& tag=type.type_arguments.front();
    return (tag.kind==TypeKind::Struct || tag.kind==TypeKind::Enum) &&
           tag.type_arguments.empty() && tag.nominal.find("::")!=std::string::npos;
}
constexpr unsigned atomic_arity(Op op) {
    switch (op) {
    case Op::AtomicLoad: return 1;
    case Op::AtomicStore: case Op::AtomicAdd: case Op::AtomicSwap: return 2;
    case Op::AtomicCas: return 3;
    default: return 0;
    }
}
// RV64 virt register allowlist. VirtCompare uses the current hart's slot
// starting at the listed base. Programs cannot supply addresses or widths.
struct VirtRegister {
    Op op;
    std::uint64_t address;
    unsigned bits;
    bool read;
    // MSIP stores are fixed 32-bit constants. Only the destination hart
    // of a signal is supplied by the program, never an address or payload.
    constexpr unsigned argument_bits() const {
        if (read || op==Op::VirtClearIpi) return 0;
        return op==Op::VirtSignal?64:bits;
    }
};
inline constexpr VirtRegister virt_registers[] = {
    {Op::VirtUartStatus,0x10000005,8,true},
    {Op::VirtUartRead,  0x10000000,8,true},
    {Op::VirtUartWrite, 0x10000000,8,false},
    {Op::VirtTime,      0x0200bff8,64,true},
    {Op::VirtCompare,   0x02004000,64,false},
    {Op::VirtSignal,    0x02000000,32,false},
    {Op::VirtClearIpi,  0x02000000,32,false},
};
constexpr const VirtRegister* virt_register(Op op) {
    for (const auto& reg:virt_registers) if (reg.op==op) return &reg;
    return nullptr;
}
constexpr bool is_virt_io(Op op) {
    return op==Op::VirtUserBatch || op==Op::VirtUserRead || op==Op::VirtUserWrite || op==Op::VirtProcessId || virt_register(op);
}
constexpr bool writes_stderr(Op op) {
    return op==Op::StderrWrite || op==Op::StderrWriteLine || op==Op::StderrWriteBytes;
}
constexpr bool writes_bytes(Op op) {return op==Op::ConsoleWriteBytes || op==Op::StderrWriteBytes;}
constexpr bool supports_integer_literal(Op op) {
    return op==Op::Add || op==Op::Sub || op==Op::Mul || op==Op::FloorDiv || op==Op::Mod;
}
constexpr bool is_ordering(Op op) {
    return op==Op::Less || op==Op::LessEqual || op==Op::Greater || op==Op::GreaterEqual;
}
constexpr bool has_pattern_operand(Op op) {
    return op==Op::EqIgnoreAsciiCase || op==Op::StartsWith || op==Op::EndsWith || op==Op::ContainsText ||
           op==Op::SplitOnce || op==Op::RSplitOnce || op==Op::StripPrefix || op==Op::StripSuffix ||
           op==Op::FindBytes || op==Op::RFindBytes;
}
constexpr bool writes_line(Op op) {return op==Op::ConsoleWriteLine || op==Op::StderrWriteLine;}
constexpr bool is_console_write(Op op) {
    return op==Op::ConsoleWrite || op==Op::ConsoleWriteLine || op==Op::ConsoleWriteBytes || writes_stderr(op);
}
constexpr bool is_list_resize(Op op) {return op==Op::ListAppend || op==Op::ListAppendCow || op==Op::ListInsert || op==Op::ListRemove;}
// Calls, literals and external inputs reset the frame-local provenance bit.
// Consuming writes can also recognize storage modified in this execution.
constexpr bool creates_local_list(Op op) {
    return op==Op::List || is_list_resize(op) || op==Op::Add || op==Op::Slice || op==Op::ReplaceIndex;
}
// A one-field wrapper can carry the same provenance bit as its list.
// This permits a pin check, never an assumption of unique ownership.
inline bool wraps_list(const Type& type) {
    return type.is_named_product() && type.elements.size()==1 && type.elements.front().is_list();
}
// A nested record of fixed scalars (e.g. decoder state) has no owners
// that could alias a list. Project it as one value alongside other metadata.
inline bool list_metadata_field(const Type& type) {
    if (type.is_fixed_number() || type.kind==TypeKind::Bool || type.is_blob()) return true;
    if (!type.is_named_product()) return false;
    for (const auto& member:type.elements)
        if (!member.is_fixed_number() && member.kind!=TypeKind::Bool) return false;
    return true;
}
// A list with metadata can also transfer as an owned input.
// Keep this distinct from wraps_list: a product's first operand need not
// be its list, and a scalar update must preserve the other fields.
inline bool has_list_payload(const Type& type) {
    if (!type.is_named_product()) return false;
    bool found=false;
    for (const auto& field:type.elements) {
        if (field.is_list() && !found) found=true;
        else if (!list_metadata_field(field)) return false;
    }
    return found;
}
// An absent optional payload has no owner. When present it can transfer
// exactly as the wrapped list or list-with-metadata would on its own.
inline bool list_carrier(const Type& type) {
    if (type.is_list() || has_list_payload(type)) return true;
    if (!type.is_sum() || type.nominal!="Option" || type.type_arguments.size()!=1) return false;
    const auto& value=type.type_arguments.front();
    return value.is_list() || has_list_payload(value);
}
inline bool owned_inout(ParameterMode mode,const Type& type) {
    if (mode!=ParameterMode::Inout || type.contains_reader()) return false;
    if (list_carrier(type)) return true;
    if (!type.is_named_product()) return false;
    bool found=false;
    for (const auto& field:type.elements) {
        if (list_carrier(field)) found=true;
        else if (!list_metadata_field(field)) return false;
    }
    return found;
}
inline bool forwards_local_list(Op op,const Type& result) {
    return (op==Op::Product && wraps_list(result)) || (op==Op::Project && result.is_list());
}
constexpr bool opens_stream(Op op) {return op==Op::StreamBegin || op==Op::StdinBegin;}
constexpr bool is_stream(Op op) {return opens_stream(op) || op==Op::StreamNext || op==Op::StreamLineNext || op==Op::StreamEnd || op==Op::StreamEndParent || op==Op::StreamBind || op==Op::ReaderNext;}
constexpr bool is_file_read(Op op) {return op==Op::FilesReadText || op==Op::FilesReadBytes || op==Op::FilesReadAt;}
constexpr bool is_file_write(Op op) {return op==Op::FilesWriteText || op==Op::FilesWriteBytes || op==Op::FilesAppendBytes || op==Op::FilesReplaceBytes;}

// Source order is also observation order. One bit per scoped join.
struct TaskJoins {
    std::uint16_t checked{};
    bool propagates(std::size_t i) const {return i<16 && (checked & (1u<<i));}
    bool valid(std::size_t count) const {return count>=2 && count<=16 && !(checked>>count);}
    friend bool operator==(const TaskJoins&,const TaskJoins&)=default;
};

constexpr bool is_call(Op op) {return op==Op::Call || op==Op::CallIndirect;}
// Transfer positions index MIR operands. The callable is never an argument.
constexpr unsigned call_argument_offset(Op op) {return op==Op::CallIndirect?1u:0u;}
struct Instruction {
    Binding result;
    Op op;
    std::vector<Reg> operands;
    std::optional<Value> literal;
    std::string callee;
    Span span;
    // For mixed List and indirect Array constructors this is the expanded
    // count. Operands are individual T values or runs of type List[T].
    std::optional<std::uint32_t> index{}; // field index, variant tag, slice mask or relative reader depth
    std::optional<std::uint32_t> variant{}; // VariantProject's required tag
    std::string diagnostic{}; // only Assert
    // Verified physical transfers of owned registers to take or owning value
    // parameters, consuming list operations, tuple/product/variant
    // constructors (including try_create), field updates and projections,
    // distinct and UTF-8 conversions.
    // No later use is permitted.
    // Global input registers may transfer only on a terminal block.
    std::vector<std::uint32_t> transferred{};
    std::vector<std::string> task_callees{}; // direct targets, operands flattened in declaration order
    TaskJoins joins{};
    // Visible arguments in parameter order for index and list diagnostics.
    // TaskGroup stores one call site per worker in spawn order instead.
    std::vector<Span> argument_sites{};
    bool multiple_lists{};
    const Span& argument_site(std::size_t arg,bool index_input=false) const {
        return (multiple_lists || index_input) && arg && arg<=argument_sites.size()?argument_sites[arg-1]:span;
    }
    friend bool operator==(const Instruction&, const Instruction&) = default;
};

struct Edge {
    BlockId target;
    std::vector<Reg> arguments;
    friend bool operator==(const Edge&, const Edge&) = default;
};
enum class ExitKind { Return, Jump, Branch, MatchFailure };
[[noreturn]] void contract_failure(Op op,const Span& span,std::string_view message={});
struct Terminator {
    ExitKind kind;
    // Return: one register. Branch: Bool condition. Jump: no register.
    std::optional<Reg> value;
    std::vector<Edge> edges;
    Span span;
    friend bool operator==(const Terminator&, const Terminator&) = default;
};

struct Block {
    std::vector<Binding> parameters;
    std::vector<Instruction> instructions;
    Terminator exit;
    // Derived by verification. Each pair drops one local owner before instruction pc.
    std::vector<std::pair<std::size_t,Reg>> releases{};
    friend bool operator==(const Block&, const Block&) = default;
};
struct EffectRequirement {
    std::string function;
    EffectMask upper{};
    Span span;
    bool infer_callback{};
    friend bool operator==(const EffectRequirement&,const EffectRequirement&)=default;
};
struct ContractEffectCall {
    std::string function;
    Span span;
    friend bool operator==(const ContractEffectCall&,const ContractEffectCall&)=default;
};
inline constexpr std::string_view implicit_script_name="<script>";
inline constexpr std::string_view cell_function_name="<cell>";
struct Function {
    std::string name;
    std::vector<Binding> parameters;
    Type result;
    std::vector<Block> blocks; // entry block = 0, no block parameters
    Span span;
    // Borrowed input registers are retained by the caller until return.
    // All operation results and block parameters remain owned values.
    std::vector<bool> borrowed_parameters{};
    std::vector<bool> take_parameters{};
    // Source-level permissions retained through SSA tuple writeback.
    std::vector<bool> inout_parameters{};
    std::vector<bool> share_parameters{};
    std::optional<EffectMask> effect_upper{};
    Span effect_span{};
    EffectMask inferred_effects{}; // always recomputed by module verification
    std::vector<ContractEffectCall> contract_effect_calls{};
    std::vector<EffectRequirement> reference_effects{}; // typed source evidence, including erased paths
    std::size_t capture_count{}; // trailing borrowed hidden parameters
    std::optional<Span> entry_attribute{};
    bool implicit_script{};
    bool imported_entry{};
    std::size_t visible_parameter_count() const {return parameters.size()-capture_count;}
    Type capture_type() const {
        std::vector<Type> types;
        for (std::size_t i=visible_parameter_count();i<parameters.size();++i) types.push_back(parameters[i].type);
        return Type::tuple(std::move(types));
    }
    EffectMask published_effects() const {return effect_upper.value_or(inferred_effects);}
    ParameterMode parameter_mode(std::size_t i) const {
        if (!inout_parameters.empty() && inout_parameters.at(i)) return ParameterMode::Inout;
        if (takes(i)) return ParameterMode::Take;
        if (borrowed(i)) return ParameterMode::Borrow;
        if (!share_parameters.empty() && share_parameters.at(i)) return ParameterMode::Share;
        return ParameterMode::Value;
    }
    const Type& declared_result() const {
        for (bool inout:inout_parameters) if (inout) return result.elements.at(0);
        return result;
    }
    // Owned writeback inputs are locals of the entry block. They leave it
    // through ordinary edges instead of staying pinned throughout the call.
    bool entry_local(std::size_t i) const {
        return !inout_parameters.empty() && inout_parameters.at(i) && !borrowed(i);
    }
    bool takes(std::size_t position) const { return !take_parameters.empty() && take_parameters.at(position); }
    bool borrowed(std::size_t position) const { return !borrowed_parameters.empty() && borrowed_parameters.at(position); }
    friend bool operator==(const Function&, const Function&) = default;
};
void check_entry_identity(const Function& function);
struct Module {
    std::vector<Function> functions;
    std::vector<EffectRequirement> effect_requirements{};
    friend bool operator==(const Module&, const Module&) = default;
};

struct VerifyLimits {
    unsigned integer_bits{4096}; // fixed-width implementation budget
    unsigned bigint_bits{maximum_bigint_bits}; // optional compile-time literal budget
    std::size_t blob_bytes{default_blob_bytes}; // compile-time Text/Bytes payload budget
    std::size_t list_elements{maximum_list_elements}; // optional compile-time literal budget
    std::size_t effect_work{5000000}; // graph nodes, edges, scan and propagation
};

// Immutable validated input. No backend may accept unchecked IR through
// this type. Block arguments explicitly transport values across CFG edges;
// function arguments are available in all blocks.
class VerifiedModule {
public:
    static VerifiedModule verify(Module module, VerifyLimits limits = {});
    const Module& get() const { return module_; }
    const Function& function(std::string_view name) const;
    const Function& entrypoint() const;
    // Qualify diagnostic paths on a detached module without exposing mutable MIR.
    VerifiedModule with_source_names(const std::function<std::string(const std::string&)>& rename) &&;
private:
    explicit VerifiedModule(Module module) : module_(std::move(module)) {}
    Module module_;
};

} // namespace lang
