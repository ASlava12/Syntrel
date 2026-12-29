// Test-only host emitter. Instrument after the production O0/O2 pipeline,
// before instruction selection and the final stack frame measurements.
#include "../src/native_internal.hpp"
#include "lang/frontend.hpp"
#include "lang/hir.hpp"
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Transforms/Instrumentation/ThreadSanitizer.h>
#include <llvm/IR/IRBuilder.h>
#include <fstream>
#include <iostream>

int main(int argc,char** argv) try {
    if (argc!=5) return 2;
    const std::string_view mode=argv[4];
    const bool control=mode=="tsan-control";
    if (!control && mode!="tsan" && mode!="asan") return 2;
    const bool thread=mode!="asan";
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
    if (control) {
        // A C++ write and an LLVM read in different sibling workers.
        // No probe is added to the programs checked for real races.
        auto* worker=module.getFunction("lang.task");
        if (!worker || worker->isDeclaration()) return 2;
        llvm::IRBuilder<> builder(&*worker->getEntryBlock().getFirstInsertionPt());
        auto* scratch=new llvm::GlobalVariable(module,builder.getInt32Ty(),false,
            llvm::GlobalValue::ExternalLinkage,nullptr,"syntrel_tsan_control");
        auto write=module.getOrInsertFunction("syntrel_tsan_control_write",builder.getVoidTy(),builder.getInt32Ty());
        builder.CreateCall(write,{worker->getArg(1)});
        builder.CreateLoad(builder.getInt32Ty(),scratch,true);
    }
    for (auto& f:module)
        if (!f.isDeclaration())
            f.addFnAttr(thread?llvm::Attribute::SanitizeThread:llvm::Attribute::SanitizeAddress);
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
    if (thread) {
        pipeline.addPass(llvm::ModuleThreadSanitizerPass());
        pipeline.addPass(llvm::createModuleToFunctionPassAdaptor(llvm::ThreadSanitizerPass()));
    } else pipeline.addPass(llvm::AddressSanitizerPass(llvm::AddressSanitizerOptions{}));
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
