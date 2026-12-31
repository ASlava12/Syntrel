#pragma once
#include "lang/mir.hpp"
#include <map>
#include <memory>
#include <set>

namespace lang::hir {

// Parser-independent structured input. The parser will produce this layer;
// these are not additional source-language spellings.
using ::lang::ParameterMode;
enum class ExprKind {
    Literal, Name, Add, Sub, Mul, Equal, Less, Not, And, Or, If, Call,
    Neg, FloorDiv, Mod, BitNot, BitAnd, BitOr, BitXor, Shl, Shr,
    NotEqual, LessEqual, Greater, GreaterEqual, Cast, Pos, Tuple, Project, Record, Field, Construct, VariantConstruct, Propagate, MemberCall, WrapDistinct, UnwrapDistinct, TryConvert, TryConstruct, ByteLength, ScalarLength, EncodeUtf8, DecodeUtf8, Index, GetIndex, Slice, TrySlice, CodePoint, CharText, Array, ArrayLength, ArrayFill, List, ListLength, ListAppend, Pipe, PipeInput, RangeAdvance, ListAppendInout, ListInsertInout, ListRemoveInout, IdentityValue, SharedCreate, SharedGet, FunctionRef, IndirectCall, FunctionWiden, Lambda, ClosureCreate, ConsoleWrite, ConsoleWriteLine, TextJoin, IntegerText, FloatLiteral, FloatDiv, FloatText, ParseFloat, FilesReadText, FilesReadBytes, FilesReadAt, FilesWriteText, FilesWriteBytes, FilesAppendBytes, FilesReplaceBytes, ProcessCapture, ProcessPipeline, TaskScope, MapLiteral, CheckedEntry, CountByte, FilesChunks, FilesTextChunks, StdinChunks, StdinTextChunks, FileLines, StdinLines,
    ConsoleWriteBytes, StderrWrite, StderrWriteLine, StderrWriteBytes, FindAnyByte, TextNext, StreamPull, StreamLinePull, Power, FindBytes, JoinList, ListToArray, BytesToArray, ArrayToBytes, ReadLE, ReadBE, WriteLE, WriteBE, TextBounds, SearchBound, RelativeHit, ClampOffset, SkipAnyByte, JsonQuote, JsonReadString, Chain, VariantText, PrefixChain, RFindBytes, Tcp, AsciiLower, EqIgnoreAsciiCase, ParseInt, SplitOnce, RSplitOnce, StartsWith, EndsWith, ContainsText, StripPrefix, StripSuffix, TrimText, TextByteSlice, PreviousField, TcpClient, VirtUartStatus, VirtUartWrite, VirtTime, VirtCompare, VirtUserWrite, VirtProcessId, VirtSignal, VirtClearIpi,
    AtomicLoad, AtomicStore, AtomicAdd, AtomicSwap, AtomicCas, VirtUartRead, VirtUserRead, VirtUserBatch, Child
};
constexpr std::optional<Op> atomic_op(ExprKind kind) {
    switch (kind) {
    case ExprKind::AtomicLoad: return Op::AtomicLoad;
    case ExprKind::AtomicStore: return Op::AtomicStore;
    case ExprKind::AtomicAdd: return Op::AtomicAdd;
    case ExprKind::AtomicSwap: return Op::AtomicSwap;
    case ExprKind::AtomicCas: return Op::AtomicCas;
    default: return std::nullopt;
    }
}
constexpr const VirtRegister* virt_register(ExprKind kind) {
    switch (kind) {
    case ExprKind::VirtUartStatus: return lang::virt_register(Op::VirtUartStatus);
    case ExprKind::VirtUartRead: return lang::virt_register(Op::VirtUartRead);
    case ExprKind::VirtUartWrite: return lang::virt_register(Op::VirtUartWrite);
    case ExprKind::VirtTime: return lang::virt_register(Op::VirtTime);
    case ExprKind::VirtSignal: return lang::virt_register(Op::VirtSignal);
    case ExprKind::VirtClearIpi: return lang::virt_register(Op::VirtClearIpi);
    case ExprKind::VirtCompare: return lang::virt_register(Op::VirtCompare);
    default: return nullptr;
    }
}
// A left fold keeps the first binary expression in args[0] for normal
// bidirectional inference. steps[i] combines the result with args[i+1].
// PrefixChain instead applies every step to args[0], from inside out.
struct BinaryStep {
    ExprKind kind;
    Span span;
    friend bool operator==(const BinaryStep&,const BinaryStep&)=default;
};
inline ExprKind chain_family(ExprKind kind) {
    switch (kind) {
    case ExprKind::Add: case ExprKind::Sub: return ExprKind::Add;
    case ExprKind::Mul: case ExprKind::FloorDiv: case ExprKind::FloatDiv: case ExprKind::Mod: return ExprKind::Mul;
    case ExprKind::Shl: case ExprKind::Shr: return ExprKind::Shl;
    case ExprKind::BitAnd: case ExprKind::BitOr: case ExprKind::BitXor:
    case ExprKind::And: case ExprKind::Or: return kind;
    default: return ExprKind::Literal; // not a left-associative operator
    }
}
// Source locations belong to the expression. Its resolved type arguments
// may be shared by copies of a template and by unrelated call sites.
class TypeArguments {
    std::shared_ptr<const std::vector<Type>> values_;
public:
    TypeArguments()=default;
    TypeArguments(std::vector<Type> values) {
        if (!values.empty()) values_=std::make_shared<const std::vector<Type>>(std::move(values));
    }
    TypeArguments(std::initializer_list<Type> values):TypeArguments(std::vector<Type>(values)) {}
    const std::vector<Type>& values() const {
        static const std::vector<Type> empty;
        return values_?*values_:empty;
    }
    std::weak_ptr<const std::vector<Type>> storage() const { return values_; }
    bool empty() const { return !values_; }
    std::size_t size() const { return values().size(); }
    const Type& operator[](std::size_t i) const { return values()[i]; }
    const Type& front() const { return values().front(); }
    const Type& at(std::size_t i) const { return values().at(i); }
    auto begin() const { return values().begin(); }
    auto end() const { return values().end(); }
    void clear() { values_.reset(); }
    friend bool operator==(const TypeArguments& a,const TypeArguments& b) {
        return a.values_==b.values_ || a.values()==b.values();
    }
};
struct LambdaParameter {
    std::string name;
    Span span;
    std::optional<Type> annotation{};
    friend bool operator==(const LambdaParameter&,const LambdaParameter&)=default;
};
struct Expr {
    ExprKind kind;
    std::vector<Expr> args;
    std::string name; // identifier, or preserved spelling of FloatLiteral
    std::optional<Value> literal;
    Span span;
    std::optional<Type> target{}; // Cast or explicitly specialized Array constructor
    // Explicit source order. Empty label = positional call argument.
    // TaskScope labels are handle names with the span of their join.
    std::vector<std::string> labels{};
    std::vector<Span> label_spans{};
    TypeArguments specialization{}; // explicit ::[types], normalized before resolution
    TypeArguments owner_specialization{}; // Type::[args].associated(...), separate from method arguments
    std::uint8_t slice_mask{}; // explicit start/stop/step slots for Slice
    ParameterMode argument_mode{ParameterMode::Value}; // explicit call-site modifier only
    std::vector<LambdaParameter> lambda_parameters{};
    TaskJoins joins{};
    std::vector<BinaryStep> steps{};
    // Final identifier of a source call, before lowering or specialization.
    // Keep the full expression span for diagnostics about the entire call.
    std::uint64_t callee_begin{UINT64_MAX};
    // A pipeline flattens m.Type.method into one path. Lookup checks Type
    // before resolving method, and whitespace around dots is significant here.
    std::uint64_t module_member_begin{UINT64_MAX};
    // Explicit argument keyword, including a mode before a pipeline stage.
    std::uint64_t argument_mode_begin{UINT64_MAX};
    Span module_member_span() const {
        if (module_member_begin==UINT64_MAX) return callee_span();
        const auto first=name.find('.');
        if (first==name.npos) return span;
        const auto member=std::string_view(name).substr(first+1);
        const auto length=member.substr(0,member.find('.')).size();
        return {span.file,module_member_begin,module_member_begin+length};
    }
    Span callee_span() const {
        if (callee_begin==UINT64_MAX || name.empty() || name.front()=='<') return span;
        const auto dot=name.rfind('.');
        const auto length=dot==name.npos?name.size():name.size()-dot-1;
        return {span.file,callee_begin,callee_begin+length};
    }
    friend bool operator==(const Expr&, const Expr&) = default;
};
enum class StmtKind {
    Val, Var, Assign, AddAssign, SubAssign, MulAssign,
    Return, If, While, For, Scope, Break, Continue, Evaluate, Ignore,
    FloorDivAssign, ModAssign, BitAndAssign, BitOrAssign, BitXorAssign, ShlAssign, ShrAssign, Match, Assert, Defer, FloatDivAssign, LocalBlock, PowerAssign
};
inline std::optional<ExprKind> compound_operation(StmtKind kind) {
    switch (kind) {
    case StmtKind::AddAssign: return ExprKind::Add;
    case StmtKind::SubAssign: return ExprKind::Sub;
    case StmtKind::PowerAssign: return ExprKind::Power;
    case StmtKind::MulAssign: return ExprKind::Mul;
    case StmtKind::FloatDivAssign: return ExprKind::FloatDiv;
    case StmtKind::FloorDivAssign: return ExprKind::FloorDiv;
    case StmtKind::ModAssign: return ExprKind::Mod;
    case StmtKind::BitAndAssign: return ExprKind::BitAnd;
    case StmtKind::BitOrAssign: return ExprKind::BitOr;
    case StmtKind::BitXorAssign: return ExprKind::BitXor;
    case StmtKind::ShlAssign: return ExprKind::Shl;
    case StmtKind::ShrAssign: return ExprKind::Shr;
    default: return {};
    }
}
struct BindingPattern {
    // Nonempty name for a leaf ("_" discards). A struct pattern may
    // have no explicit children when it ends in a rest wildcard.
    std::string name;
    std::vector<BindingPattern> elements;
    Span span;
    std::string constructor{};
    std::vector<std::string> labels{};
    std::vector<Span> label_spans{};
    std::optional<Span> rest{};
    friend bool operator==(const BindingPattern&,const BindingPattern&)=default;
};
enum class PatternKind { Wildcard, Capture, Literal, Constructor, Tuple, Record, Alternative, Product, Value, Sequence };
// An unspellable constructor for the outer Option in a for-from loop.
inline constexpr std::string_view pull_some_pattern="<for from Some>";
struct MatchPattern {
    PatternKind kind;
    std::string name;
    std::optional<Value> literal;
    std::vector<MatchPattern> children;
    std::vector<std::string> labels;
    std::vector<Span> label_spans;
    bool rest{};
    bool has_payload{};
    Span span;
    std::optional<std::size_t> gap{}; // number of elements before *_
    std::optional<Span> rest_span{}; // *_ or a named sequence rest
    friend bool operator==(const MatchPattern&,const MatchPattern&)=default;
};
enum class MatchMode { Statement, Return, Val, Var, Assign, Ignore, Assert };
struct MatchCase;
struct TargetAccess {
    std::string field; // nonempty for field, empty for index expression
    std::optional<Expr> index;
    Span span;
    friend bool operator==(const TargetAccess&,const TargetAccess&)=default;
};
struct Stmt {
    StmtKind kind;
    std::string name;
    std::optional<Type> annotation;
    std::vector<Expr> expressions;
    std::vector<Stmt> body;
    std::vector<Stmt> alternate;
    Span span;
    std::optional<BindingPattern> pattern{}; // val/var or immutable for pattern
    std::vector<TargetAccess> target_path{}; // ordered field/index path after root local
    MatchMode match_mode{MatchMode::Statement};
    std::vector<MatchCase> cases; // complete type only after MatchCase; no eager default init
    std::string diagnostic{}; // static assertion message; full Text expressions pending
    StmtKind match_assignment{StmtKind::Assign};
    friend bool operator==(const Stmt&, const Stmt&) = default;
};
struct MatchCase {
    MatchPattern pattern;
    std::optional<Expr> guard;
    std::vector<Stmt> body;
    Span span;
    bool implicit_loop_fallback{}; // fallback of while/for case, never an explicit discard
    friend bool operator==(const MatchCase&,const MatchCase&)=default;
};
struct Parameter {
    std::string name;
    Type type;
    Span span;
    ParameterMode mode{ParameterMode::Value};
    friend bool operator==(const Parameter&, const Parameter&) = default;
};
struct InterfaceRef {
    std::string name;
    Span span;
    std::vector<Type> arguments{};
    friend bool operator==(const InterfaceRef&,const InterfaceRef&)=default;
};
struct GenericParameter {
    std::string name;
    Span span;
    std::vector<InterfaceRef> constraints{};
    bool array_length{};
    friend bool operator==(const GenericParameter&, const GenericParameter&) = default;
};
struct ContractClause {
    Expr condition;
    Span span;
    friend bool operator==(const ContractClause&,const ContractClause&)=default;
};
struct LoadPolicy {
    enum class Kind { OneShot, Cold, Hot };
    Kind kind;
    std::int64_t idle_ms{};
    friend bool operator==(const LoadPolicy&,const LoadPolicy&)=default;
};
// REPL generic names have no runtime representation. Only the concrete
// prefix is fixed. Each use specializes the current declaration separately.
struct CellAlias {
    std::string name,target,spelling;
    TypeArguments prefix;
    Span span;
    std::vector<std::string> parameters;
    friend bool operator==(const CellAlias&,const CellAlias&)=default;
};
struct Definition {
    std::string name;
    std::vector<Parameter> parameters;
    Type result;
    std::vector<Stmt> body;
    Span span;
    std::vector<GenericParameter> generic_parameters{};
    bool receiver{};
    std::size_t owner_parameters{}; // leading generic parameters inferred from owner type
    std::optional<Type> owner_target{}; // symbolic generic method owner
    std::vector<ContractClause> preconditions{};
    std::vector<ContractClause> postconditions{};
    std::optional<EffectMask> effect_upper{};
    Span effect_span{};
    std::optional<Span> entry_attribute{};
    bool implicit_script{};
    // Present on the synthetic REPL function. Value parameters restore
    // session bindings, including mutability, without an inout call ABI.
    std::optional<std::vector<bool>> cell_mutability{};
    std::string contract_domain{};
    bool imported_entry{};
    std::optional<Span> source_extent{}; // parser-owned range for location-only cache reuse
    std::optional<LoadPolicy> load_policy{};
    enum class DataDerivation {
        None, Encode, Decode, DecodeRequest, EncodeRequest, Document, UpdateRequest,
        CsvRequest, CsvHeader, CsvRow, CsvCell, CsvWriteRequest, CsvNames, CsvValues
    };
    DataDerivation derive_data{}; // compiler-owned std.json and std.csv templates only
    // Expanded Input loans: index parameter -> (source parameter, logical type).
    // The step immediately follows the source in the physical signature.
    std::map<std::size_t,std::pair<std::size_t,Type>> numbered_parameters{};
    bool resource_close{}; // terminal receiver method of a resource
    std::map<std::size_t,Expr> parameter_defaults{};
    bool explicitly_public{}; // retain the author’s marker for reader suggestions
    std::vector<CellAlias> cell_aliases{};
    bool infer_header_limits{}; // generated decoder awaiting resolved field types
    std::map<std::string,std::uint32_t> length_values{}; // specialized compile-time constants
    friend bool operator==(const Definition&, const Definition&) = default;
};

struct FieldDefinition {
    std::string name;
    Type type;
    bool mutable_field{};
    Span span;
    std::optional<std::string> wire_name{};
    std::optional<Expr> initializer{};
    bool module_only{};
};
struct BinarySelector {
    std::size_t root; // Index of an earlier mandatory field in this declaration.
    std::string path;
    std::optional<std::uint64_t> expected; // @when only
    Span span;
};
struct HeaderLayout;
struct StructureDefinition {
    std::string name;
    std::vector<FieldDefinition> fields;
    Span span;
    std::vector<GenericParameter> generic_parameters{};
    std::vector<ContractClause> invariants{};
    bool serialize{};
    bool noncopyable{};
    bool resource{};
    bool deserialize{};
    bool strict_deserialize{};
    // Canonical BinaryHeader attributes, in wire order. Empty without the derive.
    std::vector<std::string> binary_layout{};
    std::vector<BinarySelector> binary_selectors{};
    std::vector<std::size_t> binary_switches{};
    bool binary_rest{};
    std::vector<std::size_t> binary_sized_children{};
    std::shared_ptr<const HeaderLayout> header_layout{};
};
struct VariantDefinition {
    std::string name;
    std::vector<FieldDefinition> fields;
    Span span;
};
struct EnumDefinition {
    std::string name;
    std::vector<VariantDefinition> variants;
    Span span;
    std::vector<GenericParameter> generic_parameters{};
};
struct InterfaceDefinition {
    std::string name;
    std::vector<InterfaceRef> parents;
    std::vector<Definition> methods; // signatures only
    Span span;
    std::vector<GenericParameter> generic_parameters{};
};
struct MethodGroup {
    Type target;
    std::optional<InterfaceRef> interface; // absent for extend
    std::vector<Definition> methods;
    Span span;
    std::vector<GenericParameter> generic_parameters{};
};
struct AliasDefinition {
    std::string name;
    Type underlying;
    bool distinct{};
    std::optional<Expr> constraint{};
    Span span;
    Span constraint_span{};
    std::vector<GenericParameter> generic_parameters{};
};
struct ModuleSymbol {
    std::string identity;
    bool exported{};
    Span span;
    friend bool operator==(const ModuleSymbol&,const ModuleSymbol&)=default;
};
std::string module_identity(std::string_view module,std::string_view member);
struct FileNamespace {
    std::string module;
    std::map<std::string,std::string,std::less<>> direct;
    std::map<std::string,std::string,std::less<>> qualifiers;
    friend bool operator==(const FileNamespace&,const FileNamespace&)=default;
};
struct SourceNamespaces {
    std::map<std::string,FileNamespace,std::less<>> files;
    std::map<std::string,std::map<std::string,ModuleSymbol,std::less<>>,std::less<>> modules;
    // Interactive imports are append-only until reset. Each retained cell
    // sees a prefix of one table, without copying all aliases per cell.
    FileNamespace interactive{};
    std::map<std::string,std::size_t,std::less<>> cell_limits{},import_positions{};
    const FileNamespace* file(std::string_view path) const;
    std::string lookup(std::string_view name,const Span& at) const;
    friend bool operator==(const SourceNamespaces&,const SourceNamespaces&)=default;
};
struct Constant {
    std::string name;
    std::optional<Type> annotation;
    Expr initializer;
    Span span;
    std::optional<Stmt> block{};
    std::optional<Span> source_extent{}; // full declaration, independent of the name's diagnostic span
};
struct Program {
    Program()=default;
    std::vector<Definition> functions;
    std::vector<StructureDefinition> structures;
    std::vector<EnumDefinition> enums;
    std::vector<InterfaceDefinition> interfaces;
    std::vector<MethodGroup> method_groups;
    std::vector<AliasDefinition> aliases;
    std::vector<Constant> constants;
    // Private compile-time expressions, never exported or offered in completion.
    std::vector<Constant> array_lengths;
    std::vector<Stmt> script_body;
    std::optional<Span> script_span; // present even for an empty pass statement
    std::shared_ptr<const SourceNamespaces> namespaces;
};

bool local_extension_target(const Type& target);
std::string_view core_methods_source();
const Program& core_methods_program();

struct BoolCopy {
    std::size_t destination,source; // declaration order
    friend bool operator==(const BoolCopy&,const BoolCopy&)=default;
};
struct Signature {
    std::vector<Type> parameters;
    Type result;
    std::vector<std::string> names{};
    bool constructor{};
    std::optional<std::uint32_t> variant{};
    std::string enum_owner{}; // compact constructor reference to a retained nominal/template contract
    std::vector<std::string> type_parameters{}; // generic function or owner contract
    bool missing{}; // negative lookup dependency, never a callable
    std::vector<std::vector<Type>> constraints{}; // normalized Named interface references, indexed by generic parameter
    bool receiver{}; // method function with a bound self parameter
    std::size_t owner_parameters{};
    std::optional<Type> owner_target{};
    // Source-independent contract expressions, in declaration order.
    std::vector<Expr> preconditions{};
    std::vector<Expr> postconditions{};
    bool fallible_constructor{}; // generated type namespace try_create
    std::vector<ParameterMode> modes{}; // empty = all ordinary values
    std::optional<EffectMask> effect_upper{};
    std::string contract_domain{}; // scopes text-based comparison of free names
    bool resource_marker{}; // ownership metadata on the noncopyable key
    std::optional<Value> constant{}; // folded module value, never a callable
    std::string field_reader{}; // diagnostic metadata for a module-only field
    bool immediate_callback{}; // std.result.run invokes its nullary argument exactly once
    std::optional<BoolCopy> bool_copy{}; // single assignment to an inout Bool
    ParameterMode mode(std::size_t position) const {return modes.empty()?ParameterMode::Value:modes.at(position);}
    std::size_t length_parameters{}; // trailing inferred Array dimensions
    friend bool operator==(const Signature&, const Signature&) = default;
};
// Ordered for reproducible dependency inventories and diagnostics.
using Signatures = std::map<std::string, Signature>;
// (source file, spelling) -> identity, including unchanged fallback names.
using NameLookups = std::map<std::pair<std::string,std::string>,std::string>;
struct SpecializationRequest {
    std::string function;
    TypeArguments arguments;
    Span span;
    // Concrete local IDs survive cache replay. Interpret them against
    // this build's symbolic templates only after accepting the call.
    struct Flow {
        std::optional<std::uint32_t> local; // absent for an explicit local type annotation
        std::size_t parameter;
        bool wrapped;
        std::optional<Span> initializer{};
    };
    std::shared_ptr<const std::string> caller{};
    std::vector<Flow> flows{};
    bool explicit_types{};
};
using Specializations = std::map<std::string, SpecializationRequest>;
struct Limits;
using EffectRequirements=std::map<std::pair<std::string,EffectMask>,Span>;
struct GenericEffectRequirement {
    // Symbolic arguments of the selected method family in an explicit
    // generic implementation. Check each matching concrete instance.
    std::vector<Type> argument_patterns;
    std::size_t parameters{};
    std::vector<std::vector<Type>> constraints;
    EffectMask upper{};
    Span span;
};
struct SerializedField {
    std::string key;
    Span span;
};
struct SerializationSchema {
    Span declaration;
    std::vector<SerializedField> fields;
    bool strict{};
};
using SerializationSchemas=std::map<std::string,SerializationSchema>;
struct PreparedProgram {
    std::vector<Definition> functions; // concrete definitions and discovered instances
    Signatures signatures;
    std::map<std::string, Definition> templates{};
    Specializations instantiated{};
    SerializationSchemas serialized_fields{};
    SerializationSchemas deserialized_fields{};
    std::size_t specialization_nodes{};
    std::size_t conformance_work{};
    EffectRequirements effect_requirements{};
    std::map<std::string,std::vector<GenericEffectRequirement>> generic_effect_requirements{};
    std::shared_ptr<const SourceNamespaces> namespaces{};
    std::set<std::string> exported_inference{}; // includes methods of exported owners
    // A cached caller and a freshly checked caller can supply equal
    // arguments from two independent immutable allocation sets.
    using ArgumentStorage=std::weak_ptr<const std::vector<Type>>;
    std::map<ArgumentStorage,ArgumentStorage,std::owner_less<ArgumentStorage>> equal_arguments{};
    std::map<std::string,EffectMask> callback_bounds{};
    void request(Specializations pending, const Limits& limits);
    std::vector<EffectRequirement> take_effect_requirements();
};
using LocalId = std::uint32_t;
// Source syntax is confined to borrow parameters. The nominal carrier
// cannot be constructed by a source record or a tuple.
inline Type byte_range_type() {
    return Type::structure("$ByteRange",{"owner","begin","length"},
                           {Type::bytes(),Type::natural(64),Type::natural(64)});
}
inline bool is_byte_range(const Type& type) {
    return type.kind==TypeKind::Struct && type.nominal=="$ByteRange";
}
struct ViewBounds {
    LocalId begin,length;
    // Lists have dynamic length. A fixed array may yield several lengths
    // when alternatives bind different portions of the same array type.
    std::vector<std::uint32_t> extents{};
};
struct Local {
    std::string name;
    Type type;
    bool mutable_binding;
    Span span;
    bool iteration_tail{}; // analysis-only unvisited Result obligation
    std::optional<ViewBounds> view{};
    bool temporary{}; // discard on nonlocal exit unless the destination needs it
    bool cell_write{}; // a persisted REPL input may be updated through this root
};
constexpr bool line_stream(ExprKind k) {return k==ExprKind::StdinLines || k==ExprKind::FileLines;}
constexpr bool stdin_chunks(ExprKind k) {return k==ExprKind::StdinLines || k==ExprKind::StdinChunks || k==ExprKind::StdinTextChunks;}
constexpr bool binary_chunks(ExprKind k) {return k==ExprKind::StdinChunks || k==ExprKind::FilesChunks;}
constexpr bool stream_chunks(ExprKind k) {return line_stream(k) || stdin_chunks(k) || k==ExprKind::FilesChunks || k==ExprKind::FilesTextChunks;}
struct Expression {
    ExprKind kind;
    Type type;
    std::vector<Expression> args;
    std::optional<LocalId> local;
    std::string callee;
    std::optional<Value> literal;
    Span span;
    std::optional<std::uint32_t> index{}; // projection, relative reader depth or propagated error tag
    // Parameter/field order -> source argument index. Evaluation always uses args order.
    std::vector<std::uint32_t> order{};
    // Resolved argument access modes, in source evaluation order.
    std::vector<ParameterMode> argument_modes{};
    // Only on synthesized default expressions. Positions in the enclosing
    // call in evaluation order, before permutation into declaration order.
    std::vector<std::uint32_t> initializer_inputs{};
    TaskJoins joins{};
    std::vector<BinaryStep> steps{};
    // Index in source evaluation order, independent of the timeout position.
    std::optional<unsigned> line_limit_arg{};
    ParameterMode mode(std::size_t position) const {return argument_modes.empty()?ParameterMode::Value:argument_modes.at(position);}
};
struct ResolvedPattern {
    Type type;
    std::optional<LocalId> local;
    std::vector<ResolvedPattern> elements;
    Span span;
};
struct TypedPattern {
    PatternKind kind;
    Type type;
    std::string name;
    std::optional<LocalId> local;
    std::optional<Value> literal;
    std::optional<std::uint32_t> variant;
    std::vector<TypedPattern> children;
    std::vector<std::uint32_t> indices;
    Span span;
    std::optional<std::size_t> gap{}; // number of elements before *_
    // Coverage only. Lowering still visits the original choices and binds captures.
    bool exhaustive_choices{};
    // Explicit, binding-free Ok(_) | Err(_) in either order.
    bool discard_all_tags{};
    // Only the explicit sequence elements. A rest still needs its own proof.
    bool explicit_results_handled{};
};
struct TypedCase;
struct ResolvedAccess {
    std::optional<std::uint32_t> field;
    std::optional<Expression> index;
    Span span;
};
struct FallibleCleanup {
    std::optional<std::uint32_t> error_variant;
    Type boundary; // nearest function or local return target
    std::optional<LocalId> result{}; // pending Result on normal block completion
};
struct Statement {
    StmtKind kind;
    std::optional<LocalId> local;
    std::vector<Expression> expressions;
    std::vector<Statement> body;
    std::vector<Statement> alternate;
    Span span;
    std::optional<ResolvedPattern> pattern{};
    std::vector<ResolvedAccess> target_path{};
    MatchMode match_mode{MatchMode::Statement};
    bool exhaustive{};
    std::optional<Type> match_result{};
    std::optional<ExprKind> match_compound{};
    std::vector<TypedCase> cases; // complete type only after TypedCase; no eager default init
    std::string diagnostic{};
    std::optional<LocalId> remaining{}; // hidden must-use obligation for unvisited for elements
    std::optional<LocalId> iterator_cursor{};
    std::optional<std::pair<LocalId,LocalId>> numbering{}; // shared (index, step) for a scoped enumeration
    std::optional<FallibleCleanup> fallible_cleanup{};
    std::optional<LocalId> scope_result{}; // final match temporary owned by the enclosing frame
    bool endless_while{}; // literal true with no reachable break targeting this loop
    std::optional<Expression> iterator_next{}; // Iterator returns Option[(Item, Cursor)], Input returns Option[Item]
};
struct TypedCase {
    TypedPattern pattern;
    std::optional<Expression> guard;
    std::vector<Statement> body;
    std::optional<Expression> value;
    std::vector<LocalId> captures;
    Span span;
};
struct ResolvedContract {
    Expression condition;
    Span span;
};
struct CellOutput {
    std::vector<CellAlias> aliases;
    std::vector<LocalId> bindings;
    std::optional<Expression> display;
};
struct ResolvedFunction {
    std::string name;
    Signature signature;
    std::vector<Local> locals; // IDs are indices; parameters first
    std::vector<Statement> body;
    Signatures dependencies; // only signatures actually read during resolution
    Span span;
    Specializations specializations{};
    std::vector<ResolvedContract> preconditions{};
    std::vector<ResolvedContract> postconditions{};
    std::optional<LocalId> contract_result{};
    Span effect_span{};
    std::optional<Span> entry_attribute{};
    bool implicit_script{};
    std::vector<EffectRequirement> reference_effects{};
    std::size_t capture_count{};
    std::size_t nested_count{};
    std::vector<ResolvedFunction> nested{};
    std::optional<CellOutput> cell_output{};
    bool imported_entry{};
    NameLookups name_lookups{};
    // Generated field helpers usable by literal packing. An absent value
    // inside the map means the helper returns its sole borrowed input.
    std::map<std::string,std::optional<Value>> packed_defaults{};
    std::vector<std::pair<LocalId,LocalId>> range_parameters{}; // carrier -> bounded owner
};
struct Limits {
    VerifyLimits mir;
    std::size_t nesting{256};
    std::size_t specializations{SIZE_MAX}; // optional count quota, independent of expansion work
    std::size_t specialization_nodes{1000000};
    std::size_t interface_nodes{1000000};
    std::size_t interface_checks{SIZE_MAX}; // optional work quota, independent of live contract storage
    std::size_t cleanup_expansion{1000000}; // additional cleanup lowering work per function
};

Signatures collect_signatures(const std::vector<Definition>& definitions, Limits limits = {});
void validate_cell_prefix(const Program& prefix,std::map<std::string,Span> bindings);
// Optional REPL metadata. Alias chains share the resolver's immutable types.
Type alias_help_type(const Type& resolved,const AliasDefinition& alias);
struct ReplTypes {
    std::map<std::string,std::shared_ptr<const Type>,std::less<>> aliases;
    struct Requirement {
        std::shared_ptr<const Signature> schema;
        std::optional<EffectMask> effects;
        Span site;
    };
    using Requirements=std::map<std::string,Requirement,std::less<>>;
    std::map<std::string,Requirements,std::less<>> interfaces;
};
std::string interface_help_type(const Type& type,const InterfaceDefinition& owner);
PreparedProgram prepare(const Program& program,Limits limits={},std::span<const Parameter> retained={},
                        ReplTypes* repl=nullptr);
ResolvedFunction resolve(const Definition& definition, const Signatures& signatures, Limits limits = {});
ResolvedFunction resolve_instance(const PreparedProgram& program,std::size_t index,Limits limits={});
// Internal compiler stage: input is the result of resolve(), not arbitrary
// untrusted serialized HIR. Backends still require VerifiedModule.
Function lower(const ResolvedFunction& function,std::size_t cleanup_expansion=1000000);
void lower_bundle(const ResolvedFunction& function,std::vector<Function>& output,std::size_t cleanup_expansion=1000000);
VerifiedModule compile(const std::vector<Definition>& definitions, Limits limits = {});
VerifiedModule compile(const Program& program,Limits limits={});
// Release source definitions between type resolution and MIR lowering.
VerifiedModule compile_owned(Program program,Limits limits={});
} // namespace lang::hir
