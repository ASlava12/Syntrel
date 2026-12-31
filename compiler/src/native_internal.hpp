#pragma once
#include "native_call.hpp"
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>
#include <memory>
#include <unordered_map>

namespace lang::detail {
// Shared lowering input to AOT and ORC. Destruction order keeps the LLVM
// context alive until after its module. No IR text roundtrip or disk cache.
struct PreparedNative {
    std::unique_ptr<llvm::LLVMContext> context;
    std::unique_ptr<llvm::TargetMachine> target;
    std::unique_ptr<llvm::Module> module;
    NativeEntry entry;
    std::size_t removed_indices{};
    std::unordered_map<std::string,std::string> stack_names{};
};
std::vector<std::uint8_t> native_object_bytes(PreparedNative&);
PreparedNative prepare_native(const VerifiedModule&,std::string_view entry,const NativeOptions&,ResultBuffer=ResultBuffer::Caller);
// Private ORC entry. Optional outputs are big, blob, list peaks, list work and console bytes.
inline constexpr char jit_process_symbol[]="syntrel_jit_process_entry";
using JitProcess=int32_t (*)(const uint8_t*,uint64_t,syntrel_process_outcome*,uint32_t*,
                            const syntrel_console_sink*,uint64_t*,uint64_t*,uint64_t*,uint64_t*,uint64_t*);
enum class CostKind : uint32_t { None, Text, Bytes, Materialize, Reuse, Update, Shift, Detach, Compare, Workers };
PreparedNative prepare_jit_process(const VerifiedModule&,const NativeOptions&,bool profile);
PreparedNative prepare_standalone(const VerifiedModule&,const NativeOptions&,ProcessSource);
} // namespace lang::detail
