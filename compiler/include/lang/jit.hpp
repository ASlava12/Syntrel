#pragma once
#include "lang/native.hpp"
#include "lang/interpreter.hpp"
#include <memory>

namespace lang {

struct JitLimits {
    // Page-padded linked graph segments (including finalize segments until
    // unload), not compiler heap/RSS. No persistent cache.
    std::uint64_t mapped_bytes{64*1024*1024};
    // Per packed result, capped by the host wire limit. Process entrypoints
    // return a fixed outcome and do not use a packed result.
    std::uint64_t result_bytes{128ull*1024*1024};
};
struct JitMemoryStats {
    std::uint64_t charged_bytes{};
    std::uint64_t peak_bytes{};
    std::uint64_t live_allocations{};
};

// One verified entry and its reachable machine code, owned by an ORC
// execution session. The object never exposes executable addresses.
// Calls are synchronous; destruction or move must not race execution.
class JitProgram {
public:
    static JitProgram compile(const VerifiedModule&,std::string_view entry,NativeOptions options={},JitLimits limits={});
    static JitProgram compile_process(const VerifiedModule&,NativeOptions options={},JitLimits limits={});
    static JitProgram compile_profiled_process(const VerifiedModule&,NativeOptions options={},JitLimits limits={});
    ~JitProgram();
    JitProgram(JitProgram&&) noexcept;
    JitProgram& operator=(JitProgram&&) noexcept;
    JitProgram(const JitProgram&)=delete;
    JitProgram& operator=(const JitProgram&)=delete;

    const NativeEntry& entry() const;
    JitMemoryStats memory() const;
    // Explicitly release all executable mappings owned by this program.
    // A running call (including its callbacks) rejects unload with E_JIT.
    // After successful unload metadata remains available and execution is rejected.
    JitMemoryStats unload();
    Value execute(const std::vector<Value>& arguments={},ExecutionLimits limits={},
                  ExecutionMetrics* metrics=nullptr,const syntrel_console_sink* sink=nullptr) const;
    syntrel_process_outcome execute_process(std::span<const uint8_t> packed_args,
                                            const syntrel_console_sink* sink=nullptr) const;
    // Counters from this invocation, including completed charges before a diagnostic.
    syntrel_process_outcome execute_process(std::span<const uint8_t> packed_args,
                                            const syntrel_console_sink* sink,ExecutionMetrics* metrics) const;
    syntrel_process_outcome execute_process(std::span<const uint8_t> packed_args,
                                            const syntrel_console_sink* sink,ExecutionMetrics* metrics,DataCosts* costs) const;
private:
    static JitProgram compile_impl(const VerifiedModule&,std::string_view,NativeOptions,JitLimits,bool process,bool profile=false);
    struct Impl;
    std::shared_ptr<Impl> impl_;
    explicit JitProgram(std::shared_ptr<Impl>);
};
} // namespace lang
