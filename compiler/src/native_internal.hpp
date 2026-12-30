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
PreparedNative prepare_process(const VerifiedModule&,const NativeOptions&,std::optional<ProcessSource> metadata=std::nullopt);
PreparedNative prepare_standalone(const VerifiedModule&,const NativeOptions&,ProcessSource);
} // namespace lang::detail
