#pragma once
#include "lang/call_trace.hpp"
#include "lang/interpreter.hpp"
#include "lang/native.hpp"

namespace lang::detail {
enum class ResultBuffer { Caller, Jit };
inline constexpr std::uint64_t host_wire_limit=128ull*1024*1024;
extern "C" std::uint8_t* new_lang_jit_result(void* context,std::uint64_t size) noexcept;
NativeEntry describe_native_entry(const Function&,bool process=false);
const char* native_entry_symbol(const NativeEntry&);
Value execute_native(const NativeEntry&,void* address,const std::vector<Value>&,
                     ExecutionLimits,ExecutionMetrics*,const new_lang_console_sink*,
                     std::optional<std::uint64_t> jit_limit,
                     const new_lang_process_site* artifact_entry=nullptr,
                     std::span<const new_lang_process_site> artifact_sites={},TraceExchange exchange=nullptr);
}
