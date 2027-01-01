#pragma once
#include "lang/mir.hpp"
#include "lang/native_abi.h"
#include "lang/bundle_abi.h"
#include <array>
#include <limits>
#include <memory>
#include <span>

namespace lang {
enum class NativeOptimization { O0, O2 };
struct NativeOptions {
    std::string target; // empty = host target
    NativeOptimization optimization{NativeOptimization::O2};
    // Current machine-code lowering budget. Verified MIR may have a wider
    // interpreter-only integer width; fail diagnostically before LLVM.
    unsigned integer_bits{4096};
    // Embedded only in process entry wrappers. Packed calls pass their
    // budget at invocation time, including calls from the REPL.
    ExecutionLimits process_limits{};
    // Only the JIT process host and executable launcher supply this hook.
    // Raw process objects must link without a diagnostic runtime.
    bool failure_details{};
    bool reserve_list_growth{}; // Lazy capacity hints for exclusive range appends.
    bool reserve_blob_growth{}; // Fixed backing for a linear Text/Bytes recurrence.
    friend bool operator==(const NativeOptions&,const NativeOptions&)=default;
};
struct NativeSite {
    Span span;
    std::string function;
    // Arithmetic failure sites carry the operand's fixed-width type.
    std::optional<Type> arithmetic;
    std::string diagnostic{};
    // Source hints for list updates and computed index arguments.
    std::vector<RelatedSpan> list_notes{};
    std::size_t nonlocal_count{};
    std::span<const RelatedSpan> list_hints(bool nonlocal) const {
        std::span<const RelatedSpan> all=list_notes;
        return nonlocal?all.last(nonlocal_count):all.first(all.size()-nonlocal_count);
    }
    friend bool operator==(const NativeSite&, const NativeSite&) = default;
};
struct NativeEntry {
    std::string name;
    Span span;
    std::vector<Type> parameters;
    Type result;
    std::uint64_t args_bytes{};
    std::uint64_t result_bytes{};
    std::vector<NativeSite> sites;
    bool bigint_runtime{}; // selects syntrel_entry_big if no blob runtime
    bool blob_runtime{}; // selects syntrel_entry_values if no List runtime
    bool list_runtime{}; // selects syntrel_entry_lists if no console runtime
    bool io_runtime{}; // selects syntrel_entry_io
    bool float_runtime{},files_runtime{},capture_runtime{},task_runtime{},tcp_runtime{};
    friend bool operator==(const NativeEntry&, const NativeEntry&) = default;
};
struct NativeIR {
    std::string target;
    NativeEntry entry;
    std::string text;
};
struct NativeStackFrame {
    std::string function;
    std::uint64_t bytes;
    bool estimated;
};
struct NativeObject {
    std::string target;
    NativeEntry entry;
    std::vector<std::uint8_t> object;
    // Empty for the default ABI export. Otherwise the undecorated linker name.
    std::string export_symbol{};
    std::uint64_t stack_frame_bytes{};
    std::size_t removed_indices{};
    // Guarded RV64 entry, including guard slack. Zero means unknown.
    std::uint64_t stack_reserve_bytes{};
    std::uint64_t stack_machine_depth{};
    std::uint64_t stack_path_bytes{};
    std::vector<NativeStackFrame> stack_path{};
    bool stack_path_from_ir{};
    std::string stack_unknown{};
    std::vector<std::string> stack_unknown_path{};
    std::size_t removed_arithmetic{},removed_shifts{};
};
// Conservative per-invocation limits. Throws E_STEP_BOUND if unknown.
struct StepBound {
    std::uint64_t steps;
    std::size_t call_depth;
};
StepBound step_bound(const VerifiedModule& module, std::string_view entry);
// Per-block MIR charges and direct call edges before LLVM optimization.
std::string step_graph(const VerifiedModule& module, std::string_view entry);
NativeIR emit_llvm_ir(const VerifiedModule& module, std::string_view entry, NativeOptions options = {});
// Undefined link symbols in a generated object, with platform decoration.
std::vector<std::string> object_imports(const NativeObject& object);
NativeObject emit_object(const VerifiedModule& module, std::string_view entry, NativeOptions options = {});
NativeObject emit_stack_object(const VerifiedModule& module, std::string_view entry, NativeOptions options,
                               std::optional<std::string_view> label = {});
NativeObject emit_named_object(const VerifiedModule& module, std::string_view entry, std::string_view label,
                               NativeOptions options = {});

// Transient library codegen probe. Internal calling convention, no packed
// entry or stable linkable ABI. Empty roots only validate the target.
std::vector<std::uint8_t> emit_library_probe(const VerifiedModule&,std::span<const std::string_view> roots,
                                             NativeOptions options={});

// An executable object uses a separate fixed process projection instead
// of NativeEntry's packed result ABI. Source is optional for line/column
// diagnostics; it is never required by the running executable.
struct ProcessSourceFile {std::string_view file,text;};
struct ProcessSource {
    std::string_view file,text;
    std::span<const ProcessSourceFile> dependencies{};
};
// Session builds separate the process wrapper from hidden function bodies.
struct FunctionObject {
    std::array<std::uint8_t,32> key;
    std::vector<std::uint8_t> bytes;
    std::vector<Type> descriptors;
    // Local site indices where lowering inserted a callee declaration
    // after a call/reference, in addition to the regular instruction site.
    std::vector<std::uint32_t> callee_sites;
    std::uint64_t stack_frame{};
};
struct ProcessObject {
    std::string target;
    bool bigint_runtime{},blob_runtime{},list_runtime{},io_runtime{};
    std::vector<std::uint8_t> object;
    bool float_runtime{},files_runtime{},capture_runtime{},task_runtime{},tcp_runtime{};
    std::vector<std::shared_ptr<const FunctionObject>> units{};
};
NativeObject emit_component_object(const VerifiedModule&,std::string_view entry,ProcessSource source={},bool trace=false);
ProcessObject emit_test_object(const VerifiedModule&,std::span<const std::string_view>,NativeOptions,ProcessSource);
ProcessObject emit_process_object(const VerifiedModule&,NativeOptions options={},ProcessSource source={});

struct ProcessProfile {std::string name,contract;};
ProcessObject emit_process_component(const VerifiedModule&,const ProcessProfile&,ProcessSource,
                                     syntrel_bundle_cpu cpu=SYNTREL_BUNDLE_GENERIC,bool trace=false);
ProcessObject emit_process_component(const VerifiedModule&,const ProcessProfile&,ProcessSource,
                                     syntrel_bundle_cpu cpu,const NativeOptions& options);
ProcessObject emit_bundle_index(std::span<const ProcessProfile>,syntrel_bundle_cpu cpu=SYNTREL_BUNDLE_GENERIC,
                                const NativeOptions& options={});
syntrel_bundle_cpu host_bundle_specialization();

struct ProcessObjectBuild {
    std::shared_ptr<const ProcessObject> artifact;
    bool reused{};
    std::size_t reused_functions{};
};
// One bounded, memory-only snapshot, possibly a subset of function bodies.
// Returned artifacts are always complete and can outlive
// the cache. Callers must serialize access to a cache instance.
class ProcessObjectCache {
public:
    explicit ProcessObjectCache(std::size_t byte_budget,bool separate_functions=false);
    ~ProcessObjectCache();
    ProcessObjectCache(const ProcessObjectCache&)=delete;
    ProcessObjectCache& operator=(const ProcessObjectCache&)=delete;
    ProcessObjectBuild compile(const VerifiedModule&,NativeOptions options={},ProcessSource source={});
    ProcessObjectBuild compile(const VerifiedModule&,NativeOptions,ProcessSource,bool profile);
    void clear();
    // Make room for a publication receipt without changing future budgets.
    void trim_to(std::size_t bytes);
    std::size_t charged_bytes() const;
private:
    struct Entry;
    std::unique_ptr<Entry> entry_;
    std::size_t byte_budget_;
    bool separate_functions_;
};

// Host helpers implementing the same prototype C ABI. They validate typed
// values before packing and decode statuses back to source diagnostics.
std::vector<std::uint8_t> pack_arguments(const NativeEntry& entry, const std::vector<Value>& arguments,
                                         std::uint64_t max_wire_bytes=128ull*1024*1024);
Value unpack_result(const NativeEntry& entry, std::span<const std::uint8_t> bytes);
std::uint64_t native_result_capacity(const NativeEntry& entry,unsigned bigint_bits=default_bigint_bits,
                                     std::uint64_t bigint_live_bytes=std::numeric_limits<std::uint64_t>::max(),
                                     std::uint64_t blob_bytes=default_blob_bytes,
                                     std::uint64_t blob_live_bytes=8*1024*1024,
                                     std::uint64_t list_elements=default_list_elements,
                                     std::uint64_t list_live_bytes=16*1024*1024);
[[noreturn]] void native_failure(const NativeEntry& entry, std::int32_t status, std::uint32_t site);
} // namespace lang
