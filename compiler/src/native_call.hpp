#pragma once
#include "lang/call_trace.hpp"
#include "lang/interpreter.hpp"
#include "lang/native.hpp"

namespace lang::detail {
enum class ResultBuffer { Caller, GuardedCaller, Jit, ProfiledProcess, BareStack };
// The embedding runtime must supply syntrel_stack_floor for guarded calls.
NativeObject emit_guarded_object(const VerifiedModule&,std::string_view,const NativeOptions&);
inline constexpr std::uint64_t host_wire_limit=128ull*1024*1024;
extern "C" std::uint8_t* syntrel_jit_result(void* context,std::uint64_t size) noexcept;
ProcessObject emit_profiled_process(const VerifiedModule&,const NativeOptions&,ProcessSource);
std::uint64_t minimum_wire_bytes(const Type&);
NativeEntry describe_native_entry(const Function&,bool process=false);
const char* native_entry_symbol(const NativeEntry&);
Value execute_native(const NativeEntry&,void* address,const std::vector<Value>&,
                     ExecutionLimits,ExecutionMetrics*,const syntrel_console_sink*,
                     std::optional<std::uint64_t> jit_limit,
                     const syntrel_process_site* artifact_entry=nullptr,
                     std::span<const syntrel_process_site> artifact_sites={},TraceExchange exchange=nullptr);
}
