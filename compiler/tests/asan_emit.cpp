// Test-only host emitter. Instrument after the production O0/O2 pipeline,
// before instruction selection and the final stack frame measurements.
#include "../src/native_internal.hpp"
#include "lang/frontend.hpp"
#include "lang/hir.hpp"
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <fstream>
#include <iostream>

int main(int argc,char** argv) try {
    if (argc!=4) return 2;
    std::ifstream input(argv[1]);
    if (!input) return 2;
    std::string source(std::istreambuf_iterator<char>{input},{});
    auto verified=lang::hir::compile(lang::frontend::parse(source,argv[1]));
    lang::NativeOptions options;
    options.process_limits=lang::ExecutionLimits::application();
    if (std::string_view(argv[2])=="O0") options.optimization=lang::NativeOptimization::O0;
    else if (std::string_view(argv[2])!="O2") return 2;
    auto generated=lang::detail::prepare_standalone(verified,options,{argv[1],source});
    auto& module=*generated.module;
    for (auto& f:module)
        if (!f.isDeclaration()) f.addFnAttr(llvm::Attribute::SanitizeAddress);
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager cgscc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(generated.target.get());
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(cgscc);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops,functions,cgscc,modules);
    llvm::ModulePassManager pipeline;
    pipeline.addPass(llvm::AddressSanitizerPass(llvm::AddressSanitizerOptions{}));
    pipeline.run(module,modules);
    if (llvm::verifyModule(module,&llvm::errs())) return 1;
    auto bytes=lang::detail::native_object_bytes(generated);
    std::ofstream out(argv[3],std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    out.close();
    return out?0:1;
} catch (const std::exception& error) {
    std::cerr<<error.what()<<'\n';
    return 1;
}
