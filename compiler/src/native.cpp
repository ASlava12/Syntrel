#include "data_cost.hpp"
#include "inferred_errors.hpp"
#include "compiler_stack.hpp"
#include "lang/call_trace.hpp"
#include "iteration_site.hpp"
#include "lang/native.hpp"
#include "lang/native_status.hpp"
#include "mir_charge.hpp"
#include "native_body_key.hpp"
#include "native_internal.hpp"
#include "verified_checks.hpp"
#include "loop_visits.hpp"
#include "rv64_stack.hpp"
#include "finite_calls.hpp"
#include "native_call.hpp"
#include "object_targets.hpp"
#include "component_internal.hpp"
#include "lang/bigint_runtime.h"
#include "lang/bundle_abi.h"
#include "lang/float_runtime.h"
#include "lang/blob_runtime.h"
#include "lang/file_runtime.h"
#include "lang/child_process.h"
#include "lang/console_runtime.h"
#include "lang/list_runtime.h"
#include "lang/numeric.hpp"
#include "lang/sequence.hpp"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

#include <limits>
#include <algorithm>
#include <map>
#include <tuple>
#include <bit>
#include <memory>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace lang {
namespace {
unsigned width(const Type& t) { return t==Type::unit() || (t.is_storage_product() && !t.storage_count())?1:t.bits; }
std::uint64_t byte_count(const Type& t) { return detail::minimum_wire_bytes(t); }
[[noreturn]] void codegen_error(std::string message) { throw Diagnostic("E_CODEGEN",std::move(message)); }

void initialize_targets() {
    static const bool initialized=[] {
#ifdef SYNTREL_LLVM_ARM
        LLVMInitializeARMTargetInfo();
        LLVMInitializeARMTarget();
        LLVMInitializeARMTargetMC();
        LLVMInitializeARMAsmPrinter();
#endif
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
#ifdef SYNTREL_LLVM_MIPS
        LLVMInitializeMipsTargetInfo();
        LLVMInitializeMipsTarget();
        LLVMInitializeMipsTargetMC();
        LLVMInitializeMipsAsmPrinter();
#endif
#ifdef SYNTREL_LLVM_WEBASSEMBLY
        LLVMInitializeWebAssemblyTargetInfo();
        LLVMInitializeWebAssemblyTarget();
        LLVMInitializeWebAssemblyTargetMC();
        LLVMInitializeWebAssemblyAsmPrinter();
#endif
#ifdef SYNTREL_LLVM_RISCV
        LLVMInitializeRISCVTargetInfo();
        LLVMInitializeRISCVTarget();
        LLVMInitializeRISCVTargetMC();
        LLVMInitializeRISCVAsmPrinter();
        LLVMInitializeRISCVAsmParser();
#endif
#ifdef SYNTREL_LLVM_LOONGARCH
        LLVMInitializeLoongArchTargetInfo();
        LLVMInitializeLoongArchTarget();
        LLVMInitializeLoongArchTargetMC();
        LLVMInitializeLoongArchAsmPrinter();
#endif
#ifdef SYNTREL_LLVM_POWERPC
        LLVMInitializePowerPCTargetInfo();
        LLVMInitializePowerPCTarget();
        LLVMInitializePowerPCTargetMC();
        LLVMInitializePowerPCAsmPrinter();
#endif
#ifdef SYNTREL_LLVM_SYSTEMZ
        LLVMInitializeSystemZTargetInfo();
        LLVMInitializeSystemZTarget();
        LLVMInitializeSystemZTargetMC();
        LLVMInitializeSystemZAsmPrinter();
#endif
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        return true;
    }();
    (void)initialized;
}
enum class OutputABI { Host, Packed, Process };
std::unique_ptr<llvm::TargetMachine> machine(const NativeOptions& options,syntrel_bundle_cpu specialization,OutputABI abi) {
    const bool packed=abi==OutputABI::Packed;
    const bool portable=abi!=OutputABI::Host;
    initialize_targets();
    llvm::Triple triple(llvm::Triple::normalize(options.target.empty()?llvm::sys::getDefaultTargetTriple():options.target));
    const bool arm=triple.getArch()==llvm::Triple::aarch64;
    const bool ios=packed && triple.getOS()==llvm::Triple::IOS && triple.isOSBinFormatMachO()
        && (triple.isSimulatorEnvironment() || (arm && triple.getEnvironment()==llvm::Triple::UnknownEnvironment));
    const bool windows=portable && triple.isOSWindows() && triple.isOSBinFormatCOFF()
        && ((packed && triple.isWindowsMSVCEnvironment()) || triple.isWindowsGNUEnvironment());
    // Keep process support separate from the broader BSD and Solaris packed ABI.
    const bool openbsd_process=abi==OutputABI::Process && triple.str()=="x86_64-unknown-openbsd";
    const bool systemElf=(packed || openbsd_process) && (triple.isOSSolaris() || triple.isOSFreeBSD() || triple.isOSNetBSD() ||
        triple.isOSOpenBSD() || triple.isOSDragonFly()) &&
        std::ranges::any_of(objects::targets,[&](auto t){return t.triple==triple.str();});
    const bool plan9=packed && triple.getOSName()=="plan9" && triple.isOSBinFormatELF() &&
        std::ranges::any_of(objects::targets,[&](auto t){return t.triple==triple.str();});
    bool wasm=false;
#ifdef SYNTREL_LLVM_WEBASSEMBLY
    wasm=packed && (triple.str()=="wasm32-unknown-unknown" || triple.str()=="wasm32-unknown-wasi");
#endif
    bool arm32=false;
#ifdef SYNTREL_LLVM_ARM
    arm32=portable && triple.getArch()==llvm::Triple::arm &&
        triple.getSubArch()==llvm::Triple::ARMSubArch_v7 && triple.isOSBinFormatELF() &&
        (plan9 || systemElf || (triple.isOSLinux() && (triple.isAndroid() || triple.getEnvironment()==llvm::Triple::GNUEABIHF)));
#endif
    bool router=false;
#ifdef SYNTREL_LLVM_MIPS
    router=portable && triple.isMIPS32() && triple.isOSLinux() &&
        triple.getEnvironment()==llvm::Triple::GNU && triple.isOSBinFormatELF();
#endif
    const bool linuxElf=portable && triple.isOSLinux() && triple.isOSBinFormatELF();
    const bool x86=triple.getArch()==llvm::Triple::x86 && triple.getArchName()=="i686" &&
        (plan9 || systemElf || (linuxElf && (triple.getEnvironment()==llvm::Triple::GNU || triple.isAndroid())) ||
         (windows && triple.isWindowsGNUEnvironment()));
    bool aix=false;
    bool linux64=false;
#ifdef SYNTREL_LLVM_MIPS
    linux64=linuxElf && triple.isMIPS64() && triple.getEnvironment()==llvm::Triple::GNUABI64;
#endif
#ifdef SYNTREL_LLVM_POWERPC
    aix=packed && triple.str()=="powerpc64-ibm-aix7.2.0.0" && triple.isOSBinFormatXCOFF();
    // Big-endian GNU/Linux generally uses ELFv1. This profile requires musl ELFv2.
    linux64|=linuxElf && triple.getArch()==llvm::Triple::ppc64 &&
        triple.getEnvironment()==llvm::Triple::Musl;
#endif
    if (linuxElf && triple.getEnvironment()==llvm::Triple::GNU) {
        switch (triple.getArch()) {
#ifdef SYNTREL_LLVM_RISCV
        case llvm::Triple::riscv64: linux64=true; break;
#endif
#ifdef SYNTREL_LLVM_SYSTEMZ
        case llvm::Triple::systemz: linux64=true; break;
#endif
#ifdef SYNTREL_LLVM_LOONGARCH
        case llvm::Triple::loongarch64: linux64=true; break;
#endif
#ifdef SYNTREL_LLVM_POWERPC
        case llvm::Triple::ppc64le: linux64=true; break;
#endif
        default: break;
        }
    }
    const bool bare=packed && objects::freestanding(triple.str()) &&
        std::ranges::any_of(objects::targets,[&](auto t){return t.triple==triple.str();});
    if (!bare && !plan9 && !aix && !wasm && !systemElf && ((!x86 && !linux64 && !arm && !arm32 && triple.getArch()!=llvm::Triple::x86_64 && !router)
        || !(triple.isMacOSX() || triple.isOSLinux() || ios || windows)))
        throw Diagnostic("E_TARGET","native target not yet supported: "+triple.str());
    std::string message;
    const auto* target=llvm::TargetRegistry::lookupTarget(triple,message);
    if (!target) throw Diagnostic("E_TARGET",message);
    const char* cpu="generic";
    const char* features="";
    switch (specialization) {
    case SYNTREL_BUNDLE_GENERIC: break;
    case SYNTREL_BUNDLE_X86_V3:
        if (!triple.isOSLinux() || triple.getArch()!=llvm::Triple::x86_64)
            throw Diagnostic("E_TARGET","x86-64-v3 bundle variant requires Linux x86-64");
        cpu="x86-64-v3";
        break;
    case SYNTREL_BUNDLE_ARM_CSSC:
        if (triple.getArch()!=llvm::Triple::aarch64)
            throw Diagnostic("E_TARGET","CSSC bundle variant requires AArch64");
        features="+cssc";
        break;
    default: throw Diagnostic("E_TARGET","invalid bundle CPU specialization");
    }
    auto level=options.optimization==NativeOptimization::O0?llvm::CodeGenOptLevel::None:llvm::CodeGenOptLevel::Default;
    llvm::TargetOptions settings;
    if (arm32) {
        features="+vfp3d16,-neon,-d32";
        settings.FloatABIType=(plan9 || triple.isAndroid() || triple.isOSOpenBSD())?llvm::FloatABI::Soft:llvm::FloatABI::Hard;
    }
    if (router) {
        cpu="mips32r2";
        features="+soft-float";
        settings.FloatABIType=llvm::FloatABI::Soft;
        settings.MCOptions.ABIName="o32";
    }
    if (x86) cpu="pentium4";
    if (triple.isMIPS64()) {
        cpu="mips64r2";
        settings.MCOptions.ABIName="n64";
    }
    if (triple.getArch()==llvm::Triple::systemz) cpu="z10";
    if (aix) {
        // Match Clang's AIX baseline and preserve the XCOFF descriptor ABI.
        cpu="pwr7";
    } else if (triple.getArch()==llvm::Triple::ppc64) {
        cpu="ppc64";
        settings.MCOptions.ABIName="elfv2";
    }
    if (triple.getArch()==llvm::Triple::riscv64) {
        cpu="generic-rv64";
        features=bare?"+m,+a,+c,+zicsr,+zifencei":"+m,+a,+f,+d,+c,+zicsr,+zifencei";
        settings.MCOptions.ABIName=bare?"lp64":"lp64d";
    }
    if (triple.getArch()==llvm::Triple::loongarch64) {
        cpu="generic-la64";
        features="+f,+d";
        settings.MCOptions.ABIName="lp64d";
    }
    if (triple.getArch()==llvm::Triple::ppc64le) {
        cpu="pwr8";
        settings.MCOptions.ABIName="elfv2";
    }
    auto result=std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
        triple,cpu,features,settings,(bare || plan9 || wasm)?llvm::Reloc::Static:llvm::Reloc::PIC_,
        bare?std::optional(llvm::CodeModel::Medium):std::nullopt,level));
    if (!result) codegen_error("unable to create target machine");
    const auto layout=result->createDataLayout();
    if (router && layout.getPointerSizeInBits()!=32)
        throw Diagnostic("E_TARGET","MIPS O32 requires 32-bit pointers");
    if (arm32 && (!layout.isLittleEndian() || layout.getPointerSizeInBits()!=32))
        throw Diagnostic("E_TARGET","ARMv7 requires little-endian 32-bit pointers");
    if (x86 && (!layout.isLittleEndian() || layout.getPointerSizeInBits()!=32))
        throw Diagnostic("E_TARGET","i686 requires little-endian 32-bit pointers");
    if (wasm && (!layout.isLittleEndian() || layout.getPointerSizeInBits()!=32))
        throw Diagnostic("E_TARGET","wasm32 requires little-endian 32-bit pointers");
    if (!wasm && !router && !arm32 && !x86 &&
        (layout.isLittleEndian()!=triple.isLittleEndian() || layout.getPointerSizeInBits()!=64))
        throw Diagnostic("E_TARGET","invalid 64-bit target layout: "+triple.str());
    return result;
}
void verify_llvm(llvm::Module& module) {
    std::string message;
    llvm::raw_string_ostream out(message);
    if (llvm::verifyModule(module,&out)) codegen_error("invalid generated LLVM IR: "+out.str());
}
void optimize(llvm::Module& module, llvm::TargetMachine& target, NativeOptimization level) {
    if (level==NativeOptimization::O0) return;
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager cgscc;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(&target);
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(cgscc);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops,functions,cgscc,modules);
    auto pipeline=passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
    pipeline.run(module,modules);
    verify_llvm(module);
}

std::vector<bool> reachable_blocks(const Function& f) {
    std::vector<bool> seen(f.blocks.size(),false);
    std::vector<BlockId> pending{0};
    seen[0]=true;
    for (std::size_t i=0;i<pending.size();++i)
        for (const auto& edge : f.blocks[pending[i]].exit.edges)
            if (!seen[edge.target]) { seen[edge.target]=true; pending.push_back(edge.target); }
    return seen;
}
struct NativeGraph {
    const VerifiedModule* module{};
    std::unordered_map<std::string_view,const Function*> definitions;
    std::unordered_map<std::string_view,std::vector<bool>> blocks;
    std::unordered_set<std::string_view> workers;
    std::vector<const Function*> discovered;
    std::vector<std::size_t> parents;
    std::string path(std::size_t index) const {
        std::vector<std::string_view> names;
        for (;index!=SIZE_MAX;index=parents.at(index)) names.push_back(discovered.at(index)->name);
        std::string result;
        for (auto i=names.rbegin();i!=names.rend();++i) {
            if (!result.empty()) result+=" -> ";
            result+=*i;
        }
        return result;
    }
    std::vector<const Function*> ordered;
};
NativeGraph native_graph(const VerifiedModule& input,std::span<const Function* const> roots) {
    NativeGraph graph;
    graph.module=&input;
    for (const auto& f:input.get().functions) graph.definitions.emplace(f.name,&f);
    auto visit=[&](const Function& fn,std::size_t parent) {
        graph.parents.push_back(parent);
        graph.blocks.emplace(fn.name,reachable_blocks(fn));
        graph.discovered.push_back(&fn);
    };
    for (auto* root:roots) if (!graph.blocks.contains(root->name)) visit(*root,SIZE_MAX);
    for (std::size_t q=0;q<graph.discovered.size();++q) {
        const auto& fn=*graph.discovered[q];
        const auto& reachable=graph.blocks.at(fn.name);
        for (std::size_t i=0;i<fn.blocks.size();++i) if (reachable[i]) {
            for (const auto& inst:fn.blocks[i].instructions) {
                for (const auto& target:inst.task_callees)
                    if (!graph.blocks.contains(target)) visit(*graph.definitions.at(target),q);
                if ((inst.op==Op::Call || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) &&
                    !graph.blocks.contains(inst.callee)) visit(*graph.definitions.at(inst.callee),q);
            }
        }
    }
    std::vector<std::string_view> tasks;
    auto task=[&](std::string_view name){if (graph.workers.insert(name).second) tasks.push_back(name);};
    auto trace=[&](const Function& f,bool nested) {
        const auto& reached=graph.blocks.at(f.name);
        for (std::size_t b=0;b<f.blocks.size();++b) if (reached[b])
            for (const auto& inst:f.blocks[b].instructions) {
                for (const auto& target:inst.task_callees) task(target);
                if (nested && (inst.op==Op::Call || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate)) task(inst.callee);
            }
    };
    for (const auto* f:graph.discovered) trace(*f,false);
    for (std::size_t i=0;i<tasks.size();++i) trace(*graph.definitions.at(tasks[i]),true);
    for (const auto& fn:input.get().functions) if (graph.blocks.contains(fn.name)) graph.ordered.push_back(&fn);
    return graph;
}

NativeGraph native_graph(const VerifiedModule& input,const Function& root) {
    const Function* roots[]={&root};
    return native_graph(input,roots);
}

// Track the largest possible slot reaching each atomic operation, including
// calls through the standard library. The object can reference only this
// prefix. ELF COMMON coalesces independently compiled prefixes by maximum
// size. A source we cannot follow always requires the full bank.
using AtomicExtents=std::map<std::string_view,unsigned>;
AtomicExtents atomic_extents(const NativeGraph& code) {
    constexpr uint64_t result=UINT64_MAX; // outside the Reg domain
    using Key=std::pair<std::string_view,uint64_t>;
    struct Node {
        unsigned extent{};
        std::vector<Key> users;
    };
    std::map<Key,Node> flow;
    std::vector<std::pair<Key,std::string_view>> uses;
    const auto index=Type::natural(6);
    auto handle=[&](const Type& t) {
        return t.kind==TypeKind::Struct && t.elements.size()==1 && t.elements[0]==index &&
               (t.nominal=="std::atomic::Word" || atomic_target(t));
    };
    auto relevant=[&](const Type& t) { return t==index || handle(t); };
    auto external=[&](const Function& fn) {
        for (const auto& p:fn.parameters)
            if (relevant(p.type)) flow[{fn.name,p.id}].extent=64;
    };
    for (std::size_t n=0;n<code.discovered.size();++n) {
        const auto& fn=*code.discovered[n];
        if (code.parents[n]==SIZE_MAX) external(fn);
        const auto& reached=code.blocks.at(fn.name);
        std::unordered_map<Reg,const Type*> types;
        for (const auto& p:fn.parameters) types.emplace(p.id,&p.type);
        for (std::size_t b=0;b<fn.blocks.size();++b) if (reached[b]) {
            const auto& block=fn.blocks[b];
            for (const auto& p:block.parameters) types.emplace(p.id,&p.type);
            for (const auto& i:block.instructions) {
                types.emplace(i.result.id,&i.result.type);
                if (atomic_arity(i.op)) {
                    const auto id=i.operands.front();
                    const auto& t=*types.at(id);
                    if (!atomic_lock_cell(t))
                        uses.emplace_back(Key{fn.name,id},t.kind==TypeKind::Struct?
                            std::string_view(t.type_arguments.front().nominal):std::string_view{});
                }
                if (i.op==Op::FunctionRef || i.op==Op::ClosureCreate)
                    external(*code.definitions.at(i.callee));
                for (const auto& name:i.task_callees) external(*code.definitions.at(name));
                const Key dest{fn.name,i.result.id};
                if (i.op==Op::Call) {
                    const auto& callee=*code.definitions.at(i.callee);
                    for (std::size_t k=0;k<callee.parameters.size();++k) {
                        const auto& p=callee.parameters[k];
                        if (relevant(p.type))
                            flow[{fn.name,i.operands.at(k)}].users.emplace_back(callee.name,p.id);
                    }
                    if (relevant(i.result.type)) flow[{callee.name,result}].users.push_back(dest);
                } else if (relevant(i.result.type)) {
                    if (i.op==Op::Constant && i.result.type==index)
                        flow[dest].extent=1+i.literal->bits.getZExtValue();
                    else if (i.op==Op::ConvertExact && i.result.type==index) {
                        const auto& from=*types.at(i.operands.front());
                        flow[dest].extent=from.kind==TypeKind::Unsigned && from.bits<6?
                            1u<<from.bits:64u;
                    } else if ((i.op==Op::Product && handle(i.result.type)) ||
                               (i.op==Op::Project && i.index==0 && handle(*types.at(i.operands.front())))) {
                        flow[{fn.name,i.operands.front()}].users.push_back(dest);
                    } else flow[dest].extent=64;
                }
            }
            if (block.exit.kind==ExitKind::Return && relevant(fn.result))
                flow[{fn.name,*block.exit.value}].users.emplace_back(fn.name,result);
            for (const auto& edge:block.exit.edges) {
                const auto& params=fn.blocks[edge.target].parameters;
                for (std::size_t k=0;k<params.size();++k)
                    if (relevant(params[k].type))
                        flow[{fn.name,edge.arguments.at(k)}].users.emplace_back(fn.name,params[k].id);
            }
        }
    }
    // Visit sources largest first. The first visit is already the maximum,
    // even for loops, shared helpers and recursive calls.
    std::vector<std::vector<Key>> pending(65);
    for (const auto& [key,node]:flow)
        if (node.extent) pending[node.extent].push_back(key);
    for (unsigned size=64;size;--size) {
        auto& work=pending[size];
        while (!work.empty()) {
            auto& node=flow.at(work.back());
            work.pop_back();
            if (node.extent>size) continue;
            for (auto dest:node.users) {
                auto& next=flow[dest];
                if (next.extent>=size) continue;
                next.extent=size;
                work.push_back(dest);
            }
        }
    }
    AtomicExtents sizes;
    for (const auto& [key,name]:uses) {
        auto extent=flow[key].extent;
        sizes[name]=std::max(sizes[name],extent?extent:64u);
    }
    return sizes;
}

class ProcessLocations {
    struct SourceLines {std::string_view text;std::vector<uint64_t> starts;uint64_t scanned{};};
    std::map<std::string_view,SourceLines,std::less<>> files_;
public:
    explicit ProcessLocations(ProcessSource source) {
        if (!source.file.empty()) files_.try_emplace(source.file,SourceLines{source.text,{}});
        for (const auto& file:source.dependencies)
            if (!file.file.empty()) files_.try_emplace(file.file,SourceLines{file.text,{}});
    }
    std::pair<uint64_t,uint64_t> at(std::string_view file,uint64_t offset) {
        auto found=files_.find(file);
        if (found==files_.end() || offset>found->second.text.size()) return {};
        auto& [text,starts,scanned]=found->second;
        if (starts.empty()) starts.push_back(0);
        // A trailing, unused declaration does not need a line index when
        // every embedded site occurs before it.
        for (;scanned<offset;++scanned) if (text[scanned]=='\n') starts.push_back(scanned+1);
        auto line=std::upper_bound(starts.begin(),starts.end(),offset);
        return {static_cast<uint64_t>(line-starts.begin()),offset-*(line-1)+1};
    }
};
// Symbols are stable across insertions and generated specializations. The
// process wrapper owns one descriptor per layout and each body's site base.
struct Partition {
    std::map<std::string,Type> descriptors;
    std::vector<std::pair<std::string,uint32_t>> bases;
    static std::string symbol(std::string_view name) {
        llvm::SHA256 hash;
        hash.update(llvm::StringRef(name));
        return llvm::toHex(hash.final());
    }
    static std::string descriptor(const Type& type) {
        std::string layout;
        auto append=[&](auto&& self,const Type& t)->void {
            layout+=std::to_string(static_cast<unsigned>(t.kind))+"."+std::to_string(t.bits)+"."+
                    std::to_string(t.extent)+"(";
            for (const auto& child:t.elements) self(self,child);
            layout+=")";
        };
        append(append,type);
        return "lang.desc."+symbol(layout);
    }
};

std::optional<Type> arithmetic_site(const Instruction& inst) {
    if (inst.result.type.is_integer() && (inst.op==Op::Add || inst.op==Op::Sub || inst.op==Op::Mul
        || inst.op==Op::Neg || inst.op==Op::FloorDiv || inst.op==Op::Shl)) return inst.result.type;
    return {};
}

bool needs_list_notes(const ExecutionLimits& limits) {
    return limits.list_elements<ExecutionLimits::application().list_elements ||
           limits.list_work_bytes!=SIZE_MAX || limits.list_live_bytes!=SIZE_MAX ||
           limits.bigint_live_bytes!=SIZE_MAX || limits.blob_live_bytes!=SIZE_MAX;
}

// A direct call into the iteration library is also its public diagnostic
// site. Store the library's checked counter type and range assertion here
// so a relocated site keeps its explanation, including on object reuse.
template<class IsText>
NativeSite instruction_site(const NativeGraph& code,const Function& fn,BlockId block,std::size_t pc,
                            bool profile,bool explain_work,const detail::ListOwners& owners,IsText is_text) {
    const auto& inst=fn.blocks[block].instructions[pc];
    NativeSite result{inst.span,fn.name,arithmetic_site(inst),inst.diagnostic};
    if (explain_work && inst.transferred.empty() && detail::collection_update(inst))
        result.list_notes=detail::previous_value_uses(*code.module,fn,block,pc);
    else if (auto it=owners.find(inst.result.id);it!=owners.end()) {
        result.diagnostic=list_owner_tag;
        if (it->second.parameter)
            result.diagnostic=std::string(list_parameter_tag)+std::to_string(it->second.parameter)+"\n";
        result.list_notes=it->second.notes;
        const auto& origins=it->second.nonlocal;
        result.nonlocal_count=origins.size();
        result.list_notes.insert(result.list_notes.end(),origins.begin(),origins.end());
    }
    if ((inst.op==Op::Index || inst.op==Op::Slice) && is_text(inst.operands.front()))
        result.diagnostic=text_bounds_site;
    else if (inst.op==Op::CallIndirect && inst.result.type.nominal=="Range") {
        // range is the iteration library's first-class factory.
        result.diagnostic=detail::range_step_message;
    } else if (inst.op==Op::Call) {
        const auto& target=*code.definitions.at(inst.callee);
        if (detail::iteration_core(target)) {
            const bool cursor=!target.parameters.empty() && target.parameters.front().type.nominal=="NumberedCursor";
            if (cursor || target.name.starts_with(detail::numbered_next_name))
                result.arithmetic=Type::natural(64);
            // The core's only assertion is the range stride check. A
            // NumberedCursor may itself wrap a manually constructed Range.
            if (target.result.nominal=="Range" || (!target.parameters.empty() &&
                (target.parameters.front().type.nominal=="Range" || cursor)))
                result.diagnostic=detail::range_step_message;
        }
    }
    if (profile && is_call(inst.op) && result.diagnostic.empty()) {
        if (inst.multiple_lists)
            result.diagnostic=std::string(forwarding_tag)+std::to_string(inst.argument_sites.size())+"\n";
        for (std::size_t arg=1;arg+call_argument_offset(inst.op)<=inst.operands.size();++arg) {
            if (auto param=detail::forwarded_parameter(fn,inst,arg)) {
                if (result.diagnostic.empty()) result.diagnostic=std::string(forwarding_tag)+"0\n";
                result.diagnostic+=std::to_string(arg)+"\n"+std::to_string(param)+"\n";
            }
        }
    }
    return result;
}

// Keep the calculation with its argument so ordinary call unwinding
// selects both positions, including in a relocated cached body.
void argument_hint(NativeSite& site,const detail::IndexOrigins& origins,const Instruction& call,std::size_t i) {
    if (call.op==Op::TaskGroup) return; // One site per worker, not per operand.
    if (auto* span=detail::argument_calculation(origins,call,i)) {
        site.diagnostic=index_calculation_tag;
        site.list_notes.push_back({"index computed here",*span});
    }
}

// Replay the site order of Generator::function with today's spans and
// messages. Only extra callee locations depend on the lowering decisions.
void replay_sites(const NativeGraph& code,const Function& fn,const FunctionObject& unit,
                  std::vector<NativeSite>& sites,bool profile,bool explain_work,bool failures) {
    const auto& reached=code.blocks.at(fn.name);
    const auto start=sites.size();
    auto extra=unit.callee_sites.begin();
    const auto owners=explain_work?detail::list_owners(*code.module,fn):detail::ListOwners{};
    auto origins=failures?detail::index_origins(fn):detail::IndexOrigins{};
    // Replay has no LLVM register table. Retain only the source-type bit
    // needed to distinguish Text from, for example, List[Char].
    std::unordered_set<Reg> text;
    for (const auto& p:fn.parameters) if (p.type.is_text()) text.insert(p.id);
    for (std::size_t n=0;n<fn.blocks.size();++n) if (reached[n]) {
        const auto& block=fn.blocks[n];
        for (const auto& p:block.parameters) if (p.type.is_text()) text.insert(p.id);
        for (std::size_t pc=0;pc<block.instructions.size();++pc) {
            const auto& inst=block.instructions[pc];
            sites.push_back(instruction_site(code,fn,n,pc,profile,explain_work,owners,[&](Reg r){return text.contains(r);}));
            if (auto input=detail::index_operand(inst))
                if (auto* calc=detail::index_source(origins,*input).calculation;calc && calc->result.id!=*input)
                    sites.push_back({calc->span,fn.name,{},{}});
            if (failures || (profile && inst.multiple_lists))
                for (std::size_t i=0;i<inst.argument_sites.size();++i) {
                    sites.push_back({inst.argument_sites[i],fn.name,{},{}});
                    argument_hint(sites.back(),origins,inst,i);
                }
            if (inst.result.type.is_text()) text.insert(inst.result.id);
            if (extra!=unit.callee_sites.end() && *extra==sites.size()-start) {
                const auto& target=*code.definitions.at(inst.callee);
                sites.push_back({target.span,target.name,{},{}});
                ++extra;
            }
        }
        sites.push_back({block.exit.span,fn.name,{},{}});
    }
    if (extra!=unit.callee_sites.end()) codegen_error("inconsistent cached callee sites");
}

class Generator {
    std::optional<AtomicExtents> atomic_sizes_;
    std::unordered_set<Reg> verified_checks_;
    std::size_t removed_indices_{},removed_arithmetic_{},removed_shifts_{};
    bool proven_index(const Instruction& inst) {
        if (!verified_checks_.contains(inst.result.id)) return false;
        ++removed_indices_;
        return true;
    }
    const compiler_stack::Guard* decode_stack_{};
    llvm::LLVMContext& context_;
    llvm::Module& module_;
    llvm::IRBuilder<> b_;
    const NativeGraph& code_;
    const Function& root_;
    std::span<const Function* const> tests_{};
    unsigned integer_bits_;
    bool process_;
    bool profile_costs_{};
    bool packed_jit_{};
    bool reserve_list_growth_{};
    bool reserve_blob_growth_{};
    detail::BlobReservations blob_reservations_;
    std::unordered_map<Reg,std::uint64_t> reservations_;
    bool failure_details_{};
    uint32_t index_parameter_{},index_calculation_{};
    detail::IndexOrigins index_origins_;
    ExecutionLimits process_limits_;
    std::optional<ProcessSource> artifact_source_;
    NativeEntry entry_;
    Partition* partition_{};
    FunctionObject* body_unit_{};
    llvm::Value* site_base_{};
    llvm::Value* iteration_caller_{};
    // Only whole-program executables own all references to their site table.
    // Split bodies use relocatable bases, and a finite step budget can index
    // into a consecutive run of instructions from one shared guard.
    bool compact_sites() const {
        return process_ && artifact_source_ && !partition_ && process_limits_.steps==UINT64_MAX;
    }
    using ProcessSiteKey=std::tuple<std::string,uint64_t,std::string,std::string,uint32_t>;
    std::map<ProcessSiteKey,uint32_t> process_ids_;
    std::vector<uint32_t> process_sites_;
    // Keep each multi-list call and its argument sites contiguous even
    // when other source locations are deduplicated.
    llvm::DenseMap<uint32_t,uint32_t> argument_counts_;
    llvm::Value* site_number(uint32_t number) {
        if (number && compact_sites()) {
            const auto& site=entry_.sites.at(number-1);
            // The process ABI exposes file, offset, derived line/column,
            // arithmetic type and diagnostic. Zero denotes the wrapper.
            auto count=argument_counts_.lookup(number);
            ProcessSiteKey key{site.span.file,site.span.begin,
                site.arithmetic?site.arithmetic->str():std::string{},site.diagnostic,
                // Identical source positions can retain different registers.
                site.list_notes.empty() && !count?0:number};
            auto [it,added]=process_ids_.try_emplace(std::move(key),process_sites_.size()+1);
            if (added)
                for (uint32_t i=0;i<=count;++i) process_sites_.push_back(number-1+i);
            number=it->second;
        }
        auto* local=b_.getInt32(number);
        return site_base_ && number?b_.CreateAdd(site_base_,local):local;
    }
    llvm::Value* failure_site(uint32_t number) {
        auto* local=site_number(number);
        if (!iteration_caller_) return local;
        return b_.CreateSelect(b_.CreateIsNotNull(iteration_caller_),iteration_caller_,local);
    }
    std::unordered_map<std::string,llvm::Function*> functions_;
    std::vector<std::pair<const Instruction*,llvm::CallInst*>> callback_sites_;
    llvm::Value* runtime_context_{};
    llvm::Value* blob_context_{};
    llvm::Value* wrapper_blob_peak_{};
    llvm::Value* list_context_{};
    llvm::Value* console_context_{};
    llvm::Value* files_remaining_{};
    llvm::Value* capture_remaining_{};
    llvm::Value* wrapper_list_peak_{};
    llvm::Value* wrapper_list_work_{};
    std::vector<std::pair<Type,llvm::Constant*>> list_descriptors_;
    struct WireDescriptor {Type type;bool variant;llvm::Constant* global;};
    std::vector<WireDescriptor> wire_descriptors_;
    std::unordered_map<llvm::Type*,llvm::Value*> slot_scratch_;
    struct Handles {
        std::vector<llvm::Value*> big,blob,list;
        bool empty() const {return big.empty() && blob.empty() && list.empty();}
        void append(const Handles& other) {
            big.insert(big.end(),other.big.begin(),other.big.end());
            blob.insert(blob.end(),other.blob.begin(),other.blob.end());
            list.insert(list.end(),other.list.begin(),other.list.end());
        }
        std::size_t size() const {return big.size()+blob.size()+list.size();}
    };
    static std::size_t owned_leaves(const Type& type) {return type.bigint_leaves()+type.blob_leaves()+type.list_leaves();}
    llvm::Value* acquire_scratch_{};
    llvm::Value* release_scratch_{};
    llvm::Value* fixed_scratch_{};
    llvm::Value* text_join_scratch_{};
    llvm::Value* decimal_status_{};
    llvm::Value* float_parse_bits_{};

    llvm::IntegerType* i32() { return b_.getInt32Ty(); }
    llvm::IntegerType* i64() { return b_.getInt64Ty(); }
    llvm::PointerType* ptr() { return b_.getPtrTy(); }
    void check_width(const Type& t,const Span& span,bool stored=true) {
        if (stored && t.is_callable()) callable_values_=true;
        if (stored && t.is_heap_slots()) entry_.list_runtime=true;
        if (stored && t.is_big_integer()) entry_.bigint_runtime=true;
        if (stored && t.is_blob()) entry_.blob_runtime=true;
        if (stored && t.is_float()) entry_.float_runtime=true;
        if (t.is_fixed_integer() && t.bits>integer_bits_)
            throw Diagnostic("E_LIMIT","integer width exceeds native lowering budget: "+t.str(),span);
        for (const auto& e:t.elements) check_width(e,span,stored && !t.is_callable() && (!t.is_array() || t.extent));
    }
    llvm::Type* ty(const Type& t) {
        // Code pointer + source site used for callee-argument budget
        // diagnostics. The verifier guarantees exact hidden call ABI.
        if (t.is_callable()) return llvm::StructType::get(context_,{ptr(),i32(),ptr()});
        if (t.is_sum()) {
            std::vector<llvm::Type*> fields{i32()};
            for (const auto& payload:t.elements) fields.push_back(ty(payload));
            return llvm::StructType::get(context_,fields);
        }
        if (t.indirect_array()) return ptr();
        if (t.is_array()) return llvm::ArrayType::get(ty(t.elements[0]),t.extent);
        if (t.is_storage_product()) {
            std::vector<llvm::Type*> fields;
            for (const auto& e:t.elements) fields.push_back(ty(e));
            return llvm::StructType::get(context_,fields);
        }
        if (t.is_big_integer() || t.is_blob() || t.is_heap_slots()) return ptr();
        return llvm::IntegerType::get(context_,width(t));
    }
    llvm::StructType* ref_type() {return llvm::StructType::get(context_,{ptr(),i32()});}
    llvm::StructType* charge_type() {return llvm::StructType::get(context_,{i64(),i64(),i64()});}
    llvm::StructType* summary_type() {return llvm::StructType::get(context_,{charge_type(),i64(),i64(),i64()});}
    llvm::Value* entry_alloca(llvm::Type* type,std::string_view name) {
        auto& entry=b_.GetInsertBlock()->getParent()->getEntryBlock();
        llvm::IRBuilder<> allocation(&entry,entry.begin());
        return allocation.CreateAlloca(type,nullptr,llvm::StringRef(name));
    }
    llvm::Value* element_slot(const Type& element,llvm::Value* value) {
        auto* type=ty(element);
        auto size=module_.getDataLayout().getTypeAllocSize(type).getFixedValue();
        auto*& slot=slot_scratch_[type];
        if (!slot) slot=entry_alloca(size?type:b_.getInt8Ty(),"list.element.slot");
        if (size) b_.CreateStore(value,slot);
        else b_.CreateStore(b_.getInt8(0),slot);
        return slot;
    }
    llvm::Value* list_length(llvm::Value* list) {
        return runtime("syntrel_list_length",i64(),{ptr()},{list});
    }
    llvm::Value* list_address(llvm::Value* list,llvm::Value* index) {
        return runtime("syntrel_list_at",ptr(),{ptr(),i64()},{list,index});
    }
    llvm::Value* load_slot(const Type& element,llvm::Value* address) {
        if (!module_.getDataLayout().getTypeAllocSize(ty(element)).getFixedValue()) return zero(element);
        return b_.CreateAlignedLoad(ty(element),address,llvm::Align(1));
    }
    llvm::Value* list_item(const Type& element,llvm::Value* list,llvm::Value* index) {
        return load_slot(element,list_address(list,index));
    }
    // The length is bounded at runtime. Each loop has fixed SSA state;
    // no dynamic alloca or per-element compiler expansion.
    template<class Emit>
    llvm::Value* fold(llvm::Value* count,llvm::Value* initial,const Emit& emit,bool stop_on_false=false) {
        auto* origin=b_.GetInsertBlock();
        auto* fn=origin->getParent();
        auto* head=llvm::BasicBlock::Create(context_,"list.loop",fn);
        auto* body=llvm::BasicBlock::Create(context_,"list.body",fn);
        auto* done=llvm::BasicBlock::Create(context_,"list.done",fn);
        b_.CreateBr(head);b_.SetInsertPoint(head);
        auto* index=b_.CreatePHI(i64(),2);
        auto* state=b_.CreatePHI(initial->getType(),2);
        index->addIncoming(b_.getInt64(0),origin);state->addIncoming(initial,origin);
        llvm::Value* more=b_.CreateICmpULT(index,count);
        if (stop_on_false) more=b_.CreateAnd(more,state);
        b_.CreateCondBr(more,body,done);b_.SetInsertPoint(body);
        auto* next=emit(index,state);
        auto* increment=b_.CreateAdd(index,b_.getInt64(1));
        auto* tail=b_.GetInsertBlock();
        b_.CreateBr(head);index->addIncoming(increment,tail);state->addIncoming(next,tail);
        b_.SetInsertPoint(done);
        return state;
    }
    llvm::Value* sat_add(llvm::Value* a,llvm::Value* b) {
        auto* sum=b_.CreateAdd(a,b);
        return b_.CreateSelect(b_.CreateICmpULT(sum,a),b_.getInt64(UINT64_MAX),sum);
    }
    llvm::Constant* metadata(llvm::Constant* value,std::string_view name) {
        return new llvm::GlobalVariable(module_,value->getType(),true,llvm::GlobalValue::PrivateLinkage,value,llvm::StringRef(name));
    }
    llvm::Constant* metadata_array(llvm::Type* element,const std::vector<llvm::Constant*>& items,std::string_view name) {
        if (items.empty()) return null();
        return metadata(llvm::ConstantArray::get(llvm::ArrayType::get(element,items.size()),items),name);
    }
    void slot_leaves(const Type& t,uint64_t offset,std::vector<llvm::Constant*>& leaves,llvm::StructType* leaf_type) {
        if (t.is_callable()) {
            auto env=module_.getDataLayout().getStructLayout(llvm::cast<llvm::StructType>(ty(t)))->getElementOffset(2);
            leaves.push_back(llvm::ConstantStruct::get(leaf_type,{b_.getInt64(offset+env),b_.getInt32(SYNTREL_PAYLOAD_LIST)}));
            return;
        }
        if (t.is_big_integer() || t.is_blob() || t.is_heap_slots()) {
            auto kind=t.is_big_integer()?SYNTREL_PAYLOAD_BIG:t.is_blob()?SYNTREL_PAYLOAD_BLOB:SYNTREL_PAYLOAD_LIST;
            leaves.push_back(llvm::ConstantStruct::get(leaf_type,{b_.getInt64(offset),b_.getInt32(kind)}));
            return;
        }
        if (!owned_leaves(t)) return;
        const auto& dl=module_.getDataLayout();
        if (t.is_array()) {
            auto stride=dl.getTypeAllocSize(ty(t.elements[0])).getFixedValue();
            for (uint64_t i=0;i<t.extent;++i) slot_leaves(t.elements[0],offset+i*stride,leaves,leaf_type);
        } else {
            auto* layout=dl.getStructLayout(llvm::cast<llvm::StructType>(ty(t)));
            for (unsigned i=0;i<t.storage_count();++i)
                slot_leaves(t.storage_element(i),offset+layout->getElementOffset(i+(t.is_sum()?1:0)),leaves,leaf_type);
        }
    }
    uint64_t slot_stride(const Type& element) {
        return std::max<uint64_t>(1,module_.getDataLayout().getTypeAllocSize(ty(element)).getFixedValue());
    }
    llvm::Constant* list_descriptor(const Type& element) {
        for (const auto& [type,g]:list_descriptors_) if (type==element) return g;
        auto* descriptor=llvm::StructType::get(context_,{i64(),i64(),i64(),ptr(),ptr(),i64()});
        std::string name=partition_?Partition::descriptor(element):"list.descriptor";
        if (partition_) {
            if (auto* existing=module_.getNamedGlobal(name)) return existing;
            if (body_unit_) {
                partition_->descriptors.try_emplace(name,element);
                auto* ref=new llvm::GlobalVariable(module_,descriptor,true,llvm::GlobalValue::ExternalLinkage,nullptr,name);
                ref->setVisibility(llvm::GlobalValue::HiddenVisibility);
                return ref;
            }
        }
        auto* leaf=llvm::StructType::get(context_,{i64(),i32()});
        std::vector<llvm::Constant*> leaves;
        slot_leaves(element,0,leaves,leaf);
        auto stride=slot_stride(element);
        // Compute each physical slot's wire length once when the runtime
        // materializes its storage. Nested List lengths are already cached.
        auto* signature=llvm::FunctionType::get(i64(),{ptr()},false);
        auto* measure=llvm::Function::Create(signature,llvm::GlobalValue::InternalLinkage,"list.wire.size",module_);
        auto saved=b_.saveIP();
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"entry",measure));
        auto* length=element.variable_encoding()?encoded_size(element,load_slot(element,&*measure->arg_begin())):
            b_.getInt64(byte_count(element));
        b_.CreateRet(length);b_.restoreIP(saved);
        auto* initializer=llvm::ConstantStruct::get(descriptor,{b_.getInt64(stride),
            b_.getInt64(list_base_charge(element,1)-list_logical_header_charge),b_.getInt64(leaves.size()),
            metadata_array(leaf,leaves,"list.leaves"),measure,b_.getInt64(0)});
        auto* global=new llvm::GlobalVariable(module_,descriptor,true,
            partition_?llvm::GlobalValue::ExternalLinkage:llvm::GlobalValue::PrivateLinkage,initializer,name);
        if (partition_) global->setVisibility(llvm::GlobalValue::HiddenVisibility);
        list_descriptors_.emplace_back(element,global);
        return global;
    }
    llvm::Constant* wire_descriptor(const Type& t,bool variant=false) {
        for (const auto& d:wire_descriptors_) if (d.type==t && d.variant==variant) return d.global;
        uint32_t kind;uint64_t extent=0,slot=0;
        std::vector<llvm::Constant*> children;
        if (variant) {
            kind=SYNTREL_WIRE_VARIANT;
            for (const auto& e:t.elements) children.push_back(wire_descriptor(e));
            extent=children.size();
        } else if (t==Type::unit()) kind=SYNTREL_WIRE_UNIT;
        else if (t.is_char()) kind=SYNTREL_WIRE_CHAR;
        else if (t.is_big_integer()) kind=SYNTREL_WIRE_BIG;
        else if (t.is_blob()) kind=t.is_text()?SYNTREL_WIRE_TEXT:SYNTREL_WIRE_BYTES;
        else if (t.is_list() || t.is_array()) {
            kind=t.is_list()?SYNTREL_WIRE_LIST:SYNTREL_WIRE_ARRAY;
            extent=t.is_array()?t.extent:0;
            if (t.heap_sequence()) slot=list_base_charge(t.elements[0],1)-list_logical_header_charge;
            children.push_back(wire_descriptor(t.elements[0]));
        } else if (t.is_sum() || t.is_storage_product()) {
            kind=t.is_sum()?SYNTREL_WIRE_SUM:SYNTREL_WIRE_PRODUCT;
            for (const auto& e:t.elements) children.push_back(wire_descriptor(e,t.is_sum()));
            extent=children.size();
        } else kind=SYNTREL_WIRE_FIXED;
        auto* descriptor=llvm::StructType::get(context_,{i32(),i32(),i64(),i64(),ptr()});
        auto* global=metadata(llvm::ConstantStruct::get(descriptor,{b_.getInt32(kind),b_.getInt32(t.bits),
            b_.getInt64(extent),b_.getInt64(slot),metadata_array(ptr(),children,"wire.children")}),"wire.descriptor");
        wire_descriptors_.push_back({t,variant,global});return global;
    }
    void handles(const Type& t,llvm::Value* value,Handles& out) {
        if (t.is_callable()) {
            if (entry_.list_runtime) out.list.push_back(b_.CreateExtractValue(value,{2}));
            return;
        }
        if (t.is_big_integer()) { out.big.push_back(value); return; }
        if (t.is_blob()) { out.blob.push_back(value); return; }
        if (t.is_heap_slots()) { out.list.push_back(value); return; }
        for (unsigned i=0;i<t.storage_count();++i)
            if (owned_leaves(t.storage_element(i))) handles(t.storage_element(i),b_.CreateExtractValue(value,{i+(t.is_sum()?1u:0u)}),out);
    }
    llvm::Value* compare_big_constant(llvm::Value* value,const llvm::APInt& bits) {
        auto mag=bits.isNegative()?-bits:bits;
        std::vector<std::uint8_t> bytes;
        auto width=mag.getActiveBits();
        for (std::uint64_t pos=0;pos<width;pos+=8) {
            auto i=static_cast<unsigned>(pos);
            bytes.push_back(static_cast<std::uint8_t>(mag.extractBitsAsZExtValue(std::min(8u,width-i),i)));
        }
        llvm::Constant* data=null();
        if (!bytes.empty()) {
            auto* init=llvm::ConstantDataArray::get(context_,bytes);
            data=new llvm::GlobalVariable(module_,init->getType(),true,llvm::GlobalValue::PrivateLinkage,init,"comparison.magnitude");
        }
        return runtime("syntrel_big_compare_constant",i32(),{ptr(),i32(),i32(),ptr()},
                       {value,b_.getInt32(bits.isNegative()),b_.getInt32(bytes.size()),data});
    }
    llvm::Value* range_valid(const Type& t,llvm::Value* payload) {
        if (!t.range) return b_.getTrue();
        const auto& base=t.elements[0];
        llvm::Value* valid=b_.getTrue();
        if (base.is_big_integer()) {
            if (t.range->low) valid=b_.CreateAnd(valid,b_.CreateICmpSGE(compare_big_constant(payload,*t.range->low),b_.getInt32(0)));
            if (t.range->high) valid=b_.CreateAnd(valid,b_.CreateICmpSLE(compare_big_constant(payload,*t.range->high),b_.getInt32(0)));
            return valid;
        }
        auto* low=llvm::ConstantInt::get(context_,*t.range->low);
        auto* high=llvm::ConstantInt::get(context_,*t.range->high);
        auto* ge=base.is_signed()?b_.CreateICmpSGE(payload,low):b_.CreateICmpUGE(payload,low);
        auto* le=base.is_signed()?b_.CreateICmpSLE(payload,high):b_.CreateICmpULE(payload,high);
        return b_.CreateAnd(ge,le);
    }
    llvm::Value* invariant_valid(const Type& t,llvm::Value* value) {
        llvm::Value* valid=b_.getTrue();
        auto operand=[&](std::uint32_t index,FieldMeasure measure) {
            auto* field=b_.CreateExtractValue(value,{index});
            if (measure==FieldMeasure::Value) return field;
            if (measure==FieldMeasure::ScalarLength) return runtime("syntrel_blob_scalar_length",i64(),{ptr()},{field});
            return blob_length(field);
        };
        for (const auto& atom:t.invariants) {
            auto* a=operand(atom.left,atom.left_measure);
            if (atom.checks_emptiness()) {
                auto* size=blob_length(a);
                auto* empty=b_.CreateICmpEQ(size,b_.getInt64(0));
                valid=b_.CreateAnd(valid,atom.relation==Relation::Empty?empty:b_.CreateNot(empty));
                continue;
            }
            llvm::Value* rhs=nullptr;
            bool sign=t.elements[atom.left].is_signed();
            if (t.elements[atom.left].is_big_integer()) {
                if (atom.right)
                    a=runtime("syntrel_big_compare",i32(),{ptr(),ptr()},{a,b_.CreateExtractValue(value,{*atom.right})});
                else a=compare_big_constant(a,*atom.constant);
                rhs=b_.getInt32(0);
            } else rhs=atom.right?operand(*atom.right,atom.right_measure):llvm::ConstantInt::get(context_,*atom.constant);
            llvm::CmpInst::Predicate predicate;
            switch (atom.relation) {
            case Relation::Equal: predicate=llvm::CmpInst::ICMP_EQ;break;
            case Relation::NotEqual: predicate=llvm::CmpInst::ICMP_NE;break;
            case Relation::Less: predicate=sign?llvm::CmpInst::ICMP_SLT:llvm::CmpInst::ICMP_ULT;break;
            case Relation::LessEqual: predicate=sign?llvm::CmpInst::ICMP_SLE:llvm::CmpInst::ICMP_ULE;break;
            case Relation::Greater: predicate=sign?llvm::CmpInst::ICMP_SGT:llvm::CmpInst::ICMP_UGT;break;
            case Relation::GreaterEqual: predicate=sign?llvm::CmpInst::ICMP_SGE:llvm::CmpInst::ICMP_UGE;break;
            default: codegen_error("invalid verified invariant relation");
            }
            valid=b_.CreateAnd(valid,b_.CreateICmp(predicate,a,rhs));
        }
        return valid;
    }
    llvm::Type* float_type(const Type& type) {return type.bits==32?b_.getFloatTy():b_.getDoubleTy();}
    llvm::Value* float_comparison(const Type& type,llvm::CmpInst::Predicate predicate,llvm::Value* a,llvm::Value* b) {
        auto* fp=float_type(type);
        return b_.CreateFCmp(predicate,b_.CreateBitCast(a,fp),b_.CreateBitCast(b,fp));
    }
    llvm::Value* float_bits(const Type& type,llvm::Value* value) {
        auto* raw=b_.CreateBitCast(value,ty(type));
        const auto magnitude=type.bits==32?0x7fffffffull:0x7fffffffffffffffull;
        const auto infinity=type.bits==32?0x7f800000ull:0x7ff0000000000000ull;
        const auto nan=type.bits==32?0x7fc00000ull:0x7ff8000000000000ull;
        auto* masked=b_.CreateAnd(raw,magnitude);
        return b_.CreateSelect(b_.CreateICmpUGT(masked,llvm::ConstantInt::get(ty(type),infinity)),
                               llvm::ConstantInt::get(ty(type),nan),raw);
    }
    llvm::Value* equal(const Type& t,llvm::Value* a,llvm::Value* b) {
        if (t.is_float()) return float_comparison(t,llvm::CmpInst::FCMP_OEQ,a,b);
        if (t.heap_sequence()) {
            auto* length=list_length(a);
            auto* same=b_.CreateICmpEQ(length,list_length(b));
            auto* count=t.has_float_equality()?length:b_.CreateSelect(b_.CreateICmpEQ(a,b),b_.getInt64(0),length);
            return fold(count,same,[&](llvm::Value* index,llvm::Value*) {
                return equal(t.elements[0],list_item(t.elements[0],a,index),list_item(t.elements[0],b,index));
            },true);
        }
        if (t.is_blob()) {
            auto* order=runtime("syntrel_blob_compare",i32(),{ptr(),ptr()},{a,b});
            return b_.CreateICmpEQ(order,b_.getInt32(0));
        }
        if (t.is_big_integer()) {
            auto* order=runtime("syntrel_big_compare",i32(),{ptr(),ptr()},{a,b});
            return b_.CreateICmpEQ(order,b_.getInt32(0));
        }
        if (t.is_sum()) {
            auto* f=b_.GetInsertBlock()->getParent();
            auto* same=llvm::BasicBlock::Create(context_,"enum.same.tag",f);
            auto* different=llvm::BasicBlock::Create(context_,"enum.not.equal",f);
            auto* join=llvm::BasicBlock::Create(context_,"enum.equal",f);
            auto* tag=b_.CreateExtractValue(a,{0});
            b_.CreateCondBr(b_.CreateICmpEQ(tag,b_.CreateExtractValue(b,{0})),same,different);
            b_.SetInsertPoint(same);
            auto* dispatch=b_.CreateSwitch(tag,different,t.elements.size());
            std::vector<std::pair<llvm::Value*,llvm::BasicBlock*>> results;
            for (unsigned i=0;i<t.elements.size();++i) {
                auto* block=llvm::BasicBlock::Create(context_,"enum.compare.payload",f);
                dispatch->addCase(b_.getInt32(i),block);
                b_.SetInsertPoint(block);
                auto* result=equal(t.elements[i],b_.CreateExtractValue(a,{i+1}),b_.CreateExtractValue(b,{i+1}));
                results.emplace_back(result,b_.GetInsertBlock());
                b_.CreateBr(join);
            }
            b_.SetInsertPoint(different); b_.CreateBr(join);
            b_.SetInsertPoint(join);
            auto* phi=b_.CreatePHI(b_.getInt1Ty(),results.size()+1);
            phi->addIncoming(b_.getFalse(),different);
            for (auto [v,block]:results) phi->addIncoming(v,block);
            return phi;
        }
        if (!t.is_storage_product()) return b_.CreateICmpEQ(a,b);
        llvm::Value* result=b_.getTrue();
        for (unsigned i=0;i<t.storage_count();++i)
            result=b_.CreateAnd(result,equal(t.storage_element(i),b_.CreateExtractValue(a,{i}),b_.CreateExtractValue(b,{i})));
        return result;
    }
    llvm::StructType* result_type(Type t) { return llvm::StructType::get(i32(),ty(t)); }
    llvm::ConstantInt* status(std::int32_t s) { return b_.getInt32(s); }
    llvm::Constant* zero(Type t) { return llvm::Constant::getNullValue(ty(t)); }
    llvm::Constant* null() { return llvm::ConstantPointerNull::get(ptr()); }
    // Mirror syntrel_blob_prefix. Use ordinary loads so releasing and
    // recycling the handle can never leave stale metadata in generated code.
    llvm::Value* blob_data(llvm::Value* blob) {
        return b_.CreateLoad(ptr(),blob);
    }
    llvm::Value* blob_length(llvm::Value* blob) {
        auto* prefix=llvm::StructType::get(ptr(),i64());
        return b_.CreateLoad(i64(),b_.CreateStructGEP(prefix,blob,1));
    }
    // clang's Linux C ABI requires the caller to define the high half of
    // integer argument registers. In particular s390x uses the whole register
    // when indexing task contexts. Signed runtime flags/opcodes are nonnegative.
    void c_integer_abi(llvm::Function* fn,llvm::CallInst* call=nullptr,bool signed_result=false) {
        const auto& t=module_.getTargetTriple();
        const bool sign=t.isMIPS64() || t.getArch()==llvm::Triple::riscv64 ||
                        t.getArch()==llvm::Triple::loongarch64;
        if (!sign && t.getArch()!=llvm::Triple::systemz &&
            t.getArch()!=llvm::Triple::ppc64 && t.getArch()!=llvm::Triple::ppc64le) return;
        auto ext=sign?llvm::Attribute::SExt:llvm::Attribute::ZExt;
        for (auto& arg:fn->args()) {
            if (!arg.getType()->isIntegerTy(32)) continue;
            fn->addParamAttr(arg.getArgNo(),ext);
            if (call) call->addParamAttr(arg.getArgNo(),ext);
        }
        if (!call && fn->getReturnType()->isIntegerTy(32))
            fn->addRetAttr(signed_result?llvm::Attribute::SExt:ext);
    }
    llvm::Value* runtime(std::string_view name,llvm::Type* result,std::initializer_list<llvm::Type*> signature,
                         std::initializer_list<llvm::Value*> args) {
        auto callee=module_.getOrInsertFunction(llvm::StringRef(name),llvm::FunctionType::get(result,signature,false));
        auto* call=b_.CreateCall(callee,args);
        c_integer_abi(llvm::cast<llvm::Function>(callee.getCallee()),call);
        return call;
    }
    llvm::Value* runtime_status(llvm::Value* ctx) {
        return runtime("syntrel_big_status",i32(),{ptr()},{ctx});
    }
    void runtime_destroy(llvm::Value* ctx) {
        runtime("syntrel_big_context_destroy",b_.getVoidTy(),{ptr()},{ctx});
    }

    std::uint32_t site(const Span& span, const std::string& function, std::optional<Type> arithmetic={},std::string diagnostic={}) {
        if (entry_.sites.size()>=std::numeric_limits<std::uint32_t>::max())
            throw Diagnostic("E_LIMIT","too many native source sites",span);
        entry_.sites.push_back({span,function,arithmetic,std::move(diagnostic)});
        return static_cast<std::uint32_t>(entry_.sites.size());
    }
    uint32_t callee_site(const Function& target) {
        auto number=site(target.span,target.name);
        if (body_unit_) body_unit_->callee_sites.push_back(number-1);
        return number;
    }
    llvm::Value* outcome(Type type, llvm::Value* code, llvm::Value* value) {
        auto* result=llvm::Constant::getNullValue(result_type(type));
        auto* with_code=b_.CreateInsertValue(result,code,{0});
        return b_.CreateInsertValue(with_code,value,{1});
    }
    // Split at each dynamically checked operation. Failures return normally
    // through the checked internal ABI (never trap or poison the IR).
    // The site stays at offset zero for calls and trace collection. Only
    // hosted processes use the extended record, never the public ABI slot.
    llvm::StructType* failure_record() {
        return llvm::StructType::get(context_,{i32(),i32(),i64(),i64(),i64(),i32(),i32()});
    }
    llvm::Value* failure_field(llvm::Value* record,unsigned field) {
        return b_.CreateStructGEP(failure_record(),record,field);
    }
    // Field 5 is the one-based input still being followed during unwinding.
    // Once a call supplies a local value, freeze its site. A task join is
    // a boundary, not a call with matching parameters.
    void failure_caller(llvm::Value* record,unsigned location,const Function* outer=nullptr,
                     const Instruction* call=nullptr) {
        if (!failure_details_) return;
        using Info=detail::ProcessFailure;
        auto* flags=b_.CreateLoad(i32(),failure_field(record,1));
        auto target=Info::ListWork | (static_cast<uint32_t>(detail::CostKind::DetachNonlocal)<<Info::ModeShift);
        auto* fn=b_.GetInsertBlock()->getParent();
        auto* save=llvm::BasicBlock::Create(context_,"work.caller",fn);
        auto* done=llvm::BasicBlock::Create(context_,"work.resume",fn);
        auto* index=b_.CreateIsNotNull(b_.CreateAnd(flags,b_.getInt32(Info::Present)));
        b_.CreateCondBr(b_.CreateOr(index,b_.CreateICmpEQ(flags,b_.getInt32(target))),save,done);
        b_.SetInsertPoint(save);
        auto* field=failure_field(record,6);
        auto* previous=b_.CreateLoad(i32(),field);
        auto* input=failure_field(record,5);
        auto* arg=b_.CreateLoad(i32(),input);
        llvm::Value* advance=b_.CreateAnd(b_.CreateNot(index),b_.CreateIsNull(previous));
        llvm::Value* next=b_.getInt32(0);
        if (call && outer && !call->span.file.starts_with("<std.") && call->span.file!=detail::iteration_file) {
            advance=b_.CreateIsNotNull(arg);
            auto offset=call_argument_offset(call->op);
            for (std::size_t i=1;i+offset<=call->operands.size();++i) {
                auto param=detail::forwarded_parameter(*outer,*call,i);
                if (!param) param=detail::index_source(index_origins_,call->operands[offset+i-1]).parameter;
                if (param) next=b_.CreateSelect(b_.CreateICmpEQ(arg,b_.getInt32(i)),b_.getInt32(param),next);
            }
        }
        // The trace already contains whole call sites. Publish an extra
        // position only when it selects a specific argument of that call.
        llvm::Value* selected=b_.getInt32(0);
        if (!process_limits_.trace_calls)
            selected=b_.CreateSelect(index,b_.getInt32(0),site_number(location));
        if (call && !call->argument_sites.empty()) {
            auto* valid=b_.CreateAnd(b_.CreateIsNotNull(arg),
                                    b_.CreateICmpULE(arg,b_.getInt32(call->argument_sites.size())));
            if (!call->multiple_lists) valid=b_.CreateAnd(valid,index);
            selected=b_.CreateSelect(valid,b_.CreateAdd(site_number(location),arg),selected);
        }
        b_.CreateStore(b_.CreateSelect(advance,selected,previous),field);
        b_.CreateStore(next,input);
        b_.CreateBr(done);
        b_.SetInsertPoint(done);
    }
    // A worker can reject an input before its function body runs. At that
    // point only the first failing domain has a nonzero denial. The other
    // readers leave all three words untouched.
    void save_live_error(llvm::Value* record,llvm::Value* big,llvm::Value* blob,llvm::Value* list) {
        llvm::Value* mode=b_.getInt32(0);
        auto read=[&](const char* name,llvm::Value* context) {
            if (!context) return;
            auto* value=runtime(name,i32(),{ptr(),ptr(),ptr(),ptr()},
                {context,failure_field(record,2),failure_field(record,3),failure_field(record,4)});
            mode=b_.CreateOr(mode,value);
        };
        read("syntrel_big_live_error",big);
        read("syntrel_blob_live_error",blob);
        read("syntrel_list_live_error",list);
        using Info=detail::ProcessFailure;
        auto* flags=b_.CreateOr(b_.CreateShl(mode,Info::ModeShift),b_.getInt32(Info::Payload));
        b_.CreateStore(b_.CreateSelect(b_.CreateIsNull(mode),b_.getInt32(0),flags),failure_field(record,1));
        b_.CreateStore(b_.getInt32(0),failure_field(record,5));
        b_.CreateStore(b_.getInt32(0),failure_field(record,6));
    }
    void guard_code_dynamic(llvm::Value* condition, llvm::Value* steps_site_ptr, llvm::Value* location,
                    llvm::Value* failure, Type return_type,llvm::Value* child_trace=nullptr,unsigned join_site=0,
                    llvm::Value* exhausted_steps=nullptr,llvm::Value* child_failure=nullptr,
                    std::optional<Op> work_op={},uint32_t parameter=0,llvm::Value* payload=nullptr) {
        auto* f=b_.GetInsertBlock()->getParent();
        auto* ok=llvm::BasicBlock::Create(context_,"checked",f);
        auto* bad=llvm::BasicBlock::Create(context_,"failure",f);
        b_.CreateCondBr(condition,ok,bad);
        b_.SetInsertPoint(bad);
        // Blob guards defer the status lookup until the null/error edge.
        if (!failure) {
            payload=blob_context_;
            failure=blob_status();
            if (failure_details_) {
                auto* bytes=llvm::BasicBlock::Create(context_,"blob.denied",f);
                auto* done=llvm::BasicBlock::Create(context_,"blob.done",f);
                b_.CreateCondBr(b_.CreateICmpEQ(failure,status(SYNTREL_BLOB_BYTES)),bytes,done);
                b_.SetInsertPoint(bytes);
                runtime("syntrel_blob_byte_error",b_.getVoidTy(),{ptr(),ptr(),ptr(),ptr()},
                        {blob_context_,failure_field(steps_site_ptr,2),failure_field(steps_site_ptr,3),
                         failure_field(steps_site_ptr,4)});
                b_.CreateStore(b_.getInt32(detail::ProcessFailure::Payload),failure_field(steps_site_ptr,1));
                b_.CreateStore(b_.getInt32(0),failure_field(steps_site_ptr,5));
                b_.CreateStore(b_.getInt32(0),failure_field(steps_site_ptr,6));
                b_.CreateBr(done);
                b_.SetInsertPoint(done);
            }
        }
        if (work_op) payload=list_context_;
        if (failure_details_ && payload) {
            // Read only the failing account, before a task refunds its credits.
            // A physical allocation failure has no logical amount to report.
            auto* live=llvm::BasicBlock::Create(context_,"live.denied",f);
            auto* done=llvm::BasicBlock::Create(context_,"live.done",f);
            auto is=[&](int code){return b_.CreateICmpEQ(failure,status(code));};
            auto* denied=payload==list_context_?
                b_.CreateOr(is(SYNTREL_LIST_MEMORY),b_.CreateOr(is(SYNTREL_BIGINT_MEMORY),is(SYNTREL_BLOB_MEMORY))):
                is(payload==blob_context_?SYNTREL_BLOB_MEMORY:SYNTREL_BIGINT_MEMORY);
            b_.CreateCondBr(denied,live,done);
            b_.SetInsertPoint(live);
            save_live_error(steps_site_ptr,payload==runtime_context_?payload:nullptr,
                            payload==blob_context_?payload:nullptr,payload==list_context_?payload:nullptr);
            b_.CreateBr(done);
            b_.SetInsertPoint(done);
        }
        if (failure_details_ && work_op) {
            // Snapshot the denied charge in the leaf, before the worker
            // context disappears or the parent refunds unused credits.
            auto* work=llvm::BasicBlock::Create(context_,"work.denied",f);
            auto* done=llvm::BasicBlock::Create(context_,"work.done",f);
            b_.CreateCondBr(b_.CreateICmpEQ(failure,status(SYNTREL_LIST_WORK)),work,done);
            b_.SetInsertPoint(work);
            auto* mode=runtime("syntrel_list_work_error",i32(),{ptr(),ptr(),ptr()},
                {list_context_,failure_field(steps_site_ptr,2),failure_field(steps_site_ptr,4)});
            using Info=detail::ProcessFailure;
            auto* flags=b_.CreateOr(b_.CreateShl(mode,Info::ModeShift),b_.getInt32(Info::ListWork));
            b_.CreateStore(flags,failure_field(steps_site_ptr,1));
            b_.CreateStore(b_.getInt64(static_cast<uint64_t>(detail::work_operation(*work_op))),
                           failure_field(steps_site_ptr,3));
            b_.CreateStore(b_.getInt32(parameter),failure_field(steps_site_ptr,5));
            b_.CreateStore(b_.getInt32(0),failure_field(steps_site_ptr,6));
            b_.CreateBr(done);
            b_.SetInsertPoint(done);
        }
        if (exhausted_steps) b_.CreateAlignedStore(b_.getInt64(0),exhausted_steps,llvm::Align(8));
        if (child_failure && failure_details_) {
            // The join loop selects the first observed failure. Later
            // speculative workers never write the parent's record.
            auto bytes=module_.getDataLayout().getTypeAllocSize(failure_record()).getFixedValue();
            b_.CreateMemCpy(steps_site_ptr,llvm::Align(1),child_failure,llvm::Align(1),bytes);
            failure_caller(steps_site_ptr,join_site);
        } else b_.CreateAlignedStore(location,steps_site_ptr,llvm::Align(1));
        if (child_trace)
            runtime("syntrel_trace_join",b_.getVoidTy(),{ptr(),ptr(),i32()},
                {steps_site_ptr,child_trace,site_number(join_site)});
        b_.CreateRet(outcome(return_type,failure,zero(return_type)));
        b_.SetInsertPoint(ok);
    }
    void guard_code(llvm::Value* condition,llvm::Value* error_site,std::uint32_t location,llvm::Value* failure,
                    Type return_type,std::optional<Op> work_op={},llvm::Value* payload=nullptr) {
        uint32_t parameter=0;
        if (failure_details_ && work_op && location) {
            std::string_view raw=entry_.sites.at(location-1).diagnostic;
            if (raw.starts_with(list_parameter_tag)) {
                raw.remove_prefix(list_parameter_tag.size());
                parameter=static_cast<uint32_t>(cost_number(raw));
            }
        }
        guard_code_dynamic(condition,error_site,failure_site(location),failure,return_type,nullptr,0,nullptr,nullptr,
                           work_op,parameter,payload);
    }
    void guard(llvm::Value* condition,llvm::Value* error_site,std::uint32_t location,
               std::int32_t failure,Type return_type) {
        guard_code(condition,error_site,location,status(failure),return_type);
    }
    llvm::Value* checked_big(llvm::Value* value,llvm::Value* error_site,std::uint32_t location,Type result) {
        guard_code(b_.CreateIsNotNull(value),error_site,location,runtime_status(runtime_context_),result,{},runtime_context_);
        return value;
    }
    void guard_transfer(llvm::Value* code,llvm::Value* site,llvm::Value* location,Type result,llvm::Value* context) {
        guard_code_dynamic(b_.CreateICmpEQ(code,status(0)),site,location,code,result,nullptr,0,nullptr,nullptr,{},0,context);
    }
    void transfer_kind(std::string_view symbol,llvm::Value* context,const std::vector<llvm::Value*>& acquire,const std::vector<llvm::Value*>& release,
                  llvm::Value* error_site,llvm::Value* location,Type result) {
        if (acquire.empty() && release.empty()) return;
        auto prepare=[&](const std::vector<llvm::Value*>& values,llvm::Value* scratch)->llvm::Value* {
            if (values.empty()) return null();
            for (std::size_t i=0;i<values.size();++i) {
                auto* slot=b_.CreateGEP(ptr(),scratch,b_.getInt64(i));
                b_.CreateStore(values[i],slot);
            }
            return scratch;
        };
        auto* a=prepare(acquire,acquire_scratch_);
        auto* r=prepare(release,release_scratch_);
        auto* code=runtime(symbol,i32(),{ptr(),ptr(),i64(),ptr(),i64()},
                           {context,a,b_.getInt64(acquire.size()),r,b_.getInt64(release.size())});
        guard_transfer(code,error_site,location,result,context);
    }
    llvm::Value* pack_refs(const Handles& values,llvm::Value* scratch) {
        if (values.empty()) return null();
        std::size_t i=0;
        auto append=[&](const auto& handles,int32_t kind) {
            for (auto* value:handles) {
                auto* ref=b_.CreateGEP(ref_type(),scratch,b_.getInt64(i++));
                b_.CreateStore(value,b_.CreateStructGEP(ref_type(),ref,0));
                b_.CreateStore(b_.getInt32(kind),b_.CreateStructGEP(ref_type(),ref,1));
            }
        };
        append(values.big,SYNTREL_PAYLOAD_BIG);append(values.blob,SYNTREL_PAYLOAD_BLOB);append(values.list,SYNTREL_PAYLOAD_LIST);
        return scratch;
    }
    void transfer_dynamic(const Handles& acquire,const Handles& release,
                  llvm::Value* error_site,llvm::Value* location,Type result) {
        if (acquire.empty() && release.empty()) return;
        // A list can own leaves from either account. Keep it and mixed batches
        // in one transaction, but use compact pointer arrays for a single leaf kind.
        const bool lists=!acquire.list.empty() || !release.list.empty();
        const bool big=!acquire.big.empty() || !release.big.empty();
        const bool blobs=!acquire.blob.empty() || !release.blob.empty();
        // An exchange must remain atomic so released credit is available
        // to the incoming owners. One-way batches need no scratch array.
        auto small_batch=[&](llvm::Value* context,const auto& incoming,const auto& outgoing,const char* prefix) {
            if (!incoming.empty() && !outgoing.empty()) return false;
            const bool drop=incoming.empty();
            const auto& batch=drop?outgoing:incoming;
            if (batch.empty() || batch.size()>2) return false;
            auto symbol=std::string(prefix)+(drop?"release_":"retain_")+(batch.size()==1?"one":"pair");
            auto* code=batch.size()==1?
                runtime(symbol,i32(),{ptr(),ptr()},{context,batch[0]}):
                runtime(symbol,i32(),{ptr(),ptr(),ptr()},{context,batch[0],batch[1]});
            guard_transfer(code,error_site,location,result,context);
            return true;
        };
        if (entry_.list_runtime && (lists || (big && blobs))) {
            if (!big && !blobs && small_batch(list_context_,acquire.list,release.list,"syntrel_list_")) return;
            const bool drop=acquire.empty();
            const auto& batch=drop?release:acquire;
            const bool one_way=drop || release.empty();
            auto at=[&](const auto& group,size_t i)->llvm::Value* {return i<group.size()?group[i]:null();};
            auto single=[](const Handles& h) {return h.big.size()<=1 && h.blob.size()<=1 && h.list.size()<=1;};
            llvm::Value* code;
            llvm::BasicBlock* join=nullptr;
            if (!one_way && single(acquire) && single(release)) {
                code=runtime("syntrel_list_exchange",i32(),{ptr(),ptr(),ptr(),ptr(),ptr(),ptr(),ptr()},
                    {list_context_,at(acquire.big,0),at(acquire.blob,0),at(acquire.list,0),
                                   at(release.big,0),at(release.blob,0),at(release.list,0)});
            } else if (one_way && !big && !blobs && batch.list.size()==3) {
                code=runtime(drop?"syntrel_list_release_triple":"syntrel_list_retain_triple",i32(),
                    {ptr(),ptr(),ptr(),ptr()},{list_context_,batch.list[0],batch.list[1],batch.list[2]});
            } else if (one_way && batch.big.size()<=1 && batch.blob.size()<=2 && batch.list.size()<=2) {
                code=runtime(drop?"syntrel_list_release_mixed":"syntrel_list_retain_mixed",i32(),
                    {ptr(),ptr(),ptr(),ptr(),ptr(),ptr()},
                    {list_context_,at(batch.big,0),at(batch.blob,0),at(batch.blob,1),at(batch.list,0),at(batch.list,1)});
            } else {
                // Absent optional collections have null handles. A one-way
                // record transfer then touches only the Text/Bytes account.
                // Bound the extra code and keep all exchanges atomic.
                if (one_way && !big && batch.blob.size()>=3 && batch.blob.size()<=8 && batch.list.size()<=2) {
                    auto* f=b_.GetInsertBlock()->getParent();
                    auto* plain=llvm::BasicBlock::Create(context_,"transfer.blobs",f);
                    auto* mixed=llvm::BasicBlock::Create(context_,"transfer.mixed",f);
                    join=llvm::BasicBlock::Create(context_,"transfer.done",f);
                    llvm::Value* absent=b_.getTrue();
                    for (auto* list:batch.list) absent=b_.CreateAnd(absent,b_.CreateIsNull(list));
                    b_.CreateCondBr(absent,plain,mixed);
                    b_.SetInsertPoint(plain);
                    transfer_blobs(acquire,release,error_site,location,result);
                    b_.CreateBr(join);
                    b_.SetInsertPoint(mixed);
                }
                auto* a=pack_refs(acquire,acquire_scratch_);auto* r=pack_refs(release,release_scratch_);
                code=runtime("syntrel_list_transfer",i32(),{ptr(),ptr(),i64(),ptr(),i64()},
                    {list_context_,a,b_.getInt64(acquire.size()),r,b_.getInt64(release.size())});
            }
            guard_transfer(code,error_site,location,result,list_context_);
            if (join) {
                b_.CreateBr(join);
                b_.SetInsertPoint(join);
            }
            return;
        }
        transfer_kind("syntrel_big_transfer",runtime_context_,acquire.big,release.big,error_site,location,result);
        if (blobs && small_batch(blob_context_,acquire.blob,release.blob,"syntrel_blob_")) return;
        transfer_blobs(acquire,release,error_site,location,result);
    }
    void transfer_blobs(const Handles& acquire,const Handles& release,llvm::Value* error_site,
                        llvm::Value* location,Type result) {
        // Keep small records in argument registers, including the case
        // where a prior owner is surrendered to fund the new references.
        const bool drop=acquire.blob.empty();
        const auto& group=drop?release.blob:acquire.blob;
        if (group.size()>=3 && group.size()<=4 && (drop || release.blob.size()<=1)) {
            auto* fourth=group.size()==4?group[3]:null();
            auto* code=drop?
                runtime("syntrel_blob_release_four",i32(),{ptr(),ptr(),ptr(),ptr(),ptr()},
                    {blob_context_,group[0],group[1],group[2],fourth}):
                runtime("syntrel_blob_acquire_four",i32(),{ptr(),ptr(),ptr(),ptr(),ptr(),ptr()},
                    {blob_context_,group[0],group[1],group[2],fourth,release.blob.empty()?null():release.blob[0]});
            guard_transfer(code,error_site,location,result,blob_context_);
            return;
        }
        transfer_kind("syntrel_blob_transfer",blob_context_,acquire.blob,release.blob,error_site,location,result);
    }
    void transfer(const Handles& acquire,const Handles& release,llvm::Value* error_site,std::uint32_t location,Type result) {
        transfer_dynamic(acquire,release,error_site,failure_site(location),result);
    }
    void transfer_exit(Handles& acquire,const Handles& owned,llvm::Value* error_site,std::uint32_t location,Type result) {
        if (acquire.empty() || owned.empty()) return transfer(acquire,owned,error_site,location,result);
        // An edge can carry an existing owner straight through to a phi or
        // return. Cancel only matching SSA values within this transaction,
        // once per owner. Each successor still starts with the full block set.
        Handles release;
        auto cancel=[](auto& incoming,const auto& outgoing,auto& dropped) {
            llvm::SmallDenseMap<llvm::Value*,std::size_t,8> counts;
            for (auto* v:incoming) ++counts[v];
            for (auto* v:outgoing) {
                auto it=counts.find(v);
                if (it!=counts.end() && it->second) --it->second;
                else dropped.push_back(v);
            }
            std::erase_if(incoming,[&](auto* v) {
                auto& remaining=counts[v];
                if (!remaining) return true;
                --remaining;
                return false;
            });
        };
        cancel(acquire.big,owned.big,release.big);
        cancel(acquire.blob,owned.blob,release.blob);
        cancel(acquire.list,owned.list,release.list);
        transfer(acquire,release,error_site,location,result);
    }
    void compare_list_work(const Type& t,llvm::Value* a,llvm::Value* b,llvm::Value* error_site,uint32_t location,const Type& result) {
        if (!t.has_list_equality()) return;
        Handles refs;handles(t,a,refs);handles(t,b,refs);
        auto* code=runtime("syntrel_list_compare_work",i32(),{ptr(),ptr(),i64()},
            {list_context_,pack_refs(refs,acquire_scratch_),b_.getInt64(refs.size())});
        guard_code(b_.CreateICmpEQ(code,status(0)),error_site,location,code,result,Op::Equal);
    }
    llvm::Value* list_status() {return runtime("syntrel_list_status",i32(),{ptr()},{list_context_});}
    llvm::Value* checked_list(llvm::Value* value,llvm::Value* error_site,uint32_t location,const Type& result,
                              std::optional<Op> work_op={}) {
        guard_code(b_.CreateIsNotNull(value),error_site,location,list_status(),result,work_op,list_context_);return value;
    }
    void checked_list_code(llvm::Value* code,llvm::Value* error_site,uint32_t location,const Type& result) {
        guard_transfer(code,error_site,failure_site(location),result,list_context_);
    }
    llvm::Value* blob_status() {return runtime("syntrel_blob_status",i32(),{ptr()},{blob_context_});}
    llvm::Value* checked_blob(llvm::Value* value,llvm::Value* error_site,std::uint32_t location,Type result) {
        guard_code(b_.CreateIsNotNull(value),error_site,location,nullptr,result);
        return value;
    }
    void setup_scratch(const Function& f,const std::vector<bool>& reached) {
        acquire_scratch_=release_scratch_=fixed_scratch_=text_join_scratch_=decimal_status_=float_parse_bits_=nullptr;
        if (!entry_.bigint_runtime && !entry_.blob_runtime && !entry_.list_runtime) return;
        auto count_owned=[](const std::vector<Binding>& bs) {
            std::size_t total=0;
            for (const auto& b:bs) total+=owned_leaves(b.type);
            return total;
        };
        std::size_t acquire=owned_leaves(f.result), release=0, scratch=0, join=0;
        bool big_decimal=false,parse_float=false;
        auto parameters=count_owned(f.parameters);
        std::unordered_map<Reg,Type> types;
        for (auto p:f.parameters) types.emplace(p.id,p.type);
        for (std::size_t n=0;n<f.blocks.size();++n) if (reached[n]) {
            for (auto p:f.blocks[n].parameters) types.emplace(p.id,p.type);
            for (const auto& inst:f.blocks[n].instructions) types.emplace(inst.result.id,inst.result.type);
        }
        for (std::size_t n=0;n<f.blocks.size();++n) if (reached[n]) {
            const auto& block=f.blocks[n];
            std::size_t owned=count_owned(block.parameters);
            for (const auto& inst:block.instructions) {
                auto leaves=owned_leaves(inst.result.type);
                if (leaves) {
                    owned+=leaves;
                    if (inst.op==Op::Array || inst.op==Op::ArrayFill || inst.op==Op::ListToArray || inst.op==Op::ReplaceIndex || inst.op==Op::Index || inst.op==Op::GetIndex || inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::Project || inst.op==Op::ReplaceField
                        || inst.op==Op::SharedGet || inst.op==Op::FunctionWiden || inst.op==Op::MakeVariant || inst.op==Op::VariantProject || inst.op==Op::WrapDistinct || inst.op==Op::UnwrapDistinct || inst.op==Op::TryConstruct || inst.op==Op::EncodeUtf8 || inst.op==Op::DecodeUtf8)
                        acquire=std::max(acquire,leaves);
                    if (inst.op==Op::ConvertExact) {
                        auto source=types.at(inst.operands[0]);
                        if (source.is_big_integer()) acquire=std::max(acquire,std::size_t(1));
                        else scratch=std::max(scratch,static_cast<std::size_t>(byte_count(source)));
                    }
                }
                if (inst.op==Op::TextJoin) join=std::max(join,inst.operands.size());
                if (inst.op==Op::FloatText) scratch=std::max(scratch,std::size_t(SYNTREL_FLOAT_TEXT_CAPACITY));
                if (inst.op==Op::ParseInt)
                    scratch=std::max(scratch,static_cast<std::size_t>(byte_count(inst.result.type.type_arguments[0])));
                if (inst.op==Op::ParseFloat) parse_float=true;
                if (inst.op==Op::IntegerText) {
                    const auto& source=types.at(inst.operands[0]);
                    if (source.is_big_integer()) big_decimal=true;
                    else scratch=std::max(scratch,static_cast<std::size_t>(byte_count(source)));
                }
                if (inst.op==Op::TryConvert) {
                    const auto& source=types.at(inst.operands[0]);
                    const auto& target=inst.result.type.type_arguments[0];
                    const auto& base=target.is_distinct()?target.elements[0]:target;
                    if (base.is_big_integer()) {
                        if (source.is_big_integer()) acquire=std::max(acquire,std::size_t(1));
                        else scratch=std::max(scratch,static_cast<std::size_t>(byte_count(source)));
                    } else if (source.is_big_integer())
                        scratch=std::max(scratch,static_cast<std::size_t>(byte_count(base)));
                }
                if ((inst.op==Op::Equal || inst.op==Op::NotEqual) && types.at(inst.operands[0]).has_list_equality())
                    acquire=std::max(acquire,2*owned_leaves(types.at(inst.operands[0])));
                if (inst.op==Op::Call) acquire=std::max(acquire,count_owned(code_.definitions.at(inst.callee)->parameters));
                if (inst.op==Op::CallIndirect) {
                    const auto& callable=types.at(inst.operands[0]);
                    std::size_t total=0;
                    for (std::size_t i=0;i<callable.parameter_count();++i) total+=owned_leaves(callable.elements[i]);
                    acquire=std::max(acquire,total);
                }
            }
            release=std::max(release,owned+parameters);
            for (const auto& edge:block.exit.edges)
                acquire=std::max(acquire,count_owned(f.blocks[edge.target].parameters));
        }
        if (acquire) acquire_scratch_=b_.CreateAlloca(entry_.list_runtime?static_cast<llvm::Type*>(ref_type()):ptr(),b_.getInt64(acquire),"big.acquire");
        if (release) release_scratch_=b_.CreateAlloca(entry_.list_runtime?static_cast<llvm::Type*>(ref_type()):ptr(),b_.getInt64(release),"big.release");
        if (scratch) fixed_scratch_=b_.CreateAlloca(b_.getInt8Ty(),b_.getInt64(scratch),"big.fixed");
        if (join) text_join_scratch_=b_.CreateAlloca(ptr(),b_.getInt64(join),"text.join");
        if (big_decimal) decimal_status_=b_.CreateAlloca(i32(),nullptr,"decimal.status");
        if (parse_float) float_parse_bits_=b_.CreateAlloca(i64(),nullptr,"float.parse.bits");
    }
    // Only instructions which cannot fail, transfer handles, perform I/O
    // or allocate extra source sites may precede another prepaid step.
    bool plain_step(const Instruction& inst,const std::unordered_map<Reg,Type>& types) const {
        const auto& t=inst.result.type;
        auto scalar=[](const Type& type) {
            return type.is_fixed_integer() || type.kind==TypeKind::Bool || type.is_char();
        };
        switch (inst.op) {
        case Op::Constant: return scalar(t);
        case Op::Not: case Op::IsVariant: return true;
        case Op::BitNot: case Op::BitAnd: case Op::BitOr: case Op::BitXor:
            return t.is_fixed_integer();
        case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
        case Op::Greater: case Op::GreaterEqual:
            return scalar(types.at(inst.operands[0]));
        case Op::ConvertExact:
            return t.is_fixed_integer() && types.at(inst.operands[0]).is_fixed_integer();
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Neg:
            return t.is_fixed_integer() && t.overflow!=OverflowPolicy::Checked;
        case Op::Shr: case Op::Shl:
            return t.is_fixed_integer() && types.at(inst.operands[1]).kind==TypeKind::Unsigned &&
                   (inst.op==Op::Shr || t.overflow!=OverflowPolicy::Checked);
        case Op::Project:
            return !owned_leaves(types.at(inst.operands[0]));
        case Op::Product: case Op::ReplaceField:
            if (!t.invariants.empty()) return false;
            [[fallthrough]];
        case Op::Tuple: case Op::MakeVariant: case Op::Array: case Op::ArrayFill:
            return !owned_leaves(t);
        default: return false;
        }
    }
    void consume(llvm::Value* steps,llvm::Value* error_site,std::uint32_t location,Type return_type,
                 std::size_t count=1) {
        if (process_ && process_limits_.steps==UINT64_MAX) return;
        auto* left=b_.CreateAlignedLoad(i64(),steps,llvm::Align(8),"steps.left");
        auto* enough=b_.CreateICmpUGE(left,b_.getInt64(count));
        if (count==1) {
            guard(enough,error_site,location,SYNTREL_STEP_LIMIT,return_type);
        } else {
            // Only infallible, effect-free operations with consecutive site
            // numbers can share a guard. Report the first unpaid operation.
            auto* at=b_.CreateAdd(site_number(location),b_.CreateTrunc(left,i32()));
            if (iteration_caller_) at=b_.CreateSelect(b_.CreateIsNotNull(iteration_caller_),iteration_caller_,at);
            // Drain the partial budget only on failure. The success path
            // writes the new balance once, including for unlimited calls.
            guard_code_dynamic(enough,error_site,at,status(SYNTREL_STEP_LIMIT),return_type,nullptr,0,steps);
        }
        // A cached JIT body can be called both with and without a budget.
        // Preserve the sentinel across instructions and checked task joins.
        auto* next=b_.CreateSub(left,b_.getInt64(count));
        if (!process_) next=b_.CreateSelect(b_.CreateICmpEQ(left,b_.getInt64(UINT64_MAX)),left,next);
        b_.CreateAlignedStore(next,steps,llvm::Align(8));
    }
    void inventory(const Function& f) {
        const auto& blocks=code_.blocks.at(f.name);
        check_width(f.result,f.span);
        for (auto p : f.parameters) check_width(p.type,f.span);
        for (std::size_t n=0;n<f.blocks.size();++n) if (blocks[n]) {
            for (auto p : f.blocks[n].parameters) check_width(p.type,f.span);
            for (const auto& inst : f.blocks[n].instructions) {
                check_width(inst.result.type,inst.span);
                if (inst.literal && inst.literal->type.is_big_integer()) entry_.bigint_runtime=true;
                if (atomic_arity(inst.op) && !objects::freestanding(module_.getTargetTriple().str()))
                    throw Diagnostic("E_TARGET","shared atomic words require riscv64-none or riscv64-virt",inst.span);
                if (is_virt_io(inst.op) && module_.getTargetTriple().str()!=objects::virt_riscv)
                    throw Diagnostic("E_TARGET","device access requires riscv64-virt",inst.span);
                if (inst.op==Op::TaskGroup) entry_.task_runtime=true;
                if (inst.op==Op::StdinBegin && process_) entry_.blob_runtime=true;
                if (inst.op==Op::ClosureCreate) entry_.list_runtime=true;
                if (is_console_write(inst.op)) entry_.io_runtime=true;
                if (process_ && inst.op==Op::Child) entry_.blob_runtime=true;
                if (process_ && (inst.op==Op::Child || inst.op==Op::ProcessCapture || inst.op==Op::ProcessPipeline)) entry_.capture_runtime=true;
                if (process_ && (inst.op==Op::Tcp || inst.op==Op::TcpClient)) entry_.tcp_runtime=true;
                if (process_ && (inst.op==Op::Tcp || inst.op==Op::TcpClient || inst.op==Op::ReadGroup || is_stream(inst.op) || is_file_read(inst.op) || is_file_write(inst.op))) entry_.files_runtime=true;
            }
        }
    }
    void inventory() {
        const auto& target=module_.getTargetTriple().str();
        const bool bare=objects::freestanding(target);
        for (std::size_t i=0;i<code_.discovered.size();++i) {
            const auto& fn=*code_.discovered[i];
            inventory(fn);
            if (bare) for (auto [needed,name]:objects::runtimes(entry_))
                if (needed) throw Diagnostic("E_TARGET",target+" cannot use runtime "+
                    std::string(name)+" via "+code_.path(i),fn.span);
        }
    }

    // Only partitioned process builds use this internal ABI. The wrapper
    // and each worker own one context. Direct and indirect calls forward
    // its address, including slots they do not themselves use.
    enum RuntimeSlot : unsigned {Big,Blob,List,Console,Files,Capture,Slots};
    llvm::Value* invocation_{};
    bool callable_values_{};
    bool guarded_stack_{};
    bool bare_stack_{};
    llvm::Value* stack_floor_{};
    llvm::Value* thread_floor() {
        auto* window=module_.getNamedGlobal("lang.stack.window");
        if (!window) {
            window=new llvm::GlobalVariable(module_,i64(),true,llvm::GlobalValue::ExternalLinkage,
                body_unit_?nullptr:b_.getInt64(UINT64_MAX),"lang.stack.window");
            window->setVisibility(llvm::GlobalValue::HiddenVisibility);
            if (!body_unit_)
                window->setSection(module_.getTargetTriple().isOSBinFormatMachO()?"__DATA,__lang_stack":".lang_stack");
        }
        // The emitter fills this word after register allocation and spills.
        auto* frame=b_.CreateLoad(i64(),window,true,"stack.frame");
        return runtime("syntrel_stack_floor",i64(),{i64()},{frame});
    }
    llvm::Value* room_for_call(llvm::Value* floor) {
        if (bare_stack_) {
            auto* read=llvm::InlineAsm::get(llvm::FunctionType::get(i64(),false),
                "mv $0, sp","=r,~{memory}",true);
            return b_.CreateICmpUGE(b_.CreateCall(read),floor);
        }
        auto* save=llvm::Intrinsic::getOrInsertDeclaration(&module_,llvm::Intrinsic::stacksave,{ptr()});
        return b_.CreateICmpUGT(b_.CreatePtrToInt(b_.CreateCall(save),i64()),floor);
    }
    // Only the small public ABI stub runs before the first check. Keep the
    // unpacker / worker dispatch (which may spill large aggregates) separate.
    llvm::Function* stack_entry(llvm::Function* outer,llvm::StructType* jobs=nullptr,unsigned count=0) {
        if (!guarded_stack_) return outer;
        auto signature=outer->getFunctionType()->params();
        std::vector<llvm::Type*> types(signature.begin(),signature.end());
        types.push_back(i64());
        auto* body=llvm::Function::Create(llvm::FunctionType::get(i32(),types,false),
            llvm::GlobalValue::InternalLinkage,"lang.checked",module_);
        body->addFnAttr(llvm::Attribute::NoInline);
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"stack.entry",outer));
        auto* floor=thread_floor();
        if (!jobs) {
            auto* site=outer->getArg(process_?3:outer->arg_size()-1);
            wrapper_guard(b_.CreateIsNotNull(site),SYNTREL_BAD_ARGUMENT);
            b_.CreateAlignedStore(status(0),site,llvm::Align(1));
            wrapper_guard(room_for_call(floor),SYNTREL_STACK_LIMIT);
        } else {
            auto* ready=llvm::BasicBlock::Create(context_,"stack.ok",outer);
            auto* failed=llvm::BasicBlock::Create(context_,"stack.failed",outer);
            auto* done=llvm::BasicBlock::Create(context_,"stack.done",outer);
            b_.CreateCondBr(room_for_call(floor),ready,failed);
            b_.SetInsertPoint(failed);
            auto* dispatch=b_.CreateSwitch(outer->getArg(1),done,count);
            for (unsigned i=0;i<count;++i) {
                auto* report=llvm::BasicBlock::Create(context_,"stack.report",outer);
                dispatch->addCase(b_.getInt32(i),report);
                b_.SetInsertPoint(report);
                auto* slot=b_.CreateStructGEP(jobs,outer->getArg(0),3+3*i);
                auto size=module_.getDataLayout().getTypeAllocSize(jobs->getElementType(3+3*i));
                b_.CreateMemSet(slot,b_.getInt8(0),size.getFixedValue(),llvm::Align(1));
                b_.CreateAlignedStore(status(SYNTREL_STACK_LIMIT),slot,llvm::Align(1));
                b_.CreateBr(done);
            }
            b_.SetInsertPoint(done);
            b_.CreateRet(status(2));
            b_.SetInsertPoint(ready);
        }
        std::vector<llvm::Value*> args;
        for (auto& arg:outer->args()) args.push_back(&arg);
        args.push_back(floor);
        b_.CreateRet(b_.CreateCall(body,args));
        return body;
    }
    llvm::StructType* context_type() {
        return llvm::StructType::get(context_,std::vector<llvm::Type*>(Slots,ptr()));
    }
    llvm::Value* make_context(std::array<llvm::Value*,Slots> values) {
        auto* type=context_type();
        auto* ctx=b_.CreateAlloca(type,nullptr,"invocation");
        for (unsigned i=0;i<Slots;++i)
            b_.CreateStore(values[i]?values[i]:null(),b_.CreateStructGEP(type,ctx,i));
        return ctx;
    }
    void forward_context(std::vector<llvm::Value*>& params) {
        if (guarded_stack_) params.push_back(stack_floor_);
        if (partition_) {params.push_back(invocation_);return;}
        if (entry_.bigint_runtime) params.push_back(runtime_context_);
        if (entry_.blob_runtime) params.push_back(blob_context_);
        if (entry_.list_runtime) params.push_back(list_context_);
        if (entry_.io_runtime) params.push_back(console_context_);
        if (entry_.files_runtime) params.push_back(files_remaining_);
        if (entry_.capture_runtime) params.push_back(capture_remaining_);
    }
    // A private pointer ABI is valid only when every large word array
    // originates in the packed input and stays read-only across all calls.
    bool borrow_words_{};
    static bool word_array(const Type& t) {
        return t.is_array() && t.extent>=16 && !t.indirect_array() &&
               t.elements[0].is_fixed_integer() && t.elements[0].bits==64;
    }
    bool input_words(const Type& t) const { return borrow_words_ && word_array(t); }
    bool can_borrow_words() const {
        if (!bare_stack_ || !std::any_of(entry_.parameters.begin(),entry_.parameters.end(),word_array))
            return false;
        for (const auto* f:code_.ordered) {
            if (f->capture_count || word_array(f->result)) return false;
            std::unordered_set<Reg> words;
            for (const auto& p:f->parameters) if (word_array(p.type)) words.insert(p.id);
            for (const auto& block:f->blocks)
                for (const auto& p:block.parameters) if (word_array(p.type)) words.insert(p.id);
            for (const auto& block:f->blocks) for (const auto& inst:block.instructions) {
                if (word_array(inst.result.type) || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate ||
                    inst.op==Op::CallIndirect || !inst.task_callees.empty()) return false;
                if (inst.op==Op::Call || inst.op==Op::Index || inst.op==Op::GetIndex ||
                    inst.op==Op::ArrayLength) continue;
                for (auto r:inst.operands) if (words.contains(r)) return false;
            }
        }
        return true;
    }
    llvm::Type* argument_type(const Type& t) { return input_words(t)?ptr():ty(t); }
    llvm::Function* declare(const Function& f) {
        if (auto it=functions_.find(f.name);it!=functions_.end()) return it->second;
        std::vector<llvm::Type*> params{ptr(),ptr(),i64()};
        if (guarded_stack_) params.push_back(i64());
        if (partition_) params.push_back(ptr());
        else {
            if (entry_.bigint_runtime) params.push_back(ptr());
            if (entry_.blob_runtime) params.push_back(ptr());
            if (entry_.list_runtime) params.push_back(ptr());
            if (entry_.io_runtime) params.push_back(ptr());
            if (entry_.files_runtime) params.push_back(ptr());
            if (entry_.capture_runtime) params.push_back(ptr());
        }
        params.push_back(ptr()); // uniform invocation-local closure environment
        for (std::size_t i=0;i<f.visible_parameter_count();++i) params.push_back(argument_type(f.parameters[i].type));
        auto* signature=llvm::FunctionType::get(result_type(f.result),params,false);
        auto name=partition_?Partition::symbol(f.name):std::to_string(functions_.size());
        auto* native=llvm::Function::Create(signature,partition_?llvm::GlobalValue::ExternalLinkage:
            llvm::GlobalValue::InternalLinkage,"lang.fn."+name,module_);
        if (partition_) native->setVisibility(llvm::GlobalValue::HiddenVisibility);
        if (bare_stack_) native->addParamAttr(1,llvm::Attribute::getWithAlignment(context_,llvm::Align(4)));
        functions_.emplace(f.name,native);
        return native;
    }
    llvm::Function* target_function(const std::string& name) {
        return declare(*code_.definitions.at(name));
    }
    llvm::Intrinsic::ID overflow_intrinsic(Op op, bool sign) {
        switch (op) {
        case Op::Add: return sign?llvm::Intrinsic::sadd_with_overflow:llvm::Intrinsic::uadd_with_overflow;
        case Op::Sub: return sign?llvm::Intrinsic::ssub_with_overflow:llvm::Intrinsic::usub_with_overflow;
        case Op::Mul: return sign?llvm::Intrinsic::smul_with_overflow:llvm::Intrinsic::umul_with_overflow;
        default: codegen_error("invalid checked arithmetic operation");
        }
    }
    llvm::Value* negative(llvm::Value* value,Type t) {
        return t.is_signed()?b_.CreateICmpSLT(value,zero(t)):b_.getFalse();
    }
    llvm::Value* saturate(Type t,llvm::Value* negative_result) {
        auto min=t.is_signed()?llvm::APInt::getSignedMinValue(t.bits):llvm::APInt(t.bits,0);
        auto max=t.is_signed()?llvm::APInt::getSignedMaxValue(t.bits):llvm::APInt::getAllOnes(t.bits);
        return b_.CreateSelect(negative_result,llvm::ConstantInt::get(context_,min),llvm::ConstantInt::get(context_,max));
    }
    llvm::Value* finish_overflow(Type t,llvm::Value* value,llvm::Value* overflow,llvm::Value* negative_result,
                                  llvm::Value* error_site,std::uint32_t location,Type return_type) {
        if (t.overflow==OverflowPolicy::Checked)
            guard(b_.CreateNot(overflow),error_site,location,SYNTREL_OVERFLOW,return_type);
        else if (t.overflow==OverflowPolicy::Saturating)
            return b_.CreateSelect(overflow,saturate(t,negative_result),value);
        return value;
    }
    llvm::Value* arithmetic(Op op,Type t,llvm::Value* a,llvm::Value* b,
                              llvm::Value* error_site,std::uint32_t location,Type return_type) {
        if (t.overflow==OverflowPolicy::Wrapping) {
            if (op==Op::Add) return b_.CreateAdd(a,b);
            if (op==Op::Sub) return b_.CreateSub(a,b);
            return b_.CreateMul(a,b);
        }
        auto* intrinsic=llvm::Intrinsic::getOrInsertDeclaration(&module_,overflow_intrinsic(op,t.is_signed()),{ty(t)});
        auto* evaluated=b_.CreateCall(intrinsic,{a,b});
        auto* value=b_.CreateExtractValue(evaluated,{0});
        auto* overflow=b_.CreateExtractValue(evaluated,{1});
        llvm::Value* sign=b_.getFalse();
        if (op==Op::Sub && !t.is_signed()) sign=b_.getTrue();
        else if (t.is_signed()) sign=op==Op::Mul?b_.CreateXor(negative(a,t),negative(b,t)):negative(a,t);
        return finish_overflow(t,value,overflow,sign,error_site,location,return_type);
    }
    // Restoring unsigned long division for non-native bit widths.
    // LLVM's target legalization for arbitrary-width udiv/urem is not a
    // portable contract. This loop uses only add/sub, comparison and
    // constant shifts with a widened remainder (not an arbitrary libcall).
    std::pair<llvm::Value*,llvm::Value*> unsigned_divrem(llvm::Value* a,llvm::Value* den,unsigned bits) {
        if (bits<=64) return {b_.CreateUDiv(a,den),b_.CreateURem(a,den)};
        auto* int_ty=llvm::IntegerType::get(context_,bits);
        auto* rem_ty=llvm::IntegerType::get(context_,bits+1);
        auto* den_wide=b_.CreateZExt(den,rem_ty);
        auto* before=b_.GetInsertBlock();
        auto* function=before->getParent();
        auto* loop=llvm::BasicBlock::Create(context_,"divide.loop",function);
        auto* done=llvm::BasicBlock::Create(context_,"divide.done",function);
        b_.CreateBr(loop);
        b_.SetInsertPoint(loop);
        auto* count=b_.CreatePHI(i32(),2,"divide.count");
        auto* numerator=b_.CreatePHI(int_ty,2,"divide.numerator");
        auto* quotient=b_.CreatePHI(int_ty,2,"divide.quotient");
        auto* remainder=b_.CreatePHI(rem_ty,2,"divide.remainder");
        count->addIncoming(b_.getInt32(bits),before);
        numerator->addIncoming(a,before);
        quotient->addIncoming(llvm::ConstantInt::get(int_ty,0),before);
        remainder->addIncoming(llvm::ConstantInt::get(rem_ty,0),before);

        auto* high=b_.CreateZExt(b_.CreateLShr(numerator,bits-1),rem_ty);
        auto* partial=b_.CreateOr(b_.CreateShl(remainder,1),high);
        auto* enough=b_.CreateICmpUGE(partial,den_wide);
        auto* next_rem=b_.CreateSelect(enough,b_.CreateSub(partial,den_wide),partial);
        auto* next_q=b_.CreateOr(b_.CreateShl(quotient,1),b_.CreateZExt(enough,int_ty));
        auto* next_num=b_.CreateShl(numerator,1);
        auto* next_count=b_.CreateSub(count,b_.getInt32(1));
        count->addIncoming(next_count,loop);
        numerator->addIncoming(next_num,loop);
        quotient->addIncoming(next_q,loop);
        remainder->addIncoming(next_rem,loop);
        b_.CreateCondBr(b_.CreateICmpNE(next_count,b_.getInt32(0)),loop,done);
        b_.SetInsertPoint(done);
        return {next_q,b_.CreateTrunc(next_rem,int_ty)};
    }
    llvm::Value* division(Op op,Type t,llvm::Value* a,llvm::Value* den,
                            llvm::Value* error_site,std::uint32_t location,Type return_type) {
        guard(b_.CreateICmpNE(den,zero(t)),error_site,location,SYNTREL_DIVIDE_ZERO,return_type);
        if (!t.is_signed()) {
            auto [q,r]=unsigned_divrem(a,den,t.bits);
            return op==Op::FloorDiv?q:r;
        }
        // Use unsigned magnitudes, including abs(MIN), so even i1 never
        // evaluates a signed MIN / -1 operation in LLVM.
        auto* aneg=negative(a,t);
        auto* bneg=negative(den,t);
        auto* sign=b_.CreateXor(aneg,bneg);
        auto* abs_a=b_.CreateSelect(aneg,b_.CreateNeg(a),a);
        auto* abs_b=b_.CreateSelect(bneg,b_.CreateNeg(den),den);
        auto* overflow=b_.CreateAnd(b_.CreateICmpEQ(a,llvm::ConstantInt::get(context_,llvm::APInt::getSignedMinValue(t.bits))),
                                    b_.CreateICmpEQ(den,llvm::ConstantInt::get(context_,llvm::APInt::getAllOnes(t.bits))));
        if (op==Op::FloorDiv && t.overflow==OverflowPolicy::Checked)
            guard(b_.CreateNot(overflow),error_site,location,SYNTREL_OVERFLOW,return_type);
        auto [q,r]=unsigned_divrem(abs_a,abs_b,t.bits);
        auto* adjust=b_.CreateAnd(sign,b_.CreateICmpNE(r,zero(t)));
        if (op==Op::Mod) {
            auto* trunc_r=b_.CreateSelect(aneg,b_.CreateNeg(r),r);
            return b_.CreateAdd(trunc_r,b_.CreateSelect(adjust,den,zero(t)));
        }
        auto* trunc_q=b_.CreateSelect(sign,b_.CreateNeg(q),q);
        auto* floor_q=b_.CreateSub(trunc_q,b_.CreateZExtOrTrunc(adjust,ty(t)));
        if (t.overflow==OverflowPolicy::Saturating)
            return b_.CreateSelect(overflow,saturate(t,b_.getFalse()),floor_q);
        return floor_q;
    }
    llvm::Value* shift(Op op,Type t,llvm::Value* a,Type count_type,llvm::Value* count,
                         llvm::Value* error_site,std::uint32_t location,Type return_type) {
        if (count_type.is_signed())
            guard(b_.CreateNot(negative(count,count_type)),error_site,location,SYNTREL_NEGATIVE_SHIFT,return_type);
        unsigned comparison_bits=std::max(count_type.bits,static_cast<unsigned>(std::bit_width(t.bits)));
        auto* compare_ty=llvm::IntegerType::get(context_,comparison_bits);
        auto* wide=b_.CreateZExtOrTrunc(count,compare_ty);
        auto* large=b_.CreateICmpUGE(wide,llvm::ConstantInt::get(compare_ty,t.bits));
        // LLVM shift operands must be strictly less than the width. Select
        // a safe count before computing even the ultimately unused branch.
        auto* safe_count=b_.CreateZExtOrTrunc(b_.CreateSelect(large,llvm::ConstantInt::get(compare_ty,0),wide),ty(t));
        auto* sign=negative(a,t);
        if (op==Op::Shr) {
            auto* shifted=t.is_signed()?b_.CreateAShr(a,safe_count):b_.CreateLShr(a,safe_count);
            auto* extension=b_.CreateSelect(sign,llvm::ConstantInt::get(context_,llvm::APInt::getAllOnes(t.bits)),zero(t));
            return b_.CreateSelect(large,extension,shifted);
        }
        auto* shifted=b_.CreateShl(a,safe_count);
        auto* value=b_.CreateSelect(large,zero(t),shifted);
        if (t.overflow==OverflowPolicy::Wrapping) return value;
        auto* reverse=t.is_signed()?b_.CreateAShr(shifted,safe_count):b_.CreateLShr(shifted,safe_count);
        auto* overflow=b_.CreateSelect(large,b_.CreateICmpNE(a,zero(t)),b_.CreateICmpNE(reverse,a));
        return finish_overflow(t,value,overflow,sign,error_site,location,return_type);
    }
    llvm::Value* big_literal(const Value& literal,llvm::Value* site_ptr,std::uint32_t location,Type result) {
        std::vector<std::uint8_t> bytes;
        auto bits=literal.bits.getBitWidth();
        for (std::uint64_t pos=0;pos<bits;pos+=8) {
            auto i=static_cast<unsigned>(pos);
            bytes.push_back(static_cast<std::uint8_t>(literal.bits.extractBitsAsZExtValue(std::min(8u,bits-i),i)));
        }
        auto* init=llvm::ConstantDataArray::get(context_,bytes);
        auto* data=new llvm::GlobalVariable(module_,init->getType(),true,llvm::GlobalValue::PrivateLinkage,init,"big.literal");
        auto* value=runtime("syntrel_big_from_bits",ptr(),{ptr(),i32(),i32(),ptr()},
                            {runtime_context_,b_.getInt32(bits),b_.getInt32(1),data});
        return checked_big(value,site_ptr,location,result);
    }
    llvm::Value* list_literal(const Value& v,llvm::Value* site_ptr,uint32_t location,const Type& result) {
        // Serialize only the compile-time constant into immutable module
        // data. The execution representation is always typed slots. A
        // cached wire size bounds a shared DAG before host expansion.
        NativeEntry wire{"list.literal",entry_.sites.at(location-1).span,{v.type},v.type,v.resources().wire_bytes,8,{}};
        auto packed=pack_arguments(wire,{v});
        auto* data=metadata(llvm::ConstantDataArray::get(context_,packed),"list.literal");
        auto* offset=entry_alloca(i64(),"list.literal.offset");
        b_.CreateStore(b_.getInt64(0),offset);
        auto check=[&](llvm::Value* condition,llvm::Value* code) {
            guard_code(condition,site_ptr,location,code,result);
        };
        return decode(v.type,data,b_.getInt64(packed.size()),offset,check);
    }
    llvm::Value* literal(const Value& v,llvm::Value* site_ptr,std::uint32_t location,const Type& result) {
        if (v.type.heap_sequence()) return list_literal(v,site_ptr,location,result);
        if (v.type.is_big_integer()) return big_literal(v,site_ptr,location,result);
        if (v.type.is_blob()) {
            llvm::Constant* data=null();
            if (!v.data.empty()) {
                auto* init=llvm::ConstantDataArray::getString(context_,llvm::StringRef(v.data.bytes()),false);
                data=new llvm::GlobalVariable(module_,init->getType(),true,llvm::GlobalValue::PrivateLinkage,init,"blob.literal");
            }
            auto* value=runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                                {blob_context_,data,b_.getInt64(v.data.size()),b_.getInt32(v.type.is_text())});
            return checked_blob(value,site_ptr,location,result);
        }
        if (v.type.is_sum()) {
            auto tag=static_cast<unsigned>(v.bits.getZExtValue());
            llvm::Value* aggregate=b_.CreateInsertValue(zero(v.type),b_.getInt32(tag),{0});
            llvm::Value* payload=zero(v.type.elements[tag]);
            for (unsigned i=0;i<v.elements.size();++i)
                payload=b_.CreateInsertValue(payload,literal(v.elements[i],site_ptr,location,result),{i});
            return b_.CreateInsertValue(aggregate,payload,{tag+1});
        }
        if (!v.type.is_storage_product()) return llvm::ConstantInt::get(context_,v.bits);
        llvm::Value* aggregate=zero(v.type);
        for (unsigned i=0;i<v.elements.size();++i)
            aggregate=b_.CreateInsertValue(aggregate,literal(v.elements[i],site_ptr,location,result),{i});
        return aggregate;
    }
    llvm::Value* big_convert(llvm::Value* arg,Type from,llvm::Value* site_ptr,std::uint32_t location,Type result) {
        if (from.is_big_integer()) {
            transfer(Handles{{arg},{},{}},{},site_ptr,location,result);
            return arg;
        }
        auto* packed_type=llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(from)*8));
        auto* packed=b_.CreateZExtOrTrunc(arg,packed_type);
        b_.CreateAlignedStore(byte_order(packed,true),fixed_scratch_,llvm::Align(1));
        auto* value=runtime("syntrel_big_from_bits",ptr(),{ptr(),i32(),i32(),ptr()},
                            {runtime_context_,b_.getInt32(from.bits),b_.getInt32(from.is_signed()),fixed_scratch_});
        return checked_big(value,site_ptr,location,result);
    }
    // Compare an integer register to a mathematical, canonical signed
    // constant without a conversion that might allocate or overflow.
    llvm::Value* bound_check(llvm::Value* value,const Type& source,const llvm::APInt& bound,bool lower) {
        if (source.is_big_integer()) {
            auto* order=compare_big_constant(value,bound);
            return lower?b_.CreateICmpSGE(order,b_.getInt32(0)):b_.CreateICmpSLE(order,b_.getInt32(0));
        }
        auto constant=Value::big_integer(bound);
        if (!numeric::representable(constant,source))
            return b_.getInt1(lower==bound.isNegative());
        auto* rhs=llvm::ConstantInt::get(context_,numeric::convert_exact(constant,source).bits);
        if (source.is_signed()) return lower?b_.CreateICmpSGE(value,rhs):b_.CreateICmpSLE(value,rhs);
        return lower?b_.CreateICmpUGE(value,rhs):b_.CreateICmpULE(value,rhs);
    }
    static llvm::APInt math_bound(const llvm::APInt& bits,bool signed_type) {
        return signed_type?bits.sextOrTrunc(bits.getSignificantBits()):bits.zextOrTrunc(bits.getActiveBits()+1);
    }
    llvm::Value* result_ok(const Type& result,llvm::Value* value) {
        auto* payload=b_.CreateInsertValue(zero(result.elements[0]),value,{0});
        return b_.CreateInsertValue(zero(result),payload,{1});
    }
    llvm::Value* result_error_value(const Type& result,llvm::Value* error) {
        auto* payload=b_.CreateInsertValue(zero(result.elements[1]),error,{0});
        return b_.CreateInsertValue(b_.CreateInsertValue(zero(result),b_.getInt32(1),{0}),payload,{2});
    }
    llvm::Value* result_error(const Type& result,llvm::Value* tag) {
        return result_error_value(result,b_.CreateInsertValue(zero(result.type_arguments[1]),tag,{0}));
    }
    // Keep diagnostic work in the cold branch. Use the original index:
    // normalized_index saturates values outside the runtime's signed range.
    void guard_index(llvm::Value* valid,llvm::Value* error_site,uint32_t location,const Type& result,
                     llvm::Value* raw,const Type* type,auto length,bool text=false,Op mutation=Op::Index) {
        if (!failure_details_) {
            if (mutation!=Op::Index) guard_code(valid,error_site,location,list_status(),result);
            else guard(valid,error_site,location,SYNTREL_INDEX,result);
            return;
        }
        auto* fn=b_.GetInsertBlock()->getParent();
        auto* ok=llvm::BasicBlock::Create(context_,"index.ok",fn);
        auto* bad=llvm::BasicBlock::Create(context_,"index.error",fn);
        b_.CreateCondBr(valid,ok,bad);
        b_.SetInsertPoint(bad);
        if (mutation!=Op::Index) {
            // A failed consuming mutation leaves its input alive. Only an
            // index failure needs the length. Preserve all budget errors.
            auto* code=list_status();
            guard_code(b_.CreateICmpEQ(code,status(SYNTREL_INDEX)),error_site,location,code,result,mutation);
        }
        using Info=detail::ProcessFailure;
        auto* wide=b_.getIntNTy(128);
        llvm::Value* bits;
        llvm::Value* overflow=b_.getFalse();
        bool sign=!type || type->is_signed();
        if (type && type->is_big_integer()) {
            // The failure returns immediately. Reuse one slot per function.
            auto*& scratch=slot_scratch_[wide];
            if (!scratch) scratch=entry_alloca(wide,"index.bits");
            runtime("syntrel_big_write_fixed",b_.getVoidTy(),{ptr(),i32(),ptr()},{raw,b_.getInt32(128),scratch});
            bits=byte_order(b_.CreateLoad(wide,scratch),true);
            // Encoded size includes a four-byte signed width.
            overflow=b_.CreateICmpUGT(runtime("syntrel_big_encoded_size",i64(),{ptr()},{raw}),b_.getInt64(20));
        } else {
            bits=sign?b_.CreateSExtOrTrunc(raw,wide):b_.CreateZExtOrTrunc(raw,wide);
            if (raw->getType()->getIntegerBitWidth()>128) {
                auto* restored=sign?b_.CreateSExt(bits,raw->getType()):b_.CreateZExt(bits,raw->getType());
                overflow=b_.CreateICmpNE(raw,restored);
            }
        }
        llvm::Value* flags=b_.CreateSelect(overflow,b_.getInt32(Info::Wide),b_.getInt32(0));
        if (sign) {
            auto* negative=b_.CreateICmpSLT(bits,llvm::ConstantInt::get(wide,0));
            flags=b_.CreateOr(flags,b_.CreateSelect(negative,b_.getInt32(Info::Negative),b_.getInt32(0)));
            bits=b_.CreateSelect(negative,b_.CreateNeg(bits),bits);
        }
        if (index_calculation_) flags=b_.CreateOr(flags,b_.getInt32(Info::Computed));
        if (text) flags=b_.CreateOr(flags,b_.getInt32(Info::Text));
        if (mutation==Op::ListInsert) flags=b_.CreateOr(flags,b_.getInt32(Info::Insert));
        b_.CreateStore(b_.CreateOr(flags,b_.getInt32(Info::Present)),failure_field(error_site,1));
        b_.CreateStore(b_.CreateTrunc(bits,i64()),failure_field(error_site,2));
        b_.CreateStore(b_.CreateTrunc(b_.CreateLShr(bits,64),i64()),failure_field(error_site,3));
        b_.CreateStore(length(),failure_field(error_site,4));
        b_.CreateStore(b_.getInt32(index_parameter_),failure_field(error_site,5));
        // A computed index has no forwarding parameter. The unwinder
        // preserves its producer site through every caller and task join.
        b_.CreateStore(site_number(index_calculation_),failure_field(error_site,6));
        b_.CreateAlignedStore(failure_site(location),error_site,llvm::Align(1));
        b_.CreateRet(outcome(result,status(SYNTREL_INDEX),zero(result)));
        b_.SetInsertPoint(ok);
    }
    llvm::Value* normalized_index(llvm::Value* value,const Type& source) {
        constexpr auto maximum=static_cast<std::uint64_t>(INT64_MAX);
        auto* max=b_.getInt64(maximum);
        auto* min=b_.getInt64(static_cast<std::uint64_t>(-INT64_MAX));
        if (source.is_big_integer()) {
            auto* magnitude=runtime("syntrel_big_count",i64(),{ptr()},{value});
            auto* clamped=b_.CreateSelect(b_.CreateICmpUGT(magnitude,max),max,magnitude);
            auto* sign=runtime("syntrel_big_negative",i32(),{ptr()},{value});
            return b_.CreateSelect(b_.CreateICmpNE(sign,b_.getInt32(0)),b_.CreateNeg(clamped),clamped);
        }
        auto* converted=source.is_signed()?b_.CreateSExtOrTrunc(value,i64()):b_.CreateZExtOrTrunc(value,i64());
        auto upper=llvm::APInt(64,maximum);
        auto lower=-upper;
        return b_.CreateSelect(bound_check(value,source,lower,true),
            b_.CreateSelect(bound_check(value,source,upper,false),converted,max),min);
    }
    llvm::Value* array_index(const Instruction& inst,const Type& source,const Type& count_type,
                             llvm::Value* array,llvm::Value* count,llvm::Value* error_site,
                             std::uint32_t location,const Type& return_type) {
        auto* idx=normalized_index(count,count_type);
        auto valid=[&]{ return b_.CreateICmpULT(idx,b_.getInt64(source.extent)); };
        const auto& element=source.elements[0];
        // Allocate a bounded fixed slot in the function entry, never
        // dynamically in a loop. Only the checked success path loads.
        // Mark just the scratch storage live through the load. The SSA
        // result (including any handles) is independent of that storage.
        auto read=[&]() -> llvm::Value* {
            auto& entry=b_.GetInsertBlock()->getParent()->getEntryBlock();
            llvm::IRBuilder<> allocation(&entry,entry.begin());
            if (input_words(source))
                return b_.CreateLoad(ty(element),b_.CreateGEP(ty(source),array,{b_.getInt64(0),idx}));
            auto* slot=allocation.CreateAlloca(ty(source),nullptr,"array.index.slot");
            b_.CreateLifetimeStart(slot);
            b_.CreateStore(array,slot);
            auto* result=b_.CreateLoad(ty(element),b_.CreateGEP(ty(source),slot,{b_.getInt64(0),idx}));
            b_.CreateLifetimeEnd(slot);
            return result;
        };
        llvm::Value* selected=nullptr;
        if (inst.op==Op::Index) {
            if (!proven_index(inst)) guard_index(valid(),error_site,location,return_type,count,&count_type,
                                                 [&]{return b_.getInt64(source.extent);});
            selected=source.extent?read():zero(element);
        } else if (!source.extent) selected=zero(inst.result.type);
        else {
            auto* function=b_.GetInsertBlock()->getParent();
            auto* yes=llvm::BasicBlock::Create(context_,"array.index.some",function);
            auto* no=llvm::BasicBlock::Create(context_,"array.index.none",function);
            auto* join=llvm::BasicBlock::Create(context_,"array.index.join",function);
            b_.CreateCondBr(valid(),yes,no);
            b_.SetInsertPoint(yes);
            auto* element_value=read();
            auto* payload=b_.CreateInsertValue(zero(inst.result.type.elements[1]),element_value,{0});
            auto* some=b_.CreateInsertValue(b_.CreateInsertValue(zero(inst.result.type),b_.getInt32(1),{0}),payload,{2});
            b_.CreateBr(join);
            b_.SetInsertPoint(no); b_.CreateBr(join);
            b_.SetInsertPoint(join);
            auto* phi=b_.CreatePHI(ty(inst.result.type),2);
            phi->addIncoming(some,yes);phi->addIncoming(zero(inst.result.type),no);
            selected=phi;
        }
        Handles copied;
        handles(inst.result.type,selected,copied);
        transfer(copied,{},error_site,location,return_type);
        return selected;
    }
    llvm::Value* array_write(const Instruction& inst,const Type& source,const Type& count_type,
                             const std::vector<llvm::Value*>& args,llvm::Value* error_site,
                             std::uint32_t location,const Type& return_type) {
        auto* idx=normalized_index(args[1],count_type);
        if (!proven_index(inst))
            guard_index(b_.CreateICmpULT(idx,b_.getInt64(source.extent)),error_site,location,return_type,
                        args[1],&count_type,[&]{return b_.getInt64(source.extent);});
        if (inst.op==Op::CheckIndex) return idx;
        llvm::Value* value=zero(source);
        if (source.extent) {
            auto& entry=b_.GetInsertBlock()->getParent()->getEntryBlock();
            llvm::IRBuilder<> allocation(&entry,entry.begin());
            // The complete replacement is loaded before the slot can be reused.
            auto* slot=allocation.CreateAlloca(ty(source),nullptr,"array.replace.slot");
            b_.CreateLifetimeStart(slot);
            b_.CreateStore(args[0],slot);
            b_.CreateStore(args[2],b_.CreateGEP(ty(source),slot,{b_.getInt64(0),idx}));
            value=b_.CreateLoad(ty(source),slot);
            b_.CreateLifetimeEnd(slot);
        }
        Handles copied;
        handles(source,value,copied);
        transfer(copied,{},error_site,location,return_type);
        return value;
    }
    llvm::Value* heap_array(const Type& array,llvm::Value* slots,bool repeat,
                            llvm::Value* error_site,uint32_t location,const Type& result) {
        auto* descriptor=list_descriptor(array.elements.front());
        auto* count=b_.getInt64(array.extent);
        auto* value=repeat?runtime("syntrel_list_repeat",ptr(),{ptr(),ptr(),ptr(),i64()},
                                   {list_context_,descriptor,slots,count}):
                           runtime("syntrel_list_create",ptr(),{ptr(),ptr(),ptr(),i64(),i32()},
                                   {list_context_,descriptor,slots,count,b_.getInt32(1)});
        return checked_list(value,error_site,location,result,Op::Array);
    }
    llvm::Value* list_construct(const Instruction& inst,const std::vector<llvm::Value*>& args,
                               const std::unordered_map<Reg,Type>& types,
                               llvm::Value* error_site,uint32_t location,const Type& result) {
        const auto& element=inst.result.type.elements[0];
        auto* descriptor=list_descriptor(element);
        auto* count=b_.getInt64(inst.index?*inst.index:args.size());
        std::vector<llvm::Value*> lengths(inst.index?args.size():0);
        if (inst.index) {
            llvm::Value* remaining=count;
            for (std::size_t i=0;i<args.size();++i) {
                if (types.at(inst.operands[i])!=element) lengths[i]=list_length(args[i]);
                auto* n=lengths[i]?lengths[i]:b_.getInt64(1);
                guard(b_.CreateICmpULE(n,remaining),error_site,location,SYNTREL_INTERNAL,result);
                remaining=b_.CreateSub(remaining,n);
            }
            guard(b_.CreateICmpEQ(remaining,b_.getInt64(0)),error_site,location,SYNTREL_INTERNAL,result);
        }
        // Both passes borrow slots directly. A run uses one loop regardless
        // of its length and the final builder allocates exactly once.
        auto visit=[&](auto emit) {
            for (std::size_t i=0;i<args.size();++i) {
                if (!inst.index || !lengths[i]) emit(element_slot(element,args[i]));
                else fold(lengths[i],b_.getFalse(),[&](llvm::Value* j,llvm::Value* state) {
                    emit(list_address(args[i],j));
                    return state;
                });
            }
        };
        auto* charge=entry_alloca(charge_type(),"list.constructor.charge");
        b_.CreateStore(llvm::Constant::getNullValue(charge_type()),charge);
        visit([&](llvm::Value* slot) {
            auto* code=runtime("syntrel_list_measure_slot",i32(),{ptr(),ptr(),ptr(),ptr()},
                {list_context_,descriptor,slot,charge});
            checked_list_code(code,error_site,location,result);
        });
        auto* builder=checked_list(runtime("syntrel_list_begin",ptr(),{ptr(),ptr(),i64(),ptr()},
            {list_context_,descriptor,count,charge}),error_site,location,result,inst.op);
        visit([&](llvm::Value* slot) {
            auto* code=runtime("syntrel_list_put",i32(),{ptr(),ptr(),ptr()},
                {list_context_,builder,slot});
            checked_list_code(code,error_site,location,result);
        });
        return checked_list(runtime("syntrel_list_finish",ptr(),{ptr(),ptr()},{list_context_,builder}),error_site,location,result,inst.op);
    }
    llvm::Value* byte_order(llvm::Value* packed,bool little) {
        auto bits=packed->getType()->getIntegerBitWidth();
        if (bits==8 || little==module_.getDataLayout().isLittleEndian()) return packed;
        // llvm.bswap requires an even byte count. Discard the extra low byte after swapping.
        auto* width=b_.getIntNTy(bits+(bits%16));
        auto* swap=llvm::Intrinsic::getOrInsertDeclaration(&module_,llvm::Intrinsic::bswap,{width});
        llvm::Value* reversed=b_.CreateCall(swap,{b_.CreateZExtOrTrunc(packed,width)});
        if (bits%16) reversed=b_.CreateTrunc(b_.CreateLShr(reversed,8),packed->getType());
        return reversed;
    }
    llvm::Value* read_number_bytes(const Type& result,llvm::Value* source,bool little,llvm::Value* offset) {
        const auto& target=result.type_arguments.front();
        auto count=byte_count(target);
        auto* start=b_.GetInsertBlock();
        auto* read=llvm::BasicBlock::Create(context_,"bytes.read",start->getParent());
        auto* done=llvm::BasicBlock::Create(context_,"bytes.done",start->getParent());
        auto* size=blob_length(source);
        // Avoid offset + count overflow. Only form a field address on the valid path.
        auto* valid=offset?b_.CreateAnd(b_.CreateICmpUGE(size,b_.getInt64(count)),
                                       b_.CreateICmpULE(offset,b_.CreateSub(size,b_.getInt64(count)))):
                           b_.CreateICmpEQ(size,b_.getInt64(count));
        b_.CreateCondBr(valid,read,done);
        b_.SetInsertPoint(read);
        auto* data=blob_data(source);
        if (offset) data=b_.CreateGEP(b_.getInt8Ty(),data,offset);
        auto* width=b_.getIntNTy(count*8);
        auto* packed=byte_order(b_.CreateAlignedLoad(width,data,llvm::Align(1)),little);
        auto* value=b_.CreateTruncOrBitCast(packed,ty(target));
        auto* canonical=b_.CreateIntCast(value,width,target.is_signed());
        auto* none=zero(result);
        auto* some=b_.CreateInsertValue(b_.CreateInsertValue(none,b_.getInt32(1),{0}),value,{2,0});
        auto* option=b_.CreateSelect(b_.CreateICmpEQ(canonical,packed),some,none);
        b_.CreateBr(done);
        b_.SetInsertPoint(done);
        auto* phi=b_.CreatePHI(ty(result),2);
        phi->addIncoming(none,start);
        phi->addIncoming(option,read);
        return phi;
    }
    // Index followed by a consuming field access has no other observer of
    // the whole slot. Keep both MIR step sites and the full temporary peak.
    static bool can_project_slot(const Instruction& inst,const Instruction& next) {
        if (inst.op!=Op::Index || !inst.result.type.is_product() || next.op!=Op::Project ||
            next.operands[0]!=inst.result.id || next.transferred.empty()) return false;
        const auto& all=inst.result.type;
        const auto& keep=next.result.type;
        const auto big=all.bigint_leaves(),blobs=all.blob_leaves(),lists=all.list_leaves();
        // Homogeneous batches already use direct kind-specific helpers.
        if ((big!=0)+(blobs!=0)+(lists!=0)<2) return false;
        return owned_leaves(keep)<=1 && big-keep.bigint_leaves()<=1 &&
            blobs-keep.blob_leaves()<=2 && lists-keep.list_leaves()<=2;
    }
    void project_slot(const Type& element,unsigned field,llvm::Value* value,
                      llvm::Value* error_site,uint32_t location,const Type& result) {
        const auto& fields=element.elements;
        Handles keep,rest;
        for (unsigned i=0;i<fields.size();++i) if (owned_leaves(fields[i]))
            handles(fields[i],b_.CreateExtractValue(value,{i}),i==field?keep:rest);
        auto at=[&](const auto& group,size_t i)->llvm::Value* {return i<group.size()?group[i]:null();};
        auto kind=!keep.big.empty()?SYNTREL_PAYLOAD_BIG:!keep.list.empty()?SYNTREL_PAYLOAD_LIST:SYNTREL_PAYLOAD_BLOB;
        auto* selected=!keep.big.empty()?keep.big[0]:!keep.list.empty()?keep.list[0]:at(keep.blob,0);
        auto* code=runtime("syntrel_list_project",i32(),{ptr(),ptr(),i32(),ptr(),ptr(),ptr(),ptr(),ptr()},
            {list_context_,selected,b_.getInt32(kind),at(rest.big,0),at(rest.blob,0),at(rest.blob,1),at(rest.list,0),at(rest.list,1)});
        checked_list_code(code,error_site,location,result);
    }
    llvm::Value* list_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,
                          const std::unordered_map<Reg,Type>& types,llvm::Value* error_site,uint32_t location,const Type& result,
                          const Instruction* projection=nullptr,llvm::Value* checked_slot=nullptr) {
        const auto& source=types.at(inst.operands[0]);
        const auto& element=source.elements[0];
        auto* list=args[0];
        switch (inst.op) {
        case Op::ListLength:return list_length(list);
        case Op::ListToArray: {
            const auto& array=inst.result.type;
            guard(b_.CreateICmpEQ(list_length(list),b_.getInt64(array.extent)),error_site,location,SYNTREL_INDEX,result);
            // List slots are contiguous with the target element allocation
            // stride. A zero-size aggregate needs no address, even for [].
            if (array.indirect_array())
                return heap_array(array,list_address(list,b_.getInt64(0)),false,error_site,location,result);
            auto* value=array.extent?load_slot(array,list_address(list,b_.getInt64(0))):zero(array);
            Handles copied;
            handles(array,value,copied);
            transfer(copied,{},error_site,location,result);
            return value;
        }
        case Op::Add:return checked_list(runtime("syntrel_list_concat",ptr(),{ptr(),ptr(),ptr()},
            {list_context_,list,args[1]}),error_site,location,result,inst.op);
        case Op::ListAppend:
            if (auto it=reservations_.find(inst.result.id);it!=reservations_.end())
                return checked_list(runtime("syntrel_list_append_reserved",ptr(),{ptr(),ptr(),ptr(),i64()},
                    {list_context_,list,element_slot(element,args[1]),b_.getInt64(it->second)}),error_site,location,result,inst.op);
            return checked_list(runtime(inst.transferred.empty()?"syntrel_list_append":"syntrel_list_append_owned",ptr(),{ptr(),ptr(),ptr()},
            {list_context_,list,element_slot(element,args[1])}),error_site,location,result,inst.op);
        case Op::CheckIndex:case Op::ReplaceIndex: {
            auto* index=normalized_index(args[1],types.at(inst.operands[1]));
            auto* size=list_length(list);
            guard_index(b_.CreateICmpULT(index,size),error_site,location,result,args[1],
                        &types.at(inst.operands[1]),[&]{return size;});
            if (inst.op==Op::CheckIndex) return index;
            return checked_list(runtime("syntrel_list_replace",ptr(),{ptr(),ptr(),i64(),ptr()},
                {list_context_,list,index,element_slot(element,args[2])}),error_site,location,result,inst.op);
        }
        case Op::Index:case Op::GetIndex: {
            auto* address=checked_slot?checked_slot:list_address(list,normalized_index(args[1],types.at(inst.operands[1])));
            auto* valid=b_.CreateIsNotNull(address);
            llvm::Value* selected;
            if (inst.op==Op::Index) {
                if (!checked_slot)
                    guard_index(valid,error_site,location,result,args[1],&types.at(inst.operands[1]),
                                [&]{return list_length(list);});
                selected=load_slot(element,address);
            } else {
                auto* fn=b_.GetInsertBlock()->getParent();
                auto* yes=llvm::BasicBlock::Create(context_,"list.get.some",fn);
                auto* no=llvm::BasicBlock::Create(context_,"list.get.none",fn);
                auto* join=llvm::BasicBlock::Create(context_,"list.get.join",fn);
                b_.CreateCondBr(valid,yes,no);b_.SetInsertPoint(yes);
                auto* payload=b_.CreateInsertValue(zero(inst.result.type.elements[1]),load_slot(element,address),{0});
                auto* some=b_.CreateInsertValue(b_.CreateInsertValue(zero(inst.result.type),b_.getInt32(1),{0}),payload,{2});
                b_.CreateBr(join);b_.SetInsertPoint(no);b_.CreateBr(join);b_.SetInsertPoint(join);
                auto* phi=b_.CreatePHI(ty(inst.result.type),2);
                phi->addIncoming(some,yes);phi->addIncoming(zero(inst.result.type),no);
                selected=phi;
            }
            if (projection) project_slot(element,*projection->index,selected,error_site,location,result);
            else {
                Handles copied;handles(inst.result.type,selected,copied);transfer(copied,{},error_site,location,result);
            }
            return selected;
        }
        case Op::Slice:case Op::TrySlice: {
            llvm::Value* bounds[3]{b_.getInt64(0),b_.getInt64(0),b_.getInt64(0)};
            unsigned arg=1;
            for (unsigned i=0;i<3;++i) if (*inst.index&(1u<<i)) {
                bounds[i]=normalized_index(args[arg],types.at(inst.operands[arg]));++arg;
            }
            llvm::Value* slice;
            if (source.is_array() && !source.indirect_array()) {
                auto stride=module_.getDataLayout().getTypeAllocSize(ty(element)).getFixedValue();
                slice=runtime("syntrel_array_slice",ptr(),{ptr(),ptr(),ptr(),i64(),i64(),i32(),i64(),i64(),i64()},
                    {list_context_,list_descriptor(element),element_slot(source,args[0]),b_.getInt64(source.extent),
                     b_.getInt64(stride),b_.getInt32(*inst.index),bounds[0],bounds[1],bounds[2]});
            } else {
                slice=runtime("syntrel_list_slice",ptr(),{ptr(),ptr(),i32(),i64(),i64(),i64()},
                    {list_context_,list,b_.getInt32(*inst.index),bounds[0],bounds[1],bounds[2]});
            }
            if (inst.op==Op::Slice) return checked_list(slice,error_site,location,result,inst.op);
            auto* fn=b_.GetInsertBlock()->getParent();
            auto* good=llvm::BasicBlock::Create(context_,"list.slice.ok",fn);
            auto* bad=llvm::BasicBlock::Create(context_,"list.slice.err",fn);
            auto* join=llvm::BasicBlock::Create(context_,"list.slice.join",fn);
            b_.CreateCondBr(b_.CreateIsNotNull(slice),good,bad);b_.SetInsertPoint(bad);
            auto* code=list_status();
            auto* bounds_error=b_.CreateICmpEQ(code,status(SYNTREL_SLICE_BOUNDS));
            auto* step_error=b_.CreateICmpEQ(code,status(SYNTREL_SLICE_STEP));
            guard_code(b_.CreateOr(bounds_error,step_error),error_site,location,code,result,inst.op);
            auto* err=result_error(inst.result.type,b_.CreateSelect(bounds_error,b_.getInt32(0),b_.getInt32(1)));
            auto* failure=b_.GetInsertBlock();b_.CreateBr(join);b_.SetInsertPoint(good);
            auto* ok=result_ok(inst.result.type,slice);b_.CreateBr(join);b_.SetInsertPoint(join);
            auto* phi=b_.CreatePHI(ty(inst.result.type),2);phi->addIncoming(ok,good);phi->addIncoming(err,failure);return phi;
        }
        default:codegen_error("invalid verified List operation");
        }
    }
    llvm::Value* char_valid(llvm::Value* scalar) {
        auto* t=llvm::cast<llvm::IntegerType>(scalar->getType());
        auto c=[&](unsigned v){return llvm::ConstantInt::get(t,v);};
        return b_.CreateAnd(b_.CreateICmpULE(scalar,c(0x10ffff)),
            b_.CreateOr(b_.CreateICmpULT(scalar,c(0xd800)),b_.CreateICmpUGT(scalar,c(0xdfff))));
    }
    std::pair<llvm::Value*,llvm::Value*> process_timeout(llvm::Value* value) {
        if (!value->getType()->isStructTy()) return {b_.getInt32(1),value};
        auto* present=b_.CreateExtractValue(value,{0});
        // Never pass an inactive variant payload across the ABI.
        auto* ms=b_.CreateSelect(b_.CreateIsNotNull(present),b_.CreateExtractValue(value,{2,0}),b_.getInt32(0));
        return {present,ms};
    }
    llvm::Value* process_pipeline(const Instruction& inst,const std::vector<llvm::Value*>& args,
                                  llvm::Value* error_site,uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        if (!entry_.capture_runtime) return result_error(result,status(0));
        auto* count=list_length(args[0]);
        auto* attempts=b_.CreateLoad(i64(),capture_remaining_);
        guard(b_.CreateICmpULE(count,attempts),error_site,location,SYNTREL_PROCESS_ATTEMPT_LIMIT,return_type);
        b_.CreateStore(b_.CreateSub(attempts,count),capture_remaining_);
        auto* capture=llvm::StructType::get(context_,{i32(),i32(),i32(),i32(),i64(),ptr(),ptr()});
        auto* layout=llvm::StructType::get(context_,{capture,i64(),ptr()});
        auto* slot=entry_alloca(layout,"pipeline.outcome");
        auto* descriptor=list_descriptor(Type::process_status());
        auto [timed,ms]=process_timeout(args[1]);
        auto* critical=runtime("syntrel_child_pipeline_bounded",i32(),{ptr(),i32(),i32(),i64(),ptr(),ptr(),ptr(),ptr(),ptr()},
            {args[0],timed,ms,args.size()==4?args[3]:b_.getInt64(UINT64_MAX),
             args.size()>2?args[2]:null(),blob_context_,list_context_,descriptor,slot});
        guard_code(b_.CreateICmpEQ(critical,status(SYNTREL_OK)),error_site,location,critical,return_type,inst.op);
        auto* outcome=b_.CreateLoad(layout,slot);
        auto* code=b_.CreateExtractValue(outcome,{0,0});
        auto* stage=b_.CreateExtractValue(outcome,{1});
        auto* cause=b_.CreateInsertValue(zero(Type::process_error()),b_.CreateSub(code,status(1)),{0});
        cause=b_.CreateInsertValue(cause,b_.CreateExtractValue(outcome,{0,4}),{SYNTREL_CHILD_INVALID_ARGUMENT,0});
        const auto& error=result.type_arguments[1];
        auto* stage_error=b_.CreateInsertValue(zero(error),status(2),{0});
        stage_error=b_.CreateInsertValue(stage_error,stage,{3,0});
        stage_error=b_.CreateInsertValue(stage_error,cause,{3,1});
        auto* global_error=b_.CreateInsertValue(zero(error),status(3),{0});
        global_error=b_.CreateInsertValue(global_error,cause,{4,0});
        auto* failure=b_.CreateSelect(b_.CreateICmpEQ(stage,b_.getInt64(UINT64_MAX)),global_error,stage_error);
        failure=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_CHILD_UNAVAILABLE)),zero(error),failure);
        failure=b_.CreateSelect(b_.CreateICmpEQ(count,b_.getInt64(0)),
            b_.CreateInsertValue(zero(error),status(1),{0}),failure);
        auto* output=b_.CreateInsertValue(zero(result.type_arguments[0]),b_.CreateExtractValue(outcome,{2}),{0});
        output=b_.CreateInsertValue(output,b_.CreateExtractValue(outcome,{0,5}),{1});
        output=b_.CreateInsertValue(output,b_.CreateExtractValue(outcome,{0,6}),{2});
        return b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_CHILD_OK)),
            result_ok(result,output),result_error_value(result,failure));
    }
    llvm::Value* child_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,
                                 llvm::Value* error_site,uint32_t location,const Type& return_type) {
        llvm::Value* result=zero(inst.result.type);
        if (!entry_.capture_runtime) {
            if (args.size()==2) {
                auto* empty=runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                    {blob_context_,null(),b_.getInt64(0),b_.getInt32(0)});
                result=b_.CreateInsertValue(result,checked_blob(empty,error_site,location,return_type),{2});
            }
            return b_.CreateInsertValue(result,b_.getInt64(SYNTREL_CHILD_UNAVAILABLE),{0});
        }
        if (args.size()==1) {
            runtime("syntrel_child_release",b_.getVoidTy(),{ptr(),i64()},{blob_context_,args[0]});
            return result;
        }
        auto* detail=entry_alloca(i64(),"child.detail");
        llvm::Value* code;
        if (args.size()==5) {
            auto* attempts=b_.CreateLoad(i64(),capture_remaining_);
            guard(b_.CreateICmpNE(attempts,b_.getInt64(0)),error_site,location,SYNTREL_PROCESS_ATTEMPT_LIMIT,return_type);
            b_.CreateStore(b_.CreateSub(attempts,b_.getInt64(1)),capture_remaining_);
            auto [timed,ms]=process_timeout(args[2]);
            code=runtime("syntrel_child_start",i64(),{ptr(),ptr(),ptr(),i32(),i32(),ptr(),i64(),ptr()},
                         {blob_context_,args[0],args[1],timed,ms,args[3],args[4],detail});
            guard(b_.CreateICmpNE(code,b_.getInt64(SYNTREL_CHILD_MEMORY)),error_site,location,SYNTREL_BLOB_MEMORY,return_type);
        } else {
            auto [timed,ms]=process_timeout(args[1]);
            auto* status_slot=entry_alloca(i64(),"child.status");
            auto* bytes=runtime("syntrel_child_pull",ptr(),{ptr(),i64(),i32(),i32(),ptr(),ptr()},
                                {blob_context_,args[0],timed,ms,status_slot,detail});
            result=b_.CreateInsertValue(result,checked_blob(bytes,error_site,location,return_type),{2});
            code=b_.CreateLoad(i64(),status_slot);
        }
        result=b_.CreateInsertValue(result,code,{0});
        return b_.CreateInsertValue(result,b_.CreateLoad(i64(),detail),{1});
    }
    llvm::Value* process_capture(const Instruction& inst,const std::vector<llvm::Value*>& args,
                                 llvm::Value* error_site,uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        if (!entry_.capture_runtime) return result_error(result,status(SYNTREL_CHILD_UNAVAILABLE-1));
        auto* attempts=b_.CreateLoad(i64(),capture_remaining_);
        guard(b_.CreateICmpNE(attempts,b_.getInt64(0)),error_site,location,SYNTREL_PROCESS_ATTEMPT_LIMIT,return_type);
        b_.CreateStore(b_.CreateSub(attempts,b_.getInt64(1)),capture_remaining_);
        auto* outcome_type=llvm::StructType::get(context_,{i32(),i32(),i32(),i32(),i64(),ptr(),ptr()});
        auto* outcome=entry_alloca(outcome_type,"child.outcome");
        auto [timed,ms]=process_timeout(args[2]);
        runtime("syntrel_child_capture_bounded",b_.getVoidTy(),{ptr(),ptr(),i32(),i32(),i64(),ptr(),ptr(),ptr()},
            {args[0],args[1],timed,ms,args.size()==5?args[4]:b_.getInt64(UINT64_MAX),
             args.size()>3?args[3]:null(),blob_context_,outcome});
        auto get=[&](unsigned index) {
            return b_.CreateLoad(outcome_type->getElementType(index),b_.CreateStructGEP(outcome_type,outcome,index));
        };
        auto* code=get(0);
        guard(b_.CreateICmpULE(code,status(SYNTREL_CHILD_OUTPUT_LIMIT)),error_site,location,SYNTREL_BLOB_MEMORY,return_type);
        auto* error=b_.CreateInsertValue(zero(result.type_arguments[1]),b_.CreateSub(code,status(1)),{0});
        error=b_.CreateInsertValue(error,get(4),{SYNTREL_CHILD_INVALID_ARGUMENT,0});
        auto* err=result_error_value(result,error);
        auto* signaled=get(1);
        auto* detail=get(2);
        const auto& output_type=result.type_arguments[0];
        auto* termination=b_.CreateInsertValue(zero(output_type.elements[0]),signaled,{0});
        termination=b_.CreateInsertValue(termination,b_.CreateTrunc(detail,b_.getInt8Ty()),{1,0});
        termination=b_.CreateInsertValue(termination,detail,{2,0});
        auto* output=b_.CreateInsertValue(zero(output_type),termination,{0});
        output=b_.CreateInsertValue(output,get(5),{1});
        output=b_.CreateInsertValue(output,get(6),{2});
        return b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_CHILD_OK)),result_ok(result,output),err);
    }
    llvm::Value* task_input(llvm::Value* job,const Type& type,llvm::Value* value,bool borrow) {
        if (!owned_leaves(type)) return value;
        if (type.is_big_integer() || type.is_blob() || type.heap_sequence()) {
            auto kind=type.is_big_integer()?SYNTREL_PAYLOAD_BIG:type.is_blob()?SYNTREL_PAYLOAD_BLOB:SYNTREL_PAYLOAD_LIST;
            return runtime("syntrel_task_copy",ptr(),{ptr(),i32(),ptr(),i32()},
                           {job,b_.getInt32(kind),value,b_.getInt32(borrow)});
        }
        // Inactive sum payloads have canonical null handles, which the
        // runtime preserves without charging the worker's budget.
        for (unsigned i=0;i<type.storage_count();++i) if (owned_leaves(type.storage_element(i))) {
            auto index=i+(type.is_sum()?1u:0u);
            auto* input=task_input(job,type.storage_element(i),b_.CreateExtractValue(value,{index}),borrow);
            value=b_.CreateInsertValue(value,input,{index});
        }
        return value;
    }
    llvm::Value* task_group(const Instruction& inst,const std::vector<llvm::Value*>& args,
                            llvm::Value* steps,llvm::Value* depth,llvm::Value* error_site,
                            unsigned location,const Type& return_type) {
        guard(b_.CreateICmpUGT(depth,b_.getInt64(1)),error_site,location,SYNTREL_DEPTH_LIMIT,return_type);
        const auto n=static_cast<unsigned>(inst.task_callees.size());
        // Each worker owns its counter, diagnostic site and result. Inputs
        // and remaining call depth are immutable until the join barrier.
        std::vector<llvm::Type*> layout{i64()};
        const bool propagate=inst.result.type.is_result();
        const auto& tuple=propagate?inst.result.type.type_arguments[0]:inst.result.type;
        for (const auto& name:inst.task_callees) {
            layout.push_back(i64());
            if (failure_details_) layout.push_back(failure_record());
            else layout.push_back(i32());
            layout.push_back(result_type(code_.definitions.at(name)->result));
        }
        detail::TaskReads reads(inst,[&](const auto& name)->const Function& {return *code_.definitions.at(name);});
        const bool reading=entry_.files_runtime && reads.mask;
        const unsigned credits=layout.size();
        if (reading) layout.insert(layout.end(),reads.count(),i64());
        const unsigned traces=layout.size();
        if (process_limits_.trace_calls)
            layout.insert(layout.end(),n,llvm::ArrayType::get(i32(),detail::CallTrace::words));
        const unsigned inputs=layout.size();
        for (auto* arg:args) layout.push_back(arg->getType());
        auto* record=llvm::StructType::get(context_,layout);
        auto* frame=entry_alloca(record,"tasks.frame");
        auto field=[&](llvm::Value* base,unsigned slot){return b_.CreateStructGEP(record,base,slot);};
        b_.CreateStore(b_.CreateSub(depth,b_.getInt64(1)),field(frame,0));
        if (reading) {
            auto* remaining=b_.CreateLoad(i64(),files_remaining_);
            auto* count=b_.getInt64(reads.count());
            auto* base=b_.CreateUDiv(remaining,count);
            auto* rest=b_.CreateURem(remaining,count);
            for (unsigned rank=0;rank<reads.count();++rank) {
                auto* bonus=b_.CreateZExt(b_.CreateICmpULT(b_.getInt64(rank),rest),i64());
                b_.CreateStore(b_.CreateAdd(base,bonus),field(frame,credits+rank));
            }
        }
        auto* total=b_.CreateLoad(i64(),steps);
        auto* unmetered=b_.CreateICmpEQ(total,b_.getInt64(UINT64_MAX));
        auto* share=b_.CreateUDiv(total,b_.getInt64(n));
        auto* extra=b_.CreateURem(total,b_.getInt64(n));
        for (unsigned i=0;i<n;++i) {
            auto* bonus=b_.CreateZExt(b_.CreateICmpULT(b_.getInt64(i),extra),i64());
            b_.CreateStore(b_.CreateSelect(unmetered,total,b_.CreateAdd(share,bonus)),field(frame,1+3*i));
            auto* site=field(frame,2+3*i);
            // Input copying can fail before the worker records a body location.
            auto* origin=site_number(location);
            if (failure_details_ && i<inst.argument_sites.size())
                origin=b_.CreateAdd(origin,b_.getInt32(i+1));
            b_.CreateStore(origin,site);
            if (failure_details_) b_.CreateStore(b_.getInt32(0),failure_field(site,1));
            if (process_limits_.trace_calls) b_.CreateStore(b_.getInt32(0),field(frame,traces+i));
        }
        for (unsigned i=0;i<args.size();++i) b_.CreateStore(args[i],field(frame,inputs+i));

        auto parent=b_.saveIP();
        const bool managed=entry_.bigint_runtime || entry_.blob_runtime || entry_.list_runtime;
        std::vector<llvm::Type*> parameters{ptr(),i32()};
        if (managed) parameters.push_back(ptr());
        auto* signature=llvm::FunctionType::get(i32(),parameters,false);
        auto* callback=llvm::Function::Create(signature,llvm::GlobalValue::InternalLinkage,"lang.task",module_);
        c_integer_abi(callback);
        auto* worker=stack_entry(callback,record,n);
        auto* start=llvm::BasicBlock::Create(context_,"dispatch",worker);
        auto* end=llvm::BasicBlock::Create(context_,"done",worker);
        b_.SetInsertPoint(start);
        auto* dispatch=b_.CreateSwitch(worker->getArg(1),end,n);
        auto* data=worker->getArg(0);
        unsigned cursor=inputs;
        for (unsigned i=0;i<n;++i) {
            auto* body=llvm::BasicBlock::Create(context_,"execute",worker);
            dispatch->addCase(b_.getInt32(i),body);
            b_.SetInsertPoint(body);
            auto* target=target_function(inst.task_callees[i]);
            std::vector<llvm::Value*> params{field(data,1+3*i),field(data,2+3*i),b_.CreateLoad(i64(),field(data,0))};
            const auto& callee=*code_.definitions.at(inst.task_callees[i]);
            if (guarded_stack_) {
                auto* floor=worker->getArg(worker->arg_size()-1);
                auto* ready=llvm::BasicBlock::Create(context_,"stack.ok",worker);
                auto* bad=llvm::BasicBlock::Create(context_,"stack.failed",worker);
                b_.CreateCondBr(room_for_call(floor),ready,bad);
                b_.SetInsertPoint(bad);
                b_.CreateStore(outcome(callee.result,status(SYNTREL_STACK_LIMIT),zero(callee.result)),field(data,3+3*i));
                b_.CreateRet(status(2));
                b_.SetInsertPoint(ready);
                params.push_back(floor);
            }
            auto* job=managed?worker->getArg(2):nullptr;
            auto context=[&](unsigned kind) {
                return runtime("syntrel_task_context",ptr(),{ptr(),i32()},{job,b_.getInt32(kind)});
            };
            auto* big=entry_.bigint_runtime?context(SYNTREL_PAYLOAD_BIG):nullptr;
            auto* blob=entry_.blob_runtime?context(SYNTREL_PAYLOAD_BLOB):nullptr;
            auto* list=entry_.list_runtime?context(SYNTREL_PAYLOAD_LIST):nullptr;
            auto* files=reading && reads.enabled(i)?field(data,credits+reads.rank(i)):nullptr;
            if (partition_) params.push_back(make_context({big,blob,list,nullptr,files,nullptr}));
            else {
                if (big) params.push_back(big);
                if (blob) params.push_back(blob);
                if (list) params.push_back(list);
                if (entry_.io_runtime) params.push_back(null());
                if (entry_.files_runtime) params.push_back(files?files:null());
                if (entry_.capture_runtime) params.push_back(null());
            }
            params.push_back(null());
            for (unsigned j=0;j<callee.parameters.size();++j,++cursor) {
                auto* input=b_.CreateLoad(layout.at(cursor),field(data,cursor));
                params.push_back(task_input(job,callee.parameters[j].type,input,callee.borrowed(j)));
            }
            if (managed) {
                auto* copy_status=runtime("syntrel_task_copy_status",i32(),{ptr()},{job});
                auto* ready=llvm::BasicBlock::Create(context_,"ready",worker);
                auto* bad=llvm::BasicBlock::Create(context_,"copy.failed",worker);
                b_.CreateCondBr(b_.CreateICmpEQ(copy_status,status(0)),ready,bad);
                b_.SetInsertPoint(bad);
                if (failure_details_) save_live_error(field(data,2+3*i),big,blob,list);
                b_.CreateStore(outcome(callee.result,copy_status,zero(callee.result)),field(data,3+3*i));
                b_.CreateRet(status(2));
                b_.SetInsertPoint(ready);
            }
            llvm::Value* prior=nullptr;
            if (process_limits_.trace_calls)
                prior=runtime("syntrel_trace_exchange",ptr(),{ptr()},{field(data,traces+i)});
            auto* result=b_.CreateCall(target,params);
            if (prior) runtime("syntrel_trace_exchange",ptr(),{ptr()},{prior});
            b_.CreateStore(result,field(data,3+3*i));
            auto* code=b_.CreateExtractValue(result,{0});
            auto* tag=inst.joins.propagates(i)?b_.CreateExtractValue(result,{1,0}):status(0);
            b_.CreateRet(b_.CreateSelect(b_.CreateICmpEQ(code,status(0)),tag,status(2)));
        }
        b_.SetInsertPoint(end);
        b_.CreateRet(status(SYNTREL_BAD_ARGUMENT));
        b_.restoreIP(parent);

        llvm::Value* launch;
        auto* work_before=profile_costs_ && managed && list_context_?
            runtime("syntrel_list_work",i64(),{ptr()},{list_context_}):nullptr;
        if (managed) {
            auto ops=[&](bool enabled,const char* name)->llvm::Value* {
                return enabled?runtime(name,ptr(),{},{}):null();
            };
            launch=runtime("syntrel_tasks_managed",i32(),{ptr(),ptr(),i32(),ptr(),ptr(),ptr(),ptr(),ptr(),ptr()},
                {callback,frame,b_.getInt32(n),
                 entry_.bigint_runtime?runtime_context_:null(),ops(entry_.bigint_runtime,"syntrel_big_task_ops"),
                 entry_.blob_runtime?blob_context_:null(),ops(entry_.blob_runtime,"syntrel_blob_task_ops"),
                 entry_.list_runtime?list_context_:null(),ops(entry_.list_runtime,"syntrel_list_task_ops")});
        } else launch=runtime("syntrel_tasks_run",i32(),{ptr(),ptr(),i32()},{callback,frame,b_.getInt32(n)});
        // The parent receives the charges before inspecting worker failures.
        if (work_before)
            emit_cost(detail::CostKind::Workers,inst.op,location,work_before,nullptr,nullptr,nullptr);
        guard_code(b_.CreateICmpEQ(launch,status(0)),error_site,location,launch,return_type);
        llvm::Value* aggregate=zero(tuple);
        llvm::Value* failed=b_.getFalse();
        llvm::Value* error=propagate?zero(inst.result.type.type_arguments[1]):nullptr;
        llvm::Value* unused=b_.getInt64(0);
        llvm::Value* unused_files=b_.getInt64(0);
        for (unsigned i=0;i<n;++i) {
            auto* result=b_.CreateLoad(layout[3+3*i],field(frame,3+3*i));
            auto* code=b_.CreateExtractValue(result,{0});
            auto* site=b_.CreateLoad(i32(),field(frame,2+3*i));
            guard_code_dynamic(b_.CreateOr(failed,b_.CreateICmpEQ(code,status(0))),error_site,site,code,return_type,
                process_limits_.trace_calls?field(frame,traces+i):nullptr,location,nullptr,field(frame,2+3*i));
            // Only joins that were observed refund their remaining steps.
            // Speculative work after an Err cannot change the caller's budget.
            unused=b_.CreateAdd(unused,b_.CreateSelect(failed,b_.getInt64(0),b_.CreateLoad(i64(),field(frame,1+3*i))));
            if (reading && reads.enabled(i)) {
                auto* left=b_.CreateLoad(i64(),field(frame,credits+reads.rank(i)));
                unused_files=b_.CreateAdd(unused_files,b_.CreateSelect(failed,b_.getInt64(0),left));
            }
            auto* value=b_.CreateExtractValue(result,{1});
            if (inst.joins.propagates(i)) {
                const auto& source=code_.definitions.at(inst.task_callees[i])->result.type_arguments[1];
                const auto& target=inst.result.type.type_arguments[1];
                auto* raw=b_.CreateExtractValue(value,{2,0});
                llvm::Value* converted=raw;
                if (source!=target) {
                    auto inject=[&](const Type& cause,llvm::Value* payload) {
                        auto tag=error_tag(target,cause).value();
                        auto* tagged=b_.CreateInsertValue(zero(target),b_.getInt32(tag),{0});
                        return b_.CreateInsertValue(tagged,payload,{tag+1,0});
                    };
                    if (inferred_errors(source)) {
                        auto* tag=b_.CreateExtractValue(raw,{0});
                        converted=select_variant(tag,source.elements.size(),ty(target),[&](unsigned j) {
                            return inject(source.elements[j].elements.front(),b_.CreateExtractValue(raw,{j+1,0}));
                        });
                    } else converted=inject(source,raw);
                }
                error=b_.CreateSelect(failed,error,converted);
                failed=b_.CreateOr(failed,b_.CreateICmpNE(b_.CreateExtractValue(value,{0}),status(0)));
                value=b_.CreateExtractValue(value,{1,0});
            }
            aggregate=b_.CreateInsertValue(aggregate,value,{i});
        }
        if (!process_ || process_limits_.steps!=UINT64_MAX)
            b_.CreateStore(b_.CreateSelect(unmetered,total,unused),steps);
        if (reading) {
            // Unobserved speculative jobs cannot exhaust an unmetered parent.
            auto* unlimited=b_.CreateICmpEQ(b_.CreateLoad(i64(),files_remaining_),b_.getInt64(UINT64_MAX));
            b_.CreateStore(b_.CreateSelect(unlimited,b_.getInt64(UINT64_MAX),unused_files),files_remaining_);
        }
        return propagate?b_.CreateSelect(failed,result_error_value(inst.result.type,error),result_ok(inst.result.type,aggregate)):aggregate;
    }
    llvm::Value* read_group(const Instruction& inst,const std::vector<llvm::Value*>& args,
                            llvm::Value* error_site,uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        bool propagate=result.is_result();
        const auto& tuple=propagate?result.type_arguments[0]:result;
        llvm::Value* aggregate=zero(tuple);
        if (!entry_.files_runtime) {
            if (propagate) return result_error(result,status(SYNTREL_FILE_UNAVAILABLE-1));
            for (unsigned i=0;i<args.size();++i)
                aggregate=b_.CreateInsertValue(aggregate,result_error(tuple.elements[i],status(SYNTREL_FILE_UNAVAILABLE-1)),{i});
            return aggregate;
        }
        auto* outcome=llvm::StructType::get(context_,{i32(),i32(),i64()});
        auto* paths=entry_alloca(llvm::ArrayType::get(ptr(),args.size()),"tasks.paths");
        auto* values=entry_alloca(llvm::ArrayType::get(ptr(),args.size()),"tasks.values");
        auto* outcomes=entry_alloca(llvm::ArrayType::get(outcome,args.size()),"tasks.outcomes");
        uint32_t mask=0;
        for (unsigned i=0;i<args.size();++i) {
            b_.CreateStore(args[i],b_.CreateInBoundsGEP(ptr(),paths,b_.getInt32(i)));
            const auto& field=tuple.elements[i];
            if ((inst.joins.propagates(i)?field:field.type_arguments[0]).is_text()) mask|=1u<<i;
        }
        auto* code=runtime("syntrel_files_group_masked",i32(),{ptr(),ptr(),i32(),i32(),i32(),ptr(),ptr(),ptr()},
            {blob_context_,paths,b_.getInt32(args.size()),b_.getInt32(mask),b_.getInt32(inst.joins.checked),files_remaining_,outcomes,values});
        auto* failure=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_FILE_BUDGET)),
            status(SYNTREL_FILE_IO_LIMIT),status(SYNTREL_BLOB_MEMORY));
        guard_code(b_.CreateICmpEQ(code,status(0)),error_site,location,failure,return_type);
        llvm::Value* failed=b_.getFalse();
        llvm::Value* first=zero(Type::file_error());
        for (unsigned i=0;i<args.size();++i) {
            auto* slot=b_.CreateInBoundsGEP(outcome,outcomes,b_.getInt32(i));
            auto* tag=b_.CreateLoad(i32(),slot);
            auto* offset=b_.CreateLoad(i64(),b_.CreateStructGEP(outcome,slot,2));
            auto* error=b_.CreateInsertValue(zero(Type::file_error()),b_.CreateSub(tag,status(1)),{0});
            error=b_.CreateInsertValue(error,offset,{SYNTREL_FILE_INVALID_UTF8,0});
            auto* bad=b_.CreateICmpNE(tag,status(0));
            llvm::Value* value=b_.CreateLoad(ptr(),b_.CreateInBoundsGEP(ptr(),values,b_.getInt32(i)));
            if (inst.joins.propagates(i)) {
                first=b_.CreateSelect(failed,first,error);
                failed=b_.CreateOr(failed,bad);
            } else {
                const auto& field=tuple.elements[i];
                value=b_.CreateSelect(bad,result_error_value(field,error),result_ok(field,value));
            }
            aggregate=b_.CreateInsertValue(aggregate,value,{i});
        }
        return propagate?b_.CreateSelect(failed,result_error_value(result,first),result_ok(result,aggregate)):aggregate;
    }
    llvm::Value* stream_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,
                                  llvm::Value* error_site,uint32_t location,const Type& return_type) {
        if (opens_stream(inst.op)) {
            const bool standard=inst.op==Op::StdinBegin;
            const auto index=standard?0u:1u;
            const bool sized=args.size()>index && args[index]->getType()==i64();
            if (sized)
                guard(b_.CreateIsNotNull(args[index]),error_site,location,SYNTREL_CHUNK_SIZE,return_type);
            if (!entry_.files_runtime) return zero(Type::unit());
            // Look up the active value limit at run time, including after a
            // session rebuild that reuses the same compiled function body.
            auto* size=sized?args[index]:runtime("syntrel_stream_default_size",i64(),{ptr()},{blob_context_});
            if (standard) {
                auto* wait=args.size()>std::size_t(sized)?args.back():nullptr;
                auto open=[&](llvm::Value* timeout) {
                    auto* opened=timeout?
                        runtime("syntrel_stdin_begin_timed",i32(),{ptr(),i64(),i32()},{blob_context_,size,timeout}):
                        runtime("syntrel_stdin_begin",i32(),{ptr(),i64()},{blob_context_,size});
                    guard(b_.CreateIsNotNull(opened),error_site,location,SYNTREL_BLOB_MEMORY,return_type);
                };
                if (wait && wait->getType()->isStructTy()) {
                    // Keep a single MIR resource identity. Only read the active payload.
                    auto* f=b_.GetInsertBlock()->getParent();
                    auto* timed=llvm::BasicBlock::Create(context_,"stdin.timed",f);
                    auto* blocking=llvm::BasicBlock::Create(context_,"stdin.blocking",f);
                    auto* ready=llvm::BasicBlock::Create(context_,"stdin.ready",f);
                    b_.CreateCondBr(b_.CreateIsNotNull(b_.CreateExtractValue(wait,{0})),timed,blocking);
                    b_.SetInsertPoint(timed);
                    open(b_.CreateExtractValue(wait,{2,0}));
                    b_.CreateBr(ready);
                    b_.SetInsertPoint(blocking);
                    open(nullptr);
                    b_.CreateBr(ready);
                    b_.SetInsertPoint(ready);
                } else open(wait);
            } else {
                auto* path=blob_data(args[0]);
                auto* length=blob_length(args[0]);
                auto* opened=runtime("syntrel_stream_begin",i32(),{ptr(),ptr(),i64(),i64()},
                                     {blob_context_,path,length,size});
                guard(b_.CreateIsNotNull(opened),error_site,location,SYNTREL_BLOB_MEMORY,return_type);
            }
            return zero(Type::unit());
        }
        if (inst.op==Op::StreamBind) {
            if (!entry_.files_runtime) return zero(inst.result.type);
            auto* token=runtime("syntrel_stream_bind",i64(),{ptr(),i32(),i64()},
                {blob_context_,b_.getInt32(*inst.index),args.empty()?b_.getInt64(UINT64_MAX):args[0]});
            return b_.CreateInsertValue(zero(inst.result.type),token,{0});
        }
        if (inst.op==Op::StreamEnd || inst.op==Op::StreamEndParent) {
            auto symbol=inst.op==Op::StreamEndParent?"syntrel_stream_end_parent":"syntrel_stream_end";
            if (entry_.files_runtime) runtime(symbol,b_.getVoidTy(),{ptr()},{blob_context_});
            return zero(Type::unit());
        }
        const auto& option=inst.result.type;
        const auto& item=option.type_arguments[0];
        auto some=[&](llvm::Value* value) {
            auto* tagged=b_.CreateInsertValue(zero(option),b_.getInt32(1),{0});
            return b_.CreateInsertValue(tagged,value,{2,0});
        };
        if (!entry_.files_runtime) return some(result_error(item,status(SYNTREL_FILE_UNAVAILABLE-1)));
        bool text=item.type_arguments[0].is_text();
        auto* layout=llvm::StructType::get(context_,{i32(),i32(),i64()});
        auto* outcome=entry_alloca(layout,"stream.status");
        auto mode=inst.op==Op::StreamLineNext?SYNTREL_READ_LINE:text?SYNTREL_READ_TEXT:SYNTREL_READ_BYTES;
        auto* blob=inst.op==Op::ReaderNext?
            runtime("syntrel_reader_next",ptr(),{ptr(),ptr(),ptr(),i64(),i32()},
                {blob_context_,files_remaining_,outcome,b_.CreateExtractValue(args[0],{0}),b_.getInt32(text)}):
            runtime("syntrel_stream_pull",ptr(),{ptr(),ptr(),ptr(),i32(),i32(),i64()},
            {blob_context_,files_remaining_,outcome,b_.getInt32(inst.index.value_or(0)),b_.getInt32(mode),
             args.empty()?b_.getInt64(UINT64_MAX):args[0]});
        auto* code=b_.CreateLoad(i32(),outcome);
        auto* failure=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_FILE_BUDGET)),
                                      status(SYNTREL_FILE_IO_LIMIT),status(SYNTREL_BLOB_MEMORY));
        auto* timeout=b_.CreateICmpEQ(code,status(SYNTREL_FILE_TIMED_OUT));
        guard_code(b_.CreateOr(timeout,b_.CreateICmpULE(code,status(SYNTREL_FILE_IO_FAILURE))),error_site,location,failure,return_type);
        auto* success=b_.CreateSelect(b_.CreateIsNull(blob),zero(option),some(result_ok(item,blob)));
        auto* tag=b_.CreateSelect(timeout,status(SYNTREL_FILE_TIMEOUT_TAG),b_.CreateSub(code,status(1)));
        auto* error=b_.CreateInsertValue(zero(item.type_arguments[1]),tag,{0});
        if (text) {
            auto* offset=b_.CreateLoad(i64(),b_.CreateStructGEP(layout,outcome,2));
            error=b_.CreateInsertValue(error,offset,{SYNTREL_FILE_INVALID_UTF8,0});
        }
        return b_.CreateSelect(b_.CreateIsNull(code),success,some(result_error_value(item,error)));
    }
    llvm::Value* file_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,bool blocks,
                                llvm::Value* error_site,uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        if (!entry_.files_runtime) return result_error(result,status(SYNTREL_FILE_UNAVAILABLE-1));
        auto data=[&](llvm::Value* blob){return blob_data(blob);};
        auto size=[&](llvm::Value* blob){return blob_length(blob);};
        auto* path=data(args[0]);
        auto* path_size=size(args[0]);
        auto check_status=[&](llvm::Value* code) {
            auto* failure=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_FILE_BUDGET)),
                status(SYNTREL_FILE_IO_LIMIT),status(SYNTREL_BLOB_MEMORY));
            guard_code(b_.CreateICmpULE(code,status(SYNTREL_FILE_IO_FAILURE)),error_site,location,failure,return_type);
        };
        if (is_file_write(inst.op)) {
            auto* bytes=blocks?list_address(args[1],b_.getInt64(0)):data(args[1]);
            auto* length=blocks?list_length(args[1]):size(args[1]);
            const bool conditional=inst.op==Op::FilesAppendBytes || inst.op==Op::FilesReplaceBytes;
            auto* code=blocks && !conditional?
                runtime("syntrel_files_write_blocks",i32(),{ptr(),i64(),ptr(),i64(),ptr(),i32()},
                    {path,path_size,bytes,length,files_remaining_,args.size()==3?b_.CreateZExt(args[2],i32()):status(0)}):
                blocks || args.size()==4?
                runtime(blocks?"syntrel_files_commit_blocks":"syntrel_files_commit",i32(),{ptr(),i64(),ptr(),i64(),ptr(),i64(),ptr(),i64(),i32()},
                    {path,path_size,bytes,length,files_remaining_,args[2],
                     args.size()==4?data(args[3]):llvm::ConstantPointerNull::get(ptr()),
                     args.size()==4?size(args[3]):b_.getInt64(0),status(inst.op==Op::FilesReplaceBytes)}):
                conditional?
                runtime("syntrel_files_append",i32(),{ptr(),i64(),ptr(),i64(),ptr(),i64()},
                    {path,path_size,bytes,length,files_remaining_,args[2]}):
                args.size()==3?
                runtime("syntrel_files_write_with_sync",i32(),{ptr(),i64(),ptr(),i64(),ptr(),i32()},
                    {path,path_size,bytes,length,files_remaining_,b_.CreateZExt(args[2],i32())}):
                runtime("syntrel_files_write",i32(),{ptr(),i64(),ptr(),i64(),ptr()},
                    {path,path_size,bytes,length,files_remaining_});
            auto* success=conditional?b_.CreateICmpEQ(code,status(SYNTREL_FILE_OK)):zero(Type::unit());
            if (conditional) code=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_FILE_SIZE_CHANGED)),status(SYNTREL_FILE_OK),code);
            auto* full=b_.CreateICmpEQ(code,status(SYNTREL_FILE_NO_SPACE));
            auto* published=b_.CreateICmpEQ(code,status(SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR));
            check_status(b_.CreateSelect(b_.CreateOr(full,published),status(SYNTREL_FILE_OK),code));
            auto* tag=b_.CreateSelect(full,status(SYNTREL_FILE_NO_SPACE_TAG),b_.CreateSub(code,status(1)));
            tag=b_.CreateSelect(published,status(SYNTREL_FILE_PUBLISHED_CLEANUP_TAG),tag);
            return b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_FILE_OK)),result_ok(result,success),
                result_error(result,tag));
        }
        auto* outcome_type=llvm::StructType::get(context_,{i32(),i32(),i64()});
        auto* outcome=entry_alloca(outcome_type,"files.outcome");
        auto* text=b_.getInt32(inst.op==Op::FilesReadText);
        auto* value=inst.op==Op::FilesReadAt?
            runtime("syntrel_files_read_at",ptr(),{ptr(),ptr(),i64(),ptr(),ptr(),i64(),i64()},
                {blob_context_,path,path_size,files_remaining_,outcome,args[1],args[2]}):
            args.size()==2?
            runtime("syntrel_files_read_limited",ptr(),{ptr(),ptr(),i64(),ptr(),i32(),ptr(),i64()},
                {blob_context_,path,path_size,files_remaining_,text,outcome,args[1]}):
            runtime("syntrel_files_read",ptr(),{ptr(),ptr(),i64(),ptr(),i32(),ptr()},
                {blob_context_,path,path_size,files_remaining_,text,outcome});
        auto* code=b_.CreateAlignedLoad(i32(),outcome,llvm::Align(4));
        check_status(code);
        auto* function=b_.GetInsertBlock()->getParent();
        auto* good=llvm::BasicBlock::Create(context_,"files.ok",function);
        auto* bad=llvm::BasicBlock::Create(context_,"files.err",function);
        auto* join=llvm::BasicBlock::Create(context_,"files.join",function);
        b_.CreateCondBr(b_.CreateICmpEQ(code,status(SYNTREL_FILE_OK)),good,bad);
        b_.SetInsertPoint(bad);
        auto* offset=b_.CreateAlignedLoad(i64(),b_.CreateStructGEP(outcome_type,outcome,2),llvm::Align(8));
        auto* error=b_.CreateInsertValue(zero(result.type_arguments[1]),b_.CreateSub(code,status(1)),{0});
        error=b_.CreateInsertValue(error,offset,{SYNTREL_FILE_INVALID_UTF8,0});
        auto* err=result_error_value(result,error);
        b_.CreateBr(join);
        b_.SetInsertPoint(good);
        auto* ok=result_ok(result,checked_blob(value,error_site,location,return_type));
        auto* success=b_.GetInsertBlock();
        b_.CreateBr(join);
        b_.SetInsertPoint(join);
        auto* phi=b_.CreatePHI(ty(result),2);
        phi->addIncoming(ok,success);phi->addIncoming(err,bad);
        return phi;
    }
    llvm::Value* compare_ascii_literal(llvm::Value* value,std::string_view bytes,
                                       llvm::Value* start=nullptr,llvm::Value* stop=nullptr) {
        auto* size=b_.getInt64(bytes.size());
        // Bound generated code for long keys, still without allocating a runtime Text.
        if (bytes.size()>32) {
            auto* key=metadata(llvm::ConstantDataArray::getString(context_,llvm::StringRef(bytes),false),"ascii.key");
            if (start) return b_.CreateICmpNE(runtime("syntrel_blob_eq_ascii_range_literal",i32(),
                {ptr(),ptr(),i64(),i64(),i64()},{value,key,size,start,stop}),b_.getInt32(0));
            return b_.CreateICmpNE(runtime("syntrel_blob_eq_ascii_literal",i32(),{ptr(),ptr(),i64()},
                                           {value,key,size}),b_.getInt32(0));
        }
        auto* length=blob_length(value);
        auto* same=start?b_.CreateAnd(b_.CreateICmpULE(start,stop),b_.CreateAnd(
            b_.CreateICmpULE(stop,length),b_.CreateICmpEQ(b_.CreateSub(stop,start),size))):
            b_.CreateICmpEQ(length,size);
        if (bytes.empty()) return same;
        auto* entry=b_.GetInsertBlock();
        auto* test=llvm::BasicBlock::Create(context_,"ascii.compare",entry->getParent());
        auto* done=llvm::BasicBlock::Create(context_,"ascii.done",entry->getParent());
        b_.CreateCondBr(same,test,done);
        b_.SetInsertPoint(test);
        auto* data=blob_data(value);
        if (start) data=b_.CreateGEP(b_.getInt8Ty(),data,start);
        llvm::Value* equal=b_.getTrue();
        for (std::size_t at=0;at<bytes.size();) {
            // Read only complete words. Only letter positions admit two input bytes.
            auto n=std::bit_floor(std::min<std::size_t>(bytes.size()-at,8));
            std::uint64_t mask=0,expected=0;
            for (std::size_t i=0;i<n;++i) {
                auto c=static_cast<unsigned char>(sequence::ascii_lower(bytes[at+i]));
                expected|=std::uint64_t(c)<<(8*i);
                if (c>='a' && c<='z') mask|=std::uint64_t(0x20)<<(8*i);
            }
            auto* width=b_.getIntNTy(n*8);
            auto* address=b_.CreateGEP(b_.getInt8Ty(),data,b_.getInt64(at));
            auto* word=byte_order(b_.CreateAlignedLoad(width,address,llvm::Align(1)),true);
            auto* folded=b_.CreateOr(word,llvm::ConstantInt::get(width,mask));
            equal=b_.CreateAnd(equal,b_.CreateICmpEQ(folded,llvm::ConstantInt::get(width,expected)));
            at+=n;
        }
        b_.CreateBr(done);
        b_.SetInsertPoint(done);
        auto* result=b_.CreatePHI(b_.getInt1Ty(),2);
        result->addIncoming(b_.getFalse(),entry);
        result->addIncoming(equal,test);
        return result;
    }

    // Skip full blocks only when every byte lets the scalar scan continue.
    // A mixed block already tells us the exact stopping lane. Only the tail needs scalar loads.
    llvm::Value* scan_byte_blocks(llvm::Value* data,llvm::Value* length,llvm::Value* start,
                                  std::string_view table,bool skip,llvm::PHINode* result) {
        llvm::SmallVector<std::pair<unsigned,unsigned>,2> ranges;
        for (unsigned i=0;i<table.size();) {
            if (table[i]!=static_cast<char>(skip)) { ++i; continue; }
            if (ranges.size()==2) return start;
            auto first=i++;
            while (i<table.size() && table[i]==static_cast<char>(skip)) ++i;
            ranges.emplace_back(first,i-first);
        }
        if (ranges.empty() || ranges.front().second==256) return start;
        constexpr unsigned width=16;
        auto* entry=b_.GetInsertBlock();
        auto* f=entry->getParent();
        auto* test=llvm::BasicBlock::Create(context_,"block.test",f);
        auto* scan=llvm::BasicBlock::Create(context_,"block.scan",f);
        auto* tail=llvm::BasicBlock::Create(context_,"block.tail",f);
        // Clamp even UINT64_MAX before subtracting. Every step stays <= length.
        auto* initial=b_.CreateSelect(b_.CreateICmpULT(start,length),start,length);
        b_.CreateBr(test);
        b_.SetInsertPoint(test);
        auto* index=b_.CreatePHI(i64(),2);
        index->addIncoming(initial,entry);
        b_.CreateCondBr(b_.CreateICmpUGE(b_.CreateSub(length,index),b_.getInt64(width)),scan,tail);
        b_.SetInsertPoint(scan);
        auto* address=b_.CreateGEP(b_.getInt8Ty(),data,index);
        auto* block=b_.CreateAlignedLoad(llvm::FixedVectorType::get(b_.getInt8Ty(),width),address,llvm::Align(1));
        auto splat=[&](unsigned n) { return b_.CreateVectorSplat(width,b_.getInt8(n)); };
        llvm::Value* match=nullptr;
        for (auto [first,count]:ranges) {
            // Wrapping subtraction maps [first,first+count) onto [0,count).
            auto* inside=b_.CreateICmpULT(b_.CreateSub(block,splat(first)),splat(count));
            match=match?b_.CreateOr(match,inside):inside;
        }
        index->addIncoming(b_.CreateAdd(index,b_.getInt64(width)),scan);
        auto* found=llvm::BasicBlock::Create(context_,"block.found",f);
        b_.CreateCondBr(b_.CreateAndReduce(match),test,found);
        b_.SetInsertPoint(found);
        // On AArch64 narrow pairs of 00/ff bytes to nibbles with SHRN.
        // On other targets the mask contains one bit per byte.
        auto* stops=b_.CreateNot(match);
        const bool arm=module_.getTargetTriple().getArch()==llvm::Triple::aarch64;
        llvm::Value* mask;
        if (arm) {
            auto* lanes=b_.CreateSExt(stops,block->getType());
            auto* pairs=b_.CreateBitCast(lanes,llvm::FixedVectorType::get(b_.getInt16Ty(),8));
            auto* packed=b_.CreateTrunc(b_.CreateLShr(pairs,4),llvm::FixedVectorType::get(b_.getInt8Ty(),8));
            mask=b_.CreateBitCast(packed,i64());
        } else {
            mask=b_.CreateBitCast(stops,b_.getInt16Ty());
        }
        // The first vector lane occupies the most significant bits on big endian.
        auto count=module_.getDataLayout().isLittleEndian()?llvm::Intrinsic::cttz:llvm::Intrinsic::ctlz;
        auto* zeros=llvm::Intrinsic::getOrInsertDeclaration(&module_,count,{mask->getType()});
        auto* bit=b_.CreateCall(zeros,{mask,b_.getTrue()});
        auto* lane=arm?b_.CreateLShr(bit,2):b_.CreateZExt(bit,i64());
        result->addIncoming(b_.CreateAdd(index,lane),found);
        b_.CreateBr(result->getParent());
        b_.SetInsertPoint(tail);
        return index;
    }

    // Identical literal sets share one read-only table per module.
    std::unordered_map<llvm::Constant*,llvm::Constant*> byte_tables_;
    llvm::Value* scan_byte_set(llvm::Value* value,llvm::Value* start,std::string_view bytes,bool skip,
                               llvm::Value* stop=nullptr) {
        auto* init=llvm::ConstantDataArray::getString(context_,llvm::StringRef(bytes),false);
        auto& table=byte_tables_[init];
        if (!table) table=metadata(init,"byte.membership");
        auto* length=blob_length(value);
        // A skip saturates at the available prefix. An invalid search misses.
        if (stop) length=b_.CreateSelect(b_.CreateICmpULE(stop,length),stop,skip?length:b_.getInt64(0));
        auto* data=blob_data(value);
        auto* done=llvm::BasicBlock::Create(context_,"bytes.done",b_.GetInsertBlock()->getParent());
        auto* offset=llvm::PHINode::Create(i64(),3,"bytes.offset",done);
        start=scan_byte_blocks(data,length,start,bytes,skip,offset);
        auto* entry=b_.GetInsertBlock();
        auto* f=entry->getParent();
        auto* test=llvm::BasicBlock::Create(context_,"bytes.test",f);
        auto* scan=llvm::BasicBlock::Create(context_,"bytes.scan",f);
        b_.CreateBr(test);
        b_.SetInsertPoint(test);
        auto* index=b_.CreatePHI(i64(),2);
        index->addIncoming(start,entry);
        b_.CreateCondBr(b_.CreateICmpULT(index,length),scan,done);
        b_.SetInsertPoint(scan);
        auto* byte=b_.CreateLoad(b_.getInt8Ty(),b_.CreateGEP(b_.getInt8Ty(),data,index));
        auto* slot=b_.CreateGEP(b_.getInt8Ty(),table,b_.CreateZExt(byte,i64()));
        auto* member=b_.CreateLoad(b_.getInt8Ty(),slot);
        index->addIncoming(b_.CreateAdd(index,b_.getInt64(1)),scan);
        b_.CreateCondBr(b_.CreateICmpEQ(member,b_.getInt8(skip?1:0)),test,done);
        b_.SetInsertPoint(done);
        offset->addIncoming(skip?length:b_.getInt64(UINT64_MAX),test);
        offset->addIncoming(index,scan);
        return offset;
    }
    llvm::Value* find_byte_range(llvm::Value* value,llvm::Value* start,llvm::Value* stop,
                                 bool reverse,std::uint8_t needle) {
        auto* entry=b_.GetInsertBlock();
        auto* f=entry->getParent();
        auto* check=llvm::BasicBlock::Create(context_,"find.width",f);
        auto* slow=llvm::BasicBlock::Create(context_,"find.long",f);
        auto* scan=llvm::BasicBlock::Create(context_,"find.byte",f);
        auto* next=llvm::BasicBlock::Create(context_,"find.next",f);
        auto* done=llvm::BasicBlock::Create(context_,"find.done",f);
        // Reject empty and invalid windows before forming either endpoint.
        auto* valid=b_.CreateAnd(b_.CreateICmpULT(start,stop),b_.CreateICmpULE(stop,blob_length(value)));
        b_.CreateCondBr(valid,check,done);
        b_.SetInsertPoint(check);
        auto* data=blob_data(value);
        auto* first=reverse?b_.CreateSub(stop,b_.getInt64(1)):start;
        // Longer misses are faster in the runtime's block searches.
        b_.CreateCondBr(b_.CreateICmpULT(b_.CreateSub(stop,start),b_.getInt64(8)),scan,slow);
        b_.SetInsertPoint(slow);
        auto* other=runtime("syntrel_blob_find_byte_range",i64(),{ptr(),i32(),i64(),i64(),i32()},
                            {value,b_.getInt32(needle),start,stop,b_.getInt32(reverse)});
        b_.CreateBr(done);
        b_.SetInsertPoint(scan);
        auto* index=b_.CreatePHI(i64(),2);
        index->addIncoming(first,check);
        auto* byte=b_.CreateLoad(b_.getInt8Ty(),b_.CreateGEP(b_.getInt8Ty(),data,index));
        b_.CreateCondBr(b_.CreateICmpEQ(byte,b_.getInt8(needle)),done,next);
        b_.SetInsertPoint(next);
        auto* step=b_.CreateAdd(index,b_.getInt64(reverse?UINT64_MAX:1));
        index->addIncoming(step,next);
        b_.CreateCondBr(reverse?b_.CreateICmpEQ(index,start):b_.CreateICmpEQ(step,stop),done,scan);
        b_.SetInsertPoint(done);
        auto* result=b_.CreatePHI(i64(),4);
        result->addIncoming(b_.getInt64(UINT64_MAX),entry);
        result->addIncoming(b_.getInt64(UINT64_MAX),next);
        result->addIncoming(index,scan);
        result->addIncoming(other,slow);
        return result;
    }
    llvm::Value* blob_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,
                               const std::unordered_map<Reg,Type>& types,llvm::Value* error_site,std::uint32_t location,const Type& return_type) {
        auto* value=args[0];
        llvm::Constant *pattern=nullptr,*pattern_size=nullptr;
        if (inst.literal && has_pattern_operand(inst.op) && inst.op!=Op::EqIgnoreAsciiCase) {
            const auto& bytes=inst.literal->data.bytes();
            pattern=b_.CreateGlobalString(llvm::StringRef(bytes),"pattern");
            pattern_size=b_.getInt64(bytes.size());
        }
        auto find_literal=[&](llvm::Value* bound,bool reverse) {
            return runtime("syntrel_blob_find_literal",i64(),{ptr(),ptr(),i64(),i64(),i32(),i32()},
                {value,pattern,pattern_size,bound,b_.getInt32(reverse),b_.getInt32(types.at(inst.operands[0]).is_text())});
        };
        switch (inst.op) {
        case Op::JoinList: {
            auto* slots=list_address(args[1],b_.getInt64(0));
            auto* count=list_length(args[1]);
            return checked_blob(runtime("syntrel_blob_join_list",ptr(),{ptr(),ptr(),ptr(),i64()},
                                {blob_context_,value,slots,count}),error_site,location,return_type);
        }
        case Op::TextJoin:
            for (std::size_t i=0;i<args.size();++i)
                b_.CreateStore(args[i],b_.CreateGEP(ptr(),text_join_scratch_,b_.getInt64(i)));
            return checked_blob(runtime("syntrel_blob_join",ptr(),{ptr(),ptr(),i64()},
                {blob_context_,text_join_scratch_,b_.getInt64(args.size())}),error_site,location,return_type);
        case Op::Add:
            if (auto it=blob_reservations_.find(inst.result.id);it!=blob_reservations_.end()) {
                const auto& hint=it->second;
                return checked_blob(runtime("syntrel_blob_concat_reserved",ptr(),{ptr(),ptr(),ptr(),i64(),i64(),i32()},
                    {blob_context_,value,args[1],b_.getInt64(hint.seed),b_.getInt64(hint.capacity),b_.getInt32(hint.prepend)}),
                    error_site,location,return_type);
            }
            return checked_blob(runtime("syntrel_blob_concat",ptr(),{ptr(),ptr(),ptr()},{blob_context_,value,args[1]}),
                                error_site,location,return_type);
        case Op::Index: case Op::GetIndex: {
            const auto& source=types.at(inst.operands[0]);
            llvm::Value* idx;
            if (inst.literal) {
                const auto& bits=inst.literal->bits;
                auto* limit=runtime("syntrel_big_context_bits",i32(),{ptr()},{runtime_context_});
                guard(b_.CreateICmpUGE(limit,b_.getInt32(bits.getBitWidth())),
                      error_site,location,SYNTREL_BIGINT_BITS,return_type);
                const auto magnitude=(bits.isNegative()?-bits:bits).getLimitedValue(INT64_MAX);
                idx=b_.getInt64(bits.isNegative()?-magnitude:magnitude);
            } else idx=normalized_index(args[1],types.at(inst.operands[1]));
            auto check=[&](llvm::Value* valid) {
                auto* raw=inst.literal?llvm::ConstantInt::get(context_,inst.literal->bits):args[1];
                auto* type=inst.literal?nullptr:&types.at(inst.operands[1]);
                guard_index(valid,error_site,location,return_type,raw,type,[&]{
                    return source.is_text()?runtime("syntrel_blob_scalar_length",i64(),{ptr()},{value}):blob_length(value);
                },source.is_text());
            };
            if (!source.is_text()) {
                // A negative normalized index is larger than every legal byte length.
                auto* valid=b_.CreateICmpULT(idx,blob_length(value));
                auto read=[&]() {
                    return b_.CreateLoad(b_.getInt8Ty(),b_.CreateGEP(b_.getInt8Ty(),blob_data(value),idx));
                };
                if (inst.op==Op::Index) {
                    check(valid);
                    return read();
                }
                auto* entry=b_.GetInsertBlock();
                auto* hit=llvm::BasicBlock::Create(context_,"byte.some",entry->getParent());
                auto* done=llvm::BasicBlock::Create(context_,"byte.done",entry->getParent());
                b_.CreateCondBr(valid,hit,done);
                b_.SetInsertPoint(hit);
                auto* none=zero(inst.result.type);
                auto* some=b_.CreateInsertValue(b_.CreateInsertValue(none,b_.getInt32(1),{0}),read(),{2,0});
                b_.CreateBr(done);
                b_.SetInsertPoint(done);
                auto* result=b_.CreatePHI(ty(inst.result.type),2);
                result->addIncoming(none,entry);
                result->addIncoming(some,hit);
                return result;
            }
            auto* raw=runtime("syntrel_blob_index",i32(),{ptr(),i64(),i32()},{value,idx,b_.getInt32(1)});
            auto* valid=b_.CreateICmpNE(raw,b_.getInt32(UINT32_MAX));
            auto element=Type::character();
            auto* data=b_.CreateTrunc(raw,ty(element));
            if (inst.op==Op::Index) {
                check(valid);
                return data;
            }
            const auto& option=inst.result.type;
            auto* tag=b_.CreateSelect(valid,b_.getInt32(1),b_.getInt32(0));
            auto* selected=b_.CreateSelect(valid,data,zero(element));
            auto* payload=b_.CreateInsertValue(zero(option.elements[1]),selected,{0});
            return b_.CreateInsertValue(b_.CreateInsertValue(zero(option),tag,{0}),payload,{2});
        }
        case Op::Slice: case Op::TrySlice: {
            const auto& source=types.at(inst.operands[0]);
            llvm::Value* bounds[3]{b_.getInt64(0),b_.getInt64(0),b_.getInt64(0)};
            unsigned arg=1;
            for (unsigned i=0;i<3;++i) if (*inst.index&(1u<<i)) {
                bounds[i]=normalized_index(args[arg],types.at(inst.operands[arg]));
                ++arg;
            }
            auto* slice=runtime("syntrel_blob_slice",ptr(),{ptr(),ptr(),i32(),i64(),i64(),i64(),i32()},
                {blob_context_,value,b_.getInt32(*inst.index),bounds[0],bounds[1],bounds[2],b_.getInt32(source.is_text())});
            if (inst.op==Op::Slice) return checked_blob(slice,error_site,location,return_type);
            auto* f=b_.GetInsertBlock()->getParent();
            auto* good=llvm::BasicBlock::Create(context_,"slice.ok",f);
            auto* bad=llvm::BasicBlock::Create(context_,"slice.err",f);
            auto* join=llvm::BasicBlock::Create(context_,"slice.join",f);
            b_.CreateCondBr(b_.CreateIsNotNull(slice),good,bad);
            b_.SetInsertPoint(bad);
            auto* code=blob_status();
            auto* is_bounds=b_.CreateICmpEQ(code,status(SYNTREL_SLICE_BOUNDS));
            auto* is_step=b_.CreateICmpEQ(code,status(SYNTREL_SLICE_STEP));
            guard_code(b_.CreateOr(is_bounds,is_step),error_site,location,nullptr,return_type);
            auto* err=result_error(inst.result.type,b_.CreateSelect(is_bounds,b_.getInt32(0),b_.getInt32(1)));
            auto* failure=b_.GetInsertBlock();b_.CreateBr(join);
            b_.SetInsertPoint(good);
            auto* ok=result_ok(inst.result.type,slice);b_.CreateBr(join);
            b_.SetInsertPoint(join);
            auto* phi=b_.CreatePHI(ty(inst.result.type),2);
            phi->addIncoming(ok,good);phi->addIncoming(err,failure);return phi;
        }
        case Op::StartsWith: case Op::EndsWith:
            return b_.CreateICmpNE(pattern?
                runtime("syntrel_blob_matches_literal",i32(),{ptr(),ptr(),i64(),i32()},
                    {value,pattern,pattern_size,b_.getInt32(inst.op==Op::EndsWith)}):
                runtime("syntrel_blob_matches_edge",i32(),{ptr(),ptr(),i32()},
                {value,args[1],b_.getInt32(inst.op==Op::EndsWith)}),b_.getInt32(0));
        case Op::ContainsText:
            return b_.CreateICmpNE(pattern?find_literal(b_.getInt64(0),false):
                runtime("syntrel_blob_find",i64(),{ptr(),ptr(),i64()},
                {value,args[1],b_.getInt64(0)}),b_.getInt64(UINT64_MAX));
        case Op::TextByteSlice: case Op::StripPrefix: case Op::StripSuffix: {
            auto* slot=entry_alloca(ptr(),"text.range");
            auto* code=inst.op==Op::TextByteSlice?
                runtime("syntrel_blob_text_slice",i32(),{ptr(),ptr(),i64(),i64(),ptr()},
                        {blob_context_,value,args[1],args[2],slot}):
                pattern?runtime("syntrel_blob_strip_literal",i32(),{ptr(),ptr(),ptr(),i64(),i32(),ptr()},
                    {blob_context_,value,pattern,pattern_size,b_.getInt32(inst.op==Op::StripSuffix),slot}):
                runtime("syntrel_blob_strip",i32(),{ptr(),ptr(),ptr(),i32(),ptr()},
                {blob_context_,value,args[1],b_.getInt32(inst.op==Op::StripSuffix),slot});
            guard_code(b_.CreateICmpEQ(code,status(0)),error_site,location,code,return_type);
            auto* rest=b_.CreateLoad(ptr(),slot);
            auto* tag=b_.CreateZExt(b_.CreateIsNotNull(rest),i32());
            auto* result=b_.CreateInsertValue(zero(inst.result.type),tag,{0});
            return b_.CreateInsertValue(result,rest,{2,0});
        }
        case Op::SplitOnce: case Op::RSplitOnce: {
            auto* left=entry_alloca(ptr(),"split.left");
            auto* right=entry_alloca(ptr(),"split.right");
            auto* code=pattern?
                runtime("syntrel_blob_split_literal",i32(),{ptr(),ptr(),ptr(),i64(),i32(),ptr(),ptr()},
                    {blob_context_,value,pattern,pattern_size,b_.getInt32(inst.op==Op::RSplitOnce),left,right}):
                runtime("syntrel_blob_split_once",i32(),{ptr(),ptr(),ptr(),i32(),ptr(),ptr()},
                {blob_context_,value,args[1],b_.getInt32(inst.op==Op::RSplitOnce),left,right});
            guard_code(b_.CreateICmpEQ(code,status(0)),error_site,location,code,return_type);
            auto* first=b_.CreateLoad(ptr(),left);
            auto* tag=b_.CreateZExt(b_.CreateIsNotNull(first),i32());
            auto* result=b_.CreateInsertValue(zero(inst.result.type),tag,{0});
            result=b_.CreateInsertValue(result,first,{2,0,0});
            return b_.CreateInsertValue(result,b_.CreateLoad(ptr(),right),{2,0,1});
        }
        case Op::TrimText:
            return checked_blob(runtime("syntrel_blob_trim",ptr(),{ptr(),ptr()},{blob_context_,value}),
                                error_site,location,return_type);
        case Op::AsciiLower:
            return checked_blob(runtime("syntrel_blob_ascii_lower",ptr(),{ptr(),ptr()},{blob_context_,value}),
                                error_site,location,return_type);
        case Op::EqIgnoreAsciiCase:
            if (inst.literal && args.size()==3)
                return compare_ascii_literal(value,inst.literal->data.bytes(),args[1],args[2]);
            if (args.size()==4)
                return b_.CreateICmpNE(runtime("syntrel_blob_eq_ascii_range",i32(),{ptr(),ptr(),i64(),i64()},
                                               {value,args[1],args[2],args[3]}),b_.getInt32(0));
            if (inst.literal) return compare_ascii_literal(value,inst.literal->data.bytes());
            return b_.CreateICmpNE(runtime("syntrel_blob_eq_ignore_ascii_case",i32(),{ptr(),ptr()},
                                           {value,args[1]}),b_.getInt32(0));
        case Op::PreviousField: case Op::TextBounds: {
            bool trim=args.size()==1;
            auto* stop=entry_alloca(i64(),"bounds.end");
            auto* begin=inst.op==Op::PreviousField?
                runtime("syntrel_blob_previous_field",i64(),{ptr(),i64(),ptr()},{value,args[1],stop}):
                runtime("syntrel_blob_text_bounds_wide",i64(),{ptr(),i64(),i32(),ptr()},
                {value,trim?b_.getInt64(0):args[1],b_.getInt32(trim),stop});
            auto* end=b_.CreateLoad(i64(),stop);
            auto* pair=b_.CreateInsertValue(zero(Type::tuple({Type::natural(64),Type::natural(64)})),begin,{0});
            pair=b_.CreateInsertValue(pair,end,{1});
            if (trim) return pair;
            auto* none=zero(inst.result.type);
            auto* some=b_.CreateInsertValue(b_.CreateInsertValue(none,b_.getInt32(1),{0}),pair,{2,0});
            return b_.CreateSelect(b_.CreateICmpEQ(begin,end),none,some);
        }
        case Op::TextNext: {
            auto* stop=entry_alloca(i64(),"scalar.end");
            auto* scalar=runtime("syntrel_blob_text_next_wide",i32(),{ptr(),i64(),ptr()},{value,args[1],stop});
            guard(b_.CreateICmpNE(scalar,b_.getInt32(UINT32_MAX)),error_site,location,SYNTREL_TEXT_CURSOR,return_type);
            auto* pair=b_.CreateInsertValue(zero(inst.result.type),b_.CreateTrunc(scalar,ty(Type::character())),{0});
            return b_.CreateInsertValue(pair,b_.CreateLoad(i64(),stop),{1});
        }
        case Op::FindBytes: case Op::RFindBytes: case Op::FindAnyByte: {
            const bool reverse=inst.op==Op::RFindBytes;
            const auto position=inst.literal?1u:2u;
            auto* bound=args.size()>position?args[position]:
                reverse?blob_length(value):b_.getInt64(0);
            auto symbol=reverse?"syntrel_blob_rfind":inst.op==Op::FindBytes?"syntrel_blob_find":"syntrel_blob_find_any";
            auto* hit=inst.op==Op::FindAnyByte && args.size()==position+2?
                (inst.literal?scan_byte_set(value,bound,inst.literal->data.bytes(),false,args[position+1]):
                    runtime("syntrel_blob_find_any_range",i64(),{ptr(),ptr(),i64(),i64()},{value,args[1],bound,args[3]})):
                args.size()==position+2?
                (pattern && inst.literal->data.bytes().size()==1?
                    find_byte_range(value,bound,args[position+1],reverse,inst.literal->data.bytes().front()):
                 pattern?runtime("syntrel_blob_find_range_literal",i64(),{ptr(),ptr(),i64(),i64(),i64(),i32()},
                                 {value,pattern,pattern_size,bound,args[position+1],b_.getInt32(reverse)}):
                         runtime("syntrel_blob_find_range",i64(),{ptr(),ptr(),i64(),i64(),i32()},
                                 {value,args[1],bound,args[position+1],b_.getInt32(reverse)})):
                pattern?find_literal(bound,reverse):
                inst.literal?scan_byte_set(value,bound,inst.literal->data.bytes(),false):
                types.at(inst.operands[0]).is_text()?
                runtime("syntrel_blob_find_text_offset",i64(),{ptr(),ptr(),i64(),i32()},
                        {value,args[1],bound,b_.getInt32(reverse)}):
                runtime(symbol,i64(),{ptr(),ptr(),i64()},{value,args[1],bound});
            auto* none=zero(inst.result.type);
            auto* some=b_.CreateInsertValue(b_.CreateInsertValue(none,b_.getInt32(1),{0}),hit,{2,0});
            return b_.CreateSelect(b_.CreateICmpEQ(hit,b_.getInt64(UINT64_MAX)),none,some);
        }
        case Op::TcpClient: case Op::Tcp: {
            llvm::Value* result=zero(inst.result.type);
            if (!entry_.files_runtime) {
                transfer(Handles{{},{value},{}},{},error_site,location,return_type);
                result=b_.CreateInsertValue(result,b_.getInt64(1),{0});
                return b_.CreateInsertValue(result,value,{2});
            }
            auto* code=entry_alloca(i64(),"tcp.status");
            auto* number=entry_alloca(i64(),"tcp.value");
            auto* bytes=args.size()==6?
                runtime("syntrel_tcp_blocks",ptr(),{ptr(),ptr(),i64(),i64(),i64(),ptr(),ptr(),i64(),ptr(),ptr(),ptr()},
                    {blob_context_,value,args[1],args[2],args[3],args[4],list_address(args[5],b_.getInt64(0)),
                     list_length(args[5]),code,number,files_remaining_}):
                args.size()==5?
                runtime("syntrel_tcp_range",ptr(),{ptr(),ptr(),i64(),i64(),i64(),i64(),ptr(),ptr(),ptr()},
                    {blob_context_,value,args[1],args[2],args[3],args[4],code,number,files_remaining_}):
                args.size()==4?
                runtime("syntrel_tcp_pair",ptr(),{ptr(),ptr(),ptr(),i64(),i64(),ptr(),ptr()},
                    {blob_context_,value,args[3],args[1],args[2],code,number}):
                runtime("syntrel_tcp_io",ptr(),{ptr(),ptr(),i64(),i64(),ptr(),ptr(),ptr()},
                    {blob_context_,value,args[1],args[2],code,number,files_remaining_});
            auto* data=checked_blob(bytes,error_site,location,return_type);
            result=b_.CreateInsertValue(result,b_.CreateAlignedLoad(i64(),code,llvm::Align(8)),{0});
            result=b_.CreateInsertValue(result,b_.CreateAlignedLoad(i64(),number,llvm::Align(8)),{1});
            return b_.CreateInsertValue(result,data,{2});
        }
        case Op::JsonQuote:
            return checked_blob(runtime("syntrel_blob_json_quote",ptr(),{ptr(),ptr()},{blob_context_,value}),
                                error_site,location,return_type);
        case Op::JsonReadString: {
            auto* next=entry_alloca(i64(),"json.next");
            auto* text=runtime("syntrel_blob_json_read",ptr(),{ptr(),ptr(),i64(),ptr()},
                               {blob_context_,value,args[1],next});
            auto* code=blob_status();
            guard_code(b_.CreateICmpEQ(code,status(SYNTREL_OK)),error_site,location,nullptr,return_type);
            auto* none=zero(inst.result.type);
            auto* some=b_.CreateInsertValue(none,b_.getInt32(1),{0});
            some=b_.CreateInsertValue(some,text,{2,0,0});
            some=b_.CreateInsertValue(some,b_.CreateAlignedLoad(i64(),next,llvm::Align(8)),{2,0,1});
            return b_.CreateSelect(b_.CreateIsNull(text),none,some);
        }
        case Op::SkipAnyByte:
            if (inst.literal) return scan_byte_set(value,args.size()>=2?args[1]:b_.getInt64(0),
                                                    inst.literal->data.bytes(),true,args.size()==3?args[2]:nullptr);
            if (args.size()==4) return runtime("syntrel_blob_skip_any_range",i64(),{ptr(),ptr(),i64(),i64()},
                                              {value,args[1],args[2],args[3]});
            return runtime("syntrel_blob_skip_any",i64(),{ptr(),ptr(),i64()},
                {value,args[1],args.size()==3?args[2]:b_.getInt64(0)});
        case Op::CountByte:
            return runtime("syntrel_blob_count_byte",i64(),{ptr(),i32()},{value,b_.CreateZExt(args[1],i32())});
        case Op::ByteLength:
            return blob_length(value);
        case Op::ScalarLength:
            return runtime("syntrel_blob_scalar_length",i64(),{ptr()},{value});
        case Op::EncodeUtf8:
            if (inst.transferred.empty()) transfer(Handles{{},{value},{}},{},error_site,location,return_type);
            return value;
        case Op::ProcessCapture:
            return process_capture(inst,args,error_site,location,return_type);
        case Op::FilesReadText: case Op::FilesReadBytes: case Op::FilesReadAt: case Op::FilesWriteText: case Op::FilesWriteBytes: case Op::FilesReplaceBytes: case Op::FilesAppendBytes:
            return file_operation(inst,args,is_file_write(inst.op) && types.at(inst.operands[1]).is_list(),error_site,location,return_type);
        case Op::ConsoleWrite: case Op::ConsoleWriteLine: case Op::ConsoleWriteBytes:
        case Op::StderrWrite: case Op::StderrWriteLine: case Op::StderrWriteBytes: {
            auto* bytes=blob_data(value);
            auto* size=blob_length(value);
            auto* progress=entry_alloca(i64(),"console.progress");
            auto* code=runtime("syntrel_console_write_to",i32(),{ptr(),i32(),ptr(),i64(),i32(),ptr()},
                {console_context_,b_.getInt32(writes_stderr(inst.op)?SYNTREL_CONSOLE_STDERR:SYNTREL_CONSOLE_STDOUT),
                 bytes,size,b_.getInt32(writes_line(inst.op)),progress});
            auto* failure=b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_CONSOLE_BUDGET)),
                status(SYNTREL_CONSOLE_LIMIT),status(SYNTREL_CONSOLE_PROTOCOL));
            guard_code(b_.CreateICmpULE(code,status(SYNTREL_CONSOLE_FAILED)),error_site,location,failure,return_type);
            const auto& result=inst.result.type;
            auto* failed=b_.CreateICmpEQ(code,status(SYNTREL_CONSOLE_FAILED));
            auto* err=b_.CreateInsertValue(zero(result.type_arguments[1]),b_.CreateZExt(failed,i32()),{0});
            err=b_.CreateInsertValue(err,b_.CreateAlignedLoad(i64(),progress,llvm::Align(8)),{2,0});
            return b_.CreateSelect(b_.CreateICmpEQ(code,status(SYNTREL_CONSOLE_OK)),
                result_ok(result,zero(Type::unit())),result_error_value(result,err));
        }
        case Op::DecodeRange: case Op::DecodeUtf8: {
            auto* f=b_.GetInsertBlock()->getParent();
            auto* good=llvm::BasicBlock::Create(context_,"utf8.ok",f);
            auto* bad=llvm::BasicBlock::Create(context_,"utf8.err",f);
            auto* join=llvm::BasicBlock::Create(context_,"utf8.join",f);
            llvm::Value* offset;
            if (inst.op==Op::DecodeRange) {
                auto* slot=entry_alloca(i64(),"utf8.offset");
                value=runtime("syntrel_blob_decode_range",ptr(),{ptr(),ptr(),i64(),i64(),ptr()},
                    {blob_context_,value,args[1],args[2],slot});
                offset=b_.CreateLoad(i64(),slot);
            } else offset=runtime("syntrel_blob_utf8_error_offset",i64(),{ptr()},{value});
            b_.CreateCondBr(b_.CreateICmpEQ(offset,b_.getInt64(UINT64_MAX)),good,bad);
            b_.SetInsertPoint(bad);
            auto* error=b_.CreateInsertValue(zero(inst.result.type.type_arguments[1]),offset,{1,0});
            auto* err=result_error_value(inst.result.type,error);
            if (!inst.transferred.empty()) transfer({},Handles{{},{value},{}},error_site,location,return_type);
            auto* failure=b_.GetInsertBlock();b_.CreateBr(join);
            b_.SetInsertPoint(good);
            if (inst.op==Op::DecodeRange) value=checked_blob(value,error_site,location,return_type);
            else if (inst.transferred.empty()) transfer(Handles{{},{value},{}},{},error_site,location,return_type);
            auto* ok=result_ok(inst.result.type,value);
            auto* success=b_.GetInsertBlock();b_.CreateBr(join);
            b_.SetInsertPoint(join);
            auto* phi=b_.CreatePHI(ty(inst.result.type),2);
            phi->addIncoming(ok,success);phi->addIncoming(err,failure);return phi;
        }
        case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual: case Op::Greater: case Op::GreaterEqual: {
            if (inst.literal) {
                const auto& bytes=inst.literal->data.bytes();
                auto* key=metadata(llvm::ConstantDataArray::getString(context_,llvm::StringRef(bytes),false),"exact.key");
                auto* same=runtime("syntrel_blob_eq_literal",i32(),{ptr(),ptr(),i64()},
                                   {value,key,b_.getInt64(bytes.size())});
                return inst.op==Op::Equal?b_.CreateICmpNE(same,b_.getInt32(0)):b_.CreateICmpEQ(same,b_.getInt32(0));
            }
            auto* order=runtime("syntrel_blob_compare",i32(),{ptr(),ptr()},{value,args[1]});
            auto predicate=inst.op==Op::Equal?llvm::CmpInst::ICMP_EQ:inst.op==Op::NotEqual?llvm::CmpInst::ICMP_NE:
                inst.op==Op::Less?llvm::CmpInst::ICMP_SLT:inst.op==Op::LessEqual?llvm::CmpInst::ICMP_SLE:
                inst.op==Op::Greater?llvm::CmpInst::ICMP_SGT:llvm::CmpInst::ICMP_SGE;
            return b_.CreateICmp(predicate,order,b_.getInt32(0));
        }
        default:codegen_error("invalid Text/Bytes operation");
        }
    }
    llvm::Value* try_construct(const Instruction& inst,const std::vector<llvm::Value*>& args,
                               llvm::Value* site_ptr,std::uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        const auto& target=result.type_arguments[0];
        llvm::Value* candidate=zero(target);
        for (unsigned i=0;i<args.size();++i)
            candidate=b_.CreateInsertValue(candidate,args[i],{i});
        auto* valid=target.is_distinct()?range_valid(target,args[0]):invariant_valid(target,candidate);
        auto* f=b_.GetInsertBlock()->getParent();
        auto* good=llvm::BasicBlock::Create(context_,"construction.ok",f);
        auto* bad=llvm::BasicBlock::Create(context_,"construction.err",f);
        auto* join=llvm::BasicBlock::Create(context_,"construction.join",f);
        b_.CreateCondBr(valid,good,bad);
        b_.SetInsertPoint(bad);
        Handles dropped;
        for (auto i:inst.transferred) handles(target.elements[i],args[i],dropped);
        if (!dropped.empty()) transfer({},dropped,site_ptr,location,return_type);
        bad=b_.GetInsertBlock();
        auto* err=result_error(result,b_.getInt32(target.is_distinct()?0:1));
        b_.CreateBr(join);
        b_.SetInsertPoint(good);
        Handles owned;
        auto next=inst.transferred.begin();
        for (std::size_t i=0;i<args.size();++i) {
            if (next!=inst.transferred.end() && *next==i) ++next;
            else handles(target.elements[i],args[i],owned);
        }
        if (!owned.empty()) transfer(owned,{},site_ptr,location,return_type);
        auto* ok=result_ok(result,candidate);
        auto* success=b_.GetInsertBlock();
        b_.CreateBr(join);
        b_.SetInsertPoint(join);
        auto* phi=b_.CreatePHI(ty(result),2);
        phi->addIncoming(ok,success);
        phi->addIncoming(err,bad);
        return phi;
    }
    llvm::Value* try_convert(const Instruction& inst,llvm::Value* arg,const Type& source,
                             llvm::Value* site_ptr,std::uint32_t location,const Type& return_type) {
        const auto& result=inst.result.type;
        const auto& target=result.type_arguments[0];
        const auto& base=target.is_distinct()?target.elements[0]:target;
        llvm::Value* fits=b_.getTrue();
        if (base.is_char()) {
            auto zero_bound=llvm::APInt(1,0);
            auto max_bound=llvm::APInt(22,0x10ffff);
            auto below=llvm::APInt(17,0xd7ff),above=llvm::APInt(17,0xe000);
            fits=b_.CreateAnd(b_.CreateAnd(bound_check(arg,source,zero_bound,true),bound_check(arg,source,max_bound,false)),
                b_.CreateOr(bound_check(arg,source,below,false),bound_check(arg,source,above,true)));
        } else if (!numeric::domain_included(source,base)) {
            auto low=base.is_signed()?llvm::APInt::getSignedMinValue(base.bits):llvm::APInt(base.bits,0);
            auto high=base.is_signed()?llvm::APInt::getSignedMaxValue(base.bits):llvm::APInt::getAllOnes(base.bits);
            fits=b_.CreateAnd(bound_check(arg,source,math_bound(low,base.is_signed()),true),
                              bound_check(arg,source,math_bound(high,base.is_signed()),false));
        }
        llvm::Value* allowed=b_.getTrue();
        if (target.range) {
            if (target.range->low) allowed=b_.CreateAnd(allowed,bound_check(arg,source,math_bound(*target.range->low,base.is_signed()),true));
            if (target.range->high) allowed=b_.CreateAnd(allowed,bound_check(arg,source,math_bound(*target.range->high,base.is_signed()),false));
        }
        auto* f=b_.GetInsertBlock()->getParent();
        auto* good=llvm::BasicBlock::Create(context_,"conversion.ok",f);
        auto* bad=llvm::BasicBlock::Create(context_,"conversion.err",f);
        auto* join=llvm::BasicBlock::Create(context_,"conversion.join",f);
        b_.CreateCondBr(b_.CreateAnd(fits,allowed),good,bad);
        b_.SetInsertPoint(bad);
        // Err contains a nullary ConversionError. No successful payload
        // handles are acquired, and inactive storage is canonical zero.
        auto* tag=b_.CreateSelect(fits,b_.getInt32(1),b_.getInt32(0));
        auto* err=result_error(result,tag);
        b_.CreateBr(join);
        b_.SetInsertPoint(good);
        llvm::Value* converted=nullptr;
        if (base.is_big_integer()) converted=big_convert(arg,source,site_ptr,location,return_type);
        else if (source.is_big_integer()) {
            runtime("syntrel_big_write_fixed",b_.getVoidTy(),{ptr(),i32(),ptr()},
                    {arg,b_.getInt32(base.bits),fixed_scratch_});
            auto* packed_type=llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(base)*8));
            auto* packed=byte_order(b_.CreateAlignedLoad(packed_type,fixed_scratch_,llvm::Align(1)),true);
            converted=b_.CreateTruncOrBitCast(packed,ty(base));
        } else converted=source.is_signed()?b_.CreateSExtOrTrunc(arg,ty(base)):b_.CreateZExtOrTrunc(arg,ty(base));
        if (target.is_distinct()) converted=b_.CreateInsertValue(zero(target),converted,{0});
        auto* ok=result_ok(result,converted);
        auto* success=b_.GetInsertBlock();
        b_.CreateBr(join);
        b_.SetInsertPoint(join);
        auto* phi=b_.CreatePHI(ty(result),2);
        phi->addIncoming(ok,success);
        phi->addIncoming(err,bad);
        return phi;
    }
    llvm::Value* count_value(llvm::Value* value,Type type,llvm::Value* error_site,std::uint32_t location,Type result) {
        if (type.is_big_integer()) {
            auto* sign=runtime("syntrel_big_negative",i32(),{ptr()},{value});
            guard(b_.CreateICmpEQ(sign,status(0)),error_site,location,SYNTREL_NEGATIVE_SHIFT,result);
            return runtime("syntrel_big_count",i64(),{ptr()},{value});
        }
        if (type.is_signed()) guard(b_.CreateNot(negative(value,type)),error_site,location,SYNTREL_NEGATIVE_SHIFT,result);
        auto* narrowed=b_.CreateZExtOrTrunc(value,i64());
        if (type.bits<=64) return narrowed;
        auto* max=llvm::ConstantInt::get(context_,llvm::APInt::getLowBitsSet(type.bits,64));
        return b_.CreateSelect(b_.CreateICmpUGT(value,max),
                               b_.getInt64(std::numeric_limits<uint64_t>::max()),narrowed);
    }
    std::int32_t bigint_opcode(Op op) {
        switch (op) {
        case Op::Add:return SYNTREL_BIG_ADD;
        case Op::Sub:return SYNTREL_BIG_SUB;
        case Op::Mul:return SYNTREL_BIG_MUL;
        case Op::FloorDiv:return SYNTREL_BIG_DIV;
        case Op::Mod:return SYNTREL_BIG_MOD;
        case Op::Neg:return SYNTREL_BIG_NEG;
        case Op::BitNot:return SYNTREL_BIG_NOT;
        case Op::BitAnd:return SYNTREL_BIG_AND;
        case Op::BitOr:return SYNTREL_BIG_OR;
        case Op::BitXor:return SYNTREL_BIG_XOR;
        default:codegen_error("unexpected arbitrary Int operation");
        }
    }
    llvm::Value* range_advance(const Instruction& inst,const std::vector<llvm::Value*>& args,
                               const std::unordered_map<Reg,Type>& types,llvm::Value* error_site,
                               std::uint32_t location,Type return_type) {
        const auto& t=inst.result.type;
        const auto& stride=types.at(inst.operands[2]);
        auto packed_type=[&](const Type& type) {
            return llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(type)*8));
        };
        auto pack=[&](llvm::Value* value,const Type& type) {
            auto* packed=packed_type(type);
            auto* slot=entry_alloca(packed,"range.operand");
            b_.CreateAlignedStore(byte_order(b_.CreateZExtOrTrunc(value,packed),true),slot,llvm::Align(1));
            return slot;
        };
        auto* count=args.size()==4?args[3]:b_.getInt64(1);
        if (t.is_big_integer()) {
            bool dynamic=stride.is_big_integer();
            auto* value=runtime("syntrel_big_range_advance_by",ptr(),{ptr(),ptr(),ptr(),ptr(),i32(),i32(),ptr(),i64()},
                {runtime_context_,args[0],args[1],dynamic?args[2]:null(),
                 b_.getInt32(dynamic?0:stride.bits),b_.getInt32(stride.is_signed()),
                 dynamic?null():pack(args[2],stride),count});
            return checked_big(value,error_site,location,return_type);
        }
        if (stride.is_big_integer()) {
            auto* output=entry_alloca(packed_type(t),"range.output");
            auto* code=runtime("syntrel_big_range_advance_fixed_by",i32(),{ptr(),i32(),i32(),ptr(),ptr(),ptr(),i64()},
                {args[2],b_.getInt32(t.bits),b_.getInt32(t.is_signed()),pack(args[0],t),pack(args[1],t),output,count});
            guard_code(b_.CreateICmpEQ(code,status(0)),error_site,location,code,return_type);
            return b_.CreateZExtOrTrunc(byte_order(b_.CreateAlignedLoad(packed_type(t),output,llvm::Align(1)),true),ty(t));
        }
        unsigned width=std::max(t.bits+static_cast<unsigned>(!t.is_signed()),
            stride.bits+static_cast<unsigned>(!stride.is_signed())+(args.size()==4?64:0))+1;
        auto* wide=llvm::IntegerType::get(context_,width);
        auto extend=[&](llvm::Value* value,const Type& type) {
            return type.is_signed()?b_.CreateSExt(value,wide):b_.CreateZExt(value,wide);
        };
        auto* current=extend(args[0],t);auto* stop=extend(args[1],t);auto* step=extend(args[2],stride);
        auto* zero=llvm::ConstantInt::get(wide,0);
        guard(b_.CreateICmpNE(step,zero),error_site,location,SYNTREL_RANGE_STEP,return_type);
        auto* descending=b_.CreateICmpSLT(step,zero);
        if (args.size()==4) step=b_.CreateMul(step,b_.CreateZExt(count,wide));
        auto* candidate=b_.CreateAdd(current,step);
        auto* finished=b_.CreateSelect(descending,
            b_.CreateOr(b_.CreateICmpSLE(current,stop),b_.CreateICmpSLE(candidate,stop)),
            b_.CreateOr(b_.CreateICmpSGE(current,stop),b_.CreateICmpSGE(candidate,stop)));
        return b_.CreateTrunc(b_.CreateSelect(finished,stop,candidate),ty(t));
    }
    llvm::Value* big_operation(const Instruction& inst,const std::vector<llvm::Value*>& args,
                               const std::unordered_map<Reg,Type>& types,llvm::Value* error_site,
                               std::uint32_t location,Type return_type,bool pair) {
        auto opcode=[&] {
            if (!pair) return bigint_opcode(inst.op);
            return static_cast<std::int32_t>(inst.op==Op::Mod?SYNTREL_BIG_MOD_PAIR:SYNTREL_BIG_DIV_PAIR);
        };
        if (inst.literal) {
            const auto& bits=inst.literal->bits;
            auto* limit=runtime("syntrel_big_context_bits",i32(),{ptr()},{runtime_context_});
            guard(b_.CreateICmpUGE(limit,b_.getInt32(bits.getBitWidth())),
                  error_site,location,SYNTREL_BIGINT_BITS,return_type);
            if (supports_integer_literal(inst.op)) {
                auto mag=bits.isNegative()?-bits:bits;
                auto width=mag.getActiveBits();
                std::vector<std::uint32_t> words;
                for (unsigned i=0;i<width;i+=32)
                    words.push_back(mag.extractBitsAsZExtValue(std::min(32u,width-i),i));
                llvm::Constant* data=null();
                if (!words.empty()) {
                    auto* init=llvm::ConstantDataArray::get(context_,words);
                    data=new llvm::GlobalVariable(module_,init->getType(),true,llvm::GlobalValue::PrivateLinkage,init,"arithmetic.magnitude");
                }
                bool negative=width && (bits.isNegative()!=(inst.op==Op::Sub));
                auto* value=(inst.op==Op::Add || inst.op==Op::Sub)?
                    runtime("syntrel_big_add_constant",ptr(),{ptr(),ptr(),i32(),i32(),ptr()},
                            {runtime_context_,args[0],b_.getInt32(negative),b_.getInt32(words.size()),data}):
                    runtime("syntrel_big_product_or_division_constant",ptr(),{ptr(),i32(),ptr(),i32(),i32(),i32(),ptr()},
                            {runtime_context_,b_.getInt32(opcode()),args[0],b_.getInt32(negative),
                             b_.getInt32(bits.getBitWidth()),b_.getInt32(words.size()),data});
                return checked_big(value,error_site,location,return_type);
            }
        }
        switch (inst.op) {
        case Op::Equal:case Op::NotEqual:case Op::Less:case Op::LessEqual:case Op::Greater:case Op::GreaterEqual: {
            auto* order=inst.literal?compare_big_constant(args[0],inst.literal->bits):
                runtime("syntrel_big_compare",i32(),{ptr(),ptr()},{args[0],args[1]});
            auto predicate=inst.op==Op::Equal?llvm::CmpInst::ICMP_EQ:
                inst.op==Op::NotEqual?llvm::CmpInst::ICMP_NE:inst.op==Op::Less?llvm::CmpInst::ICMP_SLT:
                inst.op==Op::LessEqual?llvm::CmpInst::ICMP_SLE:inst.op==Op::Greater?llvm::CmpInst::ICMP_SGT:llvm::CmpInst::ICMP_SGE;
            return b_.CreateICmp(predicate,order,b_.getInt32(0));
        }
        case Op::Shl:case Op::Shr: {
            auto* count=count_value(args[1],types.at(inst.operands[1]),error_site,location,return_type);
            auto* value=runtime("syntrel_big_shift",ptr(),{ptr(),i32(),ptr(),i64()},
                                {runtime_context_,b_.getInt32(inst.op==Op::Shl),args[0],count});
            return checked_big(value,error_site,location,return_type);
        }
        case Op::Neg:case Op::BitNot: {
            auto* value=runtime("syntrel_big_unary",ptr(),{ptr(),i32(),ptr()},
                                {runtime_context_,b_.getInt32(opcode()),args[0]});
            return checked_big(value,error_site,location,return_type);
        }
        default: {
            auto* value=runtime("syntrel_big_binary",ptr(),{ptr(),i32(),ptr(),ptr()},
                                {runtime_context_,b_.getInt32(opcode()),args[0],args[1]});
            return checked_big(value,error_site,location,return_type);
        }
        }
    }
    // Only instrument operations which themselves charge work. Calls are
    // attributed at their leaves. Worker contexts report one aggregate.
    detail::CostKind cost_kind(const Instruction& inst,const Type* source) {
        using K=detail::CostKind;
        const auto& type=inst.result.type;
        switch (inst.op) {
        case Op::Add: case Op::TextJoin: case Op::JoinList:
            if (type.is_blob()) return type.is_text()?K::Text:K::Bytes;
            if (!type.is_list()) return K::None;
            break;
        case Op::DecodeRange:return K::Text;
        case Op::ArrayToBytes: case Op::WriteBE: case Op::WriteLE:return K::Bytes;
        case Op::TrySlice: case Op::Slice:
            if (source->is_blob()) return source->is_text()?K::Text:K::Bytes;
            return K::Materialize;
        case Op::List: case Op::ProcessPipeline:return K::Materialize;
        case Op::Array: case Op::ArrayFill: case Op::ListToArray: case Op::BytesToArray:
            return type.indirect_array()?K::Materialize:K::None;
        case Op::Equal: case Op::NotEqual:return source->has_list_equality()?K::Compare:K::None;
        case Op::ListAppend:return inst.transferred.empty()?K::Materialize:K::Reuse;
        case Op::ReplaceIndex:if (!type.heap_sequence()) return K::None;break;
        case Op::ListAppendCow: case Op::ListInsert: case Op::ListRemove:break;
        default:return K::None;
        }
        // Ownership transfer alone cannot tell whether storage detached.
        return inst.transferred.empty()?K::Materialize:K::Update;
    }
    llvm::Value* slot_bytes(llvm::Value* list,bool used=false) {
        return runtime("syntrel_list_slot_bytes",i64(),{ptr(),i32()},{list,b_.getInt32(used)});
    }
    void emit_cost(detail::CostKind kind,Op op,uint32_t location,llvm::Value* before,llvm::Value* result,
                   llvm::Value* original,llvm::Value* shifted,
                   llvm::Value* capacity=nullptr,llvm::Value* occupied=nullptr,llvm::Value* detach_mode=nullptr,
                   llvm::Value* accumulator=nullptr) {
        using K=detail::CostKind;
        auto tag=[&](K k){return b_.getInt32(static_cast<uint32_t>(k));};
        llvm::Value* mode=tag(kind);
        if (kind==K::Update) {
            // Consuming runtime operations return the original list header
            // on reuse (even if slots grew), or a fresh header on detach.
            auto* inplace=shifted?b_.CreateSelect(shifted,tag(K::Shift),tag(K::Reuse)):
                                  tag(op==Op::ListRemove?K::Shift:K::Reuse);
            mode=b_.CreateSelect(b_.CreateICmpEQ(result,original),inplace,detach_mode);
        }
        auto record=[&](llvm::Value* payload) {
            auto* bytes=before?b_.CreateSub(runtime("syntrel_list_work",i64(),{ptr()},{list_context_}),before)
                              :blob_length(payload);
            std::string_view label=detail::list_operation(op);
            if (kind==K::Workers) label="task group";
            if (kind==K::Text || kind==K::Bytes) {
                bool text=kind==K::Text;
                label=op==Op::Add?(text?"Text concat":"Bytes concat"):
                    op==Op::DecodeRange?"Text decode":
                    op==Op::ArrayToBytes?"Bytes from array":
                    op==Op::WriteBE?"Bytes big endian":
                    op==Op::WriteLE?"Bytes little endian":
                    op==Op::Slice || op==Op::TrySlice?(text?"Text slice":"Bytes slice"):
                    (text?"Text join":"Bytes join");
            }
            llvm::Value* allocation=b_.getInt64(detail::BufferCosts::unmeasured);
            llvm::Value* copied=b_.getInt64(0);
            if (kind==K::Text || kind==K::Bytes) {
                allocation=runtime("syntrel_blob_capacity",i64(),{ptr()},{payload});
                copied=bytes;
                if (accumulator) {
                    auto* shared=runtime("syntrel_blob_shares_storage",i32(),{ptr(),ptr()},{accumulator,payload});
                    copied=b_.CreateSelect(b_.CreateIsNull(shared),bytes,b_.CreateSub(bytes,blob_length(accumulator)));
                } else if (op==Op::Slice || op==Op::TrySlice || op==Op::DecodeRange) {
                    auto* shared=runtime("syntrel_blob_shares_storage",i32(),{ptr(),ptr()},{original,payload});
                    copied=b_.CreateSelect(b_.CreateIsNull(shared),bytes,b_.getInt64(0));
                }
            } else if (before) switch (op) {
            case Op::List: case Op::Array: case Op::ArrayFill: case Op::BytesToArray:
                // Initialization writes new values, not old collection slots.
                allocation=slot_bytes(payload);
                break;
            case Op::Slice: case Op::TrySlice: case Op::ListToArray:
                // These builders allocate exactly the selected elements.
                allocation=copied=slot_bytes(payload);
                break;
            case Op::ListRemove: case Op::ReplaceIndex:
                // In-place removal may free the last buffer, never grows it.
                allocation=slot_bytes(payload);
                if (kind==K::Update)
                    allocation=b_.CreateSelect(b_.CreateICmpEQ(payload,original),b_.getInt64(0),allocation);
                copied=op==Op::ListRemove?allocation:occupied;
                break;
            case Op::ListAppend: case Op::ListAppendCow: case Op::ListInsert: case Op::Add:
                allocation=slot_bytes(payload);
                copied=occupied;
                // extend_consuming swaps buffers only on growth. A fresh
                // header always owns a new buffer, even for equal sizes.
                if (capacity) {
                    auto* unchanged=b_.CreateAnd(b_.CreateICmpEQ(payload,original),
                                                 b_.CreateICmpEQ(capacity,allocation));
                    allocation=b_.CreateSelect(unchanged,b_.getInt64(0),allocation);
                }
                break;
            default:break;
            }
            runtime("syntrel_profile_cost",b_.getVoidTy(),{i32(),ptr(),i32(),i64(),i64(),i64()},
                {site_number(location),b_.CreateGlobalString(llvm::StringRef(label),"cost.op"),mode,bytes,
                 allocation,copied});
        };
        if (op==Op::TrySlice || op==Op::DecodeRange) {
            // Err has no initialized list or blob to inspect.
            auto* fn=b_.GetInsertBlock()->getParent();
            auto* ok=llvm::BasicBlock::Create(context_,"cost.slice.ok",fn);
            auto* done=llvm::BasicBlock::Create(context_,"cost.slice.done",fn);
            b_.CreateCondBr(b_.CreateIsNull(b_.CreateExtractValue(result,{0})),ok,done);
            b_.SetInsertPoint(ok);
            record(b_.CreateExtractValue(result,{1,0}));
            b_.CreateBr(done);
            b_.SetInsertPoint(done);
        } else record(result);
    }
    void trace_caller(const Function& f,const Instruction& inst,llvm::Value* error_site,unsigned location,llvm::Value* synthetic) {
        if (detail::iteration_core(f)) return;
        failure_caller(error_site,location,&f,&inst);
        if (!process_limits_.trace_calls) return;
        auto* primary=b_.CreateSelect(synthetic,error_site,null());
        runtime("syntrel_trace_frame",b_.getVoidTy(),{ptr(),i32()},{primary,site_number(location)});
    }
    void function(const Function& f) {
        auto* native=target_function(f.name);
        auto arg=native->arg_begin();
        llvm::Value* steps=&*arg++;
        llvm::Value* error_site=&*arg++;
        llvm::Value* depth=&*arg++;
        slot_scratch_.clear();
        if (guarded_stack_) stack_floor_=&*arg++;
        if (partition_) invocation_=&*arg++;
        else {
            runtime_context_=entry_.bigint_runtime?&*arg++:nullptr;
            blob_context_=entry_.blob_runtime?&*arg++:nullptr;
            list_context_=entry_.list_runtime?&*arg++:nullptr;
            console_context_=entry_.io_runtime?&*arg++:nullptr;
            files_remaining_=entry_.files_runtime?&*arg++:nullptr;
            capture_remaining_=entry_.capture_runtime?&*arg++:nullptr;
        }
        llvm::Value* environment=&*arg++;
        Handles parameter_owned;
        std::map<Reg,Handles> parameter_registers;
        bool has_parameter_transfer=false,has_cow=false;
        std::unordered_set<Reg> input_regs;
        for (const auto& p:f.parameters) input_regs.insert(p.id);
        for (const auto& block:f.blocks) for (const auto& inst:block.instructions) {
            has_cow|=inst.op==Op::ListAppendCow ||
                (!inst.transferred.empty() && (inst.op==Op::Add || inst.op==Op::ReplaceIndex || inst.op==Op::ListInsert || inst.op==Op::ListRemove));
            for (auto position:inst.transferred)
                has_parameter_transfer|=input_regs.contains(inst.operands[position]);
        }
        verified_checks_=detail::verify_native_checks(f);
        // Carry provenance alongside lists through branches and loop backedges.
        // External inputs do not depend on host-specific reference counts.
        std::unordered_map<Reg,llvm::PHINode*> local_phis;
        std::unordered_map<Reg,llvm::Value*> local_results;
        auto local_list=[&](Reg r)->llvm::Value* {
            if (auto it=local_phis.find(r);it!=local_phis.end()) return it->second;
            if (auto it=local_results.find(r);it!=local_results.end()) return it->second;
            return b_.getInt32(0);
        };
        steps->setName("steps"); error_site->setName("error.site"); depth->setName("depth");
        std::unordered_map<Reg,llvm::Value*> regs;
        std::unordered_map<Reg,Type> types;
        for (std::size_t i=0;i<f.parameters.size();++i) {
            const auto& p=f.parameters[i];
            types.emplace(p.id,p.type);
            if (i<f.visible_parameter_count()) {
                auto* value=&*arg++;
                value->setName("r"+std::to_string(p.id));
                regs.emplace(p.id,value);
            }
        }
        const auto& reached=code_.blocks.at(f.name);
        std::vector<llvm::BasicBlock*> blocks(f.blocks.size(),nullptr);
        std::vector<std::vector<llvm::PHINode*>> phis(f.blocks.size());
        for (std::size_t n=0;n<f.blocks.size();++n) if (reached[n])
            blocks[n]=llvm::BasicBlock::Create(context_,"b"+std::to_string(n),native);
        for (std::size_t n=0;n<f.blocks.size();++n) if (reached[n]) {
            b_.SetInsertPoint(blocks[n]);
            for (auto p : f.blocks[n].parameters) {
                auto* phi=b_.CreatePHI(argument_type(p.type),0,"r"+std::to_string(p.id));
                phis[n].push_back(phi); regs.emplace(p.id,phi); types.emplace(p.id,p.type);
                if (has_cow && (p.type.is_list() || wraps_list(p.type))) local_phis.emplace(p.id,b_.CreatePHI(i32(),0,"list.local"));
            }
        }
        b_.SetInsertPoint(blocks[0]);
        setup_scratch(f,reached);
        // Task workers stay on one thread until they return. Cache only the
        // address. Each reachable block must still observe cancellation.
        auto* cancel_flag=code_.workers.contains(f.name)?
            runtime("syntrel_task_cancel_flag",ptr(),{},{}):nullptr;
        // The error slot is zero on successful calls. For direct calls into
        // core only, consume a caller site on entry and restore that invariant
        // before any further calls, including callbacks into user code.
        if (detail::iteration_core(f)) {
            iteration_caller_=b_.CreateAlignedLoad(i32(),error_site,llvm::Align(1));
            b_.CreateAlignedStore(b_.getInt32(0),error_site,llvm::Align(1));
        }
        if (body_unit_) {
            auto load=[&](RuntimeSlot slot) {
                return b_.CreateLoad(ptr(),b_.CreateStructGEP(context_type(),invocation_,slot));
            };
            if (entry_.bigint_runtime) runtime_context_=load(Big);
            if (entry_.blob_runtime) blob_context_=load(Blob);
            if (entry_.list_runtime) list_context_=load(List);
            if (entry_.io_runtime) console_context_=load(Console);
            if (entry_.files_runtime) files_remaining_=load(Files);
            if (entry_.capture_runtime) capture_remaining_=load(Capture);
            auto* base=new llvm::GlobalVariable(module_,i32(),true,llvm::GlobalValue::ExternalLinkage,nullptr,
                "lang.sites."+Partition::symbol(f.name));
            base->setVisibility(llvm::GlobalValue::HiddenVisibility);
            site_base_=b_.CreateLoad(i32(),base);
        }
        if (f.capture_count) {
            // Only ClosureCreate can target a capturing function. The
            // environment is immutable, pinned by the suspended caller,
            // and its typed slot has exactly the verified capture shape.
            auto* address=runtime("syntrel_shared_get",ptr(),{ptr()},{environment});
            auto* tuple=load_slot(f.capture_type(),address);
            for (unsigned i=0;i<f.capture_count;++i)
                regs.emplace(f.parameters[f.visible_parameter_count()+i].id,b_.CreateExtractValue(tuple,{i}));
        }
        for (std::size_t i=0;i<f.parameters.size();++i) if (!f.borrowed(i) && !f.entry_local(i)) {
            const auto& p=f.parameters[i];
            if (has_parameter_transfer || regs.at(p.id)->getType()->isAggregateType()) {
                Handles owned;handles(p.type,regs.at(p.id),owned);
                parameter_owned.append(owned);
                if (!owned.empty()) parameter_registers.emplace(p.id,std::move(owned));
            } else handles(p.type,regs.at(p.id),parameter_owned);
        }
        reservations_.clear();
        blob_reservations_.clear();
        if ((reserve_list_growth_ || reserve_blob_growth_) && f.blocks.size()>=3 && code_.module) {
            auto plan=detail::list_work_plan(*code_.module,f,{});
            if (reserve_blob_growth_) detail::blob_work_plan(*code_.module,f,plan,{},&blob_reservations_);
            if (reserve_list_growth_) for (const auto& [reg,loop]:plan.buffers) {
                auto capacity=detail::range_reservation(loop);
                if (capacity && capacity<=SYNTREL_LIST_RESERVE_BYTES/slot_stride(loop.appends.front()->result.type.elements.front()))
                    reservations_.emplace(reg,capacity);
            }
        }
        const bool explain_work=profile_costs_ || (failure_details_ && needs_list_notes(process_limits_));
        const auto owners=explain_work?detail::list_owners(*code_.module,f):detail::ListOwners{};
        if (failure_details_) index_origins_=detail::index_origins(f);
        for (std::size_t n=0;n<f.blocks.size();++n) if (reached[n]) {
            b_.SetInsertPoint(blocks[n]);
            const auto& block=f.blocks[n];
            if (cancel_flag) {
                auto* cancelled=b_.CreateAlignedLoad(i32(),cancel_flag,llvm::Align(4));
                cancelled->setAtomic(llvm::AtomicOrdering::Monotonic);
                cancelled->setVolatile(true); // Keep each cancellation point observable.
                guard(b_.CreateICmpEQ(cancelled,status(0)),error_site,0,SYNTREL_TASK_LIMIT,f.result);
            }
            auto release_it=block.releases.begin();
            bool has_transfers=!block.releases.empty() || std::any_of(block.instructions.begin(),block.instructions.end(),
                [](const Instruction& inst){return !inst.transferred.empty();});
            Handles block_owned;
            std::map<Reg,Handles> block_registers;
            std::unordered_set<Reg> moved_inputs;
            auto own=[&](Reg reg,const Type& t,llvm::Value* value) {
                if (!has_transfers && !value->getType()->isAggregateType()) {handles(t,value,block_owned);return;}
                Handles owned;handles(t,value,owned);
                if (!owned.empty()) block_registers.emplace(reg,std::move(owned));
            };
            if (n==0) for (std::size_t i=0;i<f.parameters.size();++i) if (f.entry_local(i)) {
                const auto& p=f.parameters[i];
                own(p.id,p.type,regs.at(p.id));
            }
            for (const auto& p:block.parameters) own(p.id,p.type,regs.at(p.id));
            bool finish_division=false;
            const Instruction* projected=nullptr;
            llvm::Value* checked_slot=nullptr;
            std::size_t paid_until=0;
            llvm::SmallDenseMap<Reg,uint32_t,8> calculations;
            // The lookahead needs operand types before emitting their definitions.
            for (const auto& inst:block.instructions) types.emplace(inst.result.id,inst.result.type);
            for (std::size_t pos=0;pos<block.instructions.size();++pos) {
                const auto& inst=block.instructions[pos];
                auto info=instruction_site(code_,f,n,pos,profile_costs_,explain_work || packed_jit_,owners,
                                           [&](Reg r){return types.at(r).is_text();});
                auto location=site(inst.span,f.name,std::move(info.arithmetic),std::move(info.diagnostic));
                entry_.sites.back().list_notes=std::move(info.list_notes);
                entry_.sites.back().nonlocal_count=info.nonlocal_count;
                // Keep parameter order adjacent to the call for failure_caller
                // and replay_sites. Calls end any prepaid run of steps.
                index_parameter_=index_calculation_=0;
                if (failure_details_) {
                    if (auto input=detail::index_operand(inst)) {
                        auto source=detail::index_source(index_origins_,*input);
                        index_parameter_=source.parameter;
                        // Block order need not match dominance order. Emit
                        // cross-block positions locally as in replay_sites.
                        if (auto* calc=source.calculation)
                            index_calculation_=calc->result.id==*input?calculations.lookup(*input):
                                                site(calc->span,f.name);
                    }
                    if (detail::index_calculation(inst)) calculations[inst.result.id]=location;
                }
                if ((failure_details_ || (profile_costs_ && inst.multiple_lists)) && !inst.argument_sites.empty()) {
                    for (std::size_t i=0;i<inst.argument_sites.size();++i) {
                        site(inst.argument_sites[i],f.name);
                        argument_hint(entry_.sites.back(),index_origins_,inst,i);
                    }
                    if (compact_sites()) argument_counts_[location]=inst.argument_sites.size();
                }
                if (release_it!=block.releases.end() && release_it->first==pos) {
                    Handles dropped;
                    do {
                        auto owner=block_registers.extract(release_it->second);
                        if (!owner.empty()) dropped.append(owner.mapped());
                        ++release_it;
                    } while (release_it!=block.releases.end() && release_it->first==pos);
                    if (!dropped.empty()) transfer({},dropped,error_site,location,f.result);
                }
                if (pos>=paid_until) {
                    paid_until=pos+1;
                    // A release can fail before the charge at its position.
                    // The last step may itself fail or have effects: it will
                    // run only after its own budget check, as before.
                    const auto stop=release_it==block.releases.end()?block.instructions.size()+1:release_it->first;
                    while (paid_until<stop && plain_step(block.instructions[paid_until-1],types))
                        ++paid_until;
                    consume(steps,error_site,location,f.result,paid_until-pos);
                }
                std::vector<llvm::Value*> args;
                for (auto r : inst.operands) args.push_back(regs.at(r));
                auto cost=detail::CostKind::None;
                llvm::Value *before=nullptr,*previous_caller=nullptr,*shifted=nullptr;
                llvm::Value *capacity=nullptr,*occupied=nullptr,*detach_mode=nullptr;
                if (profile_costs_) {
                    cost=cost_kind(inst,inst.operands.empty()?nullptr:&types.at(inst.operands[0]));
                    if (cost!=detail::CostKind::None && cost!=detail::CostKind::Text && cost!=detail::CostKind::Bytes) {
                        if (list_context_) before=runtime("syntrel_list_work",i64(),{ptr()},{list_context_});
                        else cost=detail::CostKind::None;
                    }
                    if (cost==detail::CostKind::Update) {
                        // The old handle may no longer exist after a detach.
                        detach_mode=runtime("syntrel_list_detach_mode",i32(),{ptr(),i32()},
                                            {args[0],local_list(inst.operands[0])});
                    }
                    if (before && inst.op==Op::ReplaceIndex) {
                        // A detached update copies every slot except the replacement.
                        auto stride=slot_stride(inst.result.type.sequence_element());
                        occupied=b_.CreateSub(slot_bytes(args[0],true),b_.getInt64(stride));
                    }
                    if (before && (inst.op==Op::ListAppend || inst.op==Op::ListAppendCow ||
                                   inst.op==Op::ListInsert || inst.op==Op::Add)) {
                        // Read both sizes before ownership can be consumed.
                        occupied=slot_bytes(args[0],true);
                        if (!inst.transferred.empty()) capacity=slot_bytes(args[0]);
                    }
                    if (is_call(inst.op)) {
                        bool library=inst.span.file.starts_with("<std.") || inst.span.file==detail::iteration_file;
                        previous_caller=runtime("syntrel_profile_push",i64(),{i32()},
                                                {library?b_.getInt32(0):site_number(location)});
                    }
                }
                llvm::Value* value=nullptr;
                if (inst.op==Op::Constant)
                    value=literal(*inst.literal,error_site,location,f.result);
                else if (atomic_arity(inst.op)) {
                    // ELF common storage coalesces independently emitted roots.
                    // The index is an i6, zero-extended before address arithmetic.
                    std::string_view bank_name;
                    const auto& target=types.at(inst.operands.at(0));
                    const bool lock=atomic_lock_cell(target);
                    std::string symbol=lock?"__syntrel_atomic_lock_v1":"__syntrel_atomic_words_v1";
                    auto* slot=args.at(0);
                    if (target.kind==TypeKind::Struct) {
                        // Encode the complete nominal identity, without a
                        // hash, source path or compilation-order dependency.
                        constexpr char digits[]="0123456789abcdef";
                        symbol+="_";
                        bank_name=target.type_arguments.at(0).nominal;
                        for (unsigned char c:bank_name) {
                            symbol+=digits[c>>4];
                            symbol+=digits[c&15];
                        }
                        slot=lock?b_.getIntN(6,0):b_.CreateExtractValue(slot,{0});
                    }
                    if (!lock && !atomic_sizes_) atomic_sizes_=atomic_extents(code_);
                    const unsigned extent=lock?1u:atomic_sizes_->at(bank_name);
                    auto* words=llvm::ArrayType::get(i64(),extent);
                    auto* bank=module_.getNamedGlobal(symbol);
                    if (!bank) {
                        bank=new llvm::GlobalVariable(module_,words,false,llvm::GlobalValue::CommonLinkage,
                            llvm::ConstantAggregateZero::get(words),symbol);
                        bank->setAlignment(llvm::Align(64));
                        bank->setVisibility(llvm::GlobalValue::HiddenVisibility);
                    }
                    if (!lock && extent<64) {
                        guard(b_.CreateICmpULT(slot,b_.getIntN(6,extent)),error_site,location,
                              SYNTREL_BAD_ARGUMENT,f.result);
                        if (extent==1) slot=b_.getIntN(6,0);
                    }
                    auto* addr=b_.CreateInBoundsGEP(words,bank,{b_.getInt64(0),b_.CreateZExt(slot,i64())});
                    constexpr auto order=llvm::AtomicOrdering::SequentiallyConsistent;
                    const llvm::Align align(8);
                    if (inst.op==Op::AtomicLoad) {
                        auto* load=b_.CreateAlignedLoad(i64(),addr,align);
                        load->setAtomic(order);
                        value=load;
                    } else if (inst.op==Op::AtomicStore) {
                        b_.CreateAlignedStore(args.at(1),addr,align)->setAtomic(order);
                        value=zero(inst.result.type);
                    } else if (inst.op==Op::AtomicCas) {
                        auto* cas=b_.CreateAtomicCmpXchg(addr,args.at(1),args.at(2),align,order,order);
                        value=b_.CreateExtractValue(cas,{0});
                    } else {
                        const auto op=inst.op==Op::AtomicAdd?llvm::AtomicRMWInst::Add:llvm::AtomicRMWInst::Xchg;
                        value=b_.CreateAtomicRMW(op,addr,args.at(1),align,order);
                    }
                }
                else if (inst.op==Op::VirtProcessId || inst.op==Op::VirtUserRead) {
                    auto* syscall=llvm::InlineAsm::get(llvm::FunctionType::get(i64(),{i64()},false),
                        "ecall","={x10},{x17},~{memory}",true);
                    value=b_.CreateCall(syscall,{b_.getInt64(inst.op==Op::VirtProcessId?3:4)});
                }
                else if (inst.op==Op::VirtUserBatch) {
                    auto* read=llvm::InlineAsm::get(llvm::FunctionType::get(i64(),{i64(),i64()},false),
                        "ecall","={x10},{x10},{x17},~{memory}",true);
                    value=b_.CreateCall(read,{args.at(0),b_.getInt64(5)});
                }
                else if (inst.op==Op::VirtUserWrite) {
                    // Materialize the user's array in this guarded stack frame.
                    // The example kernel restores every GPR except a0.
                    auto* buffer=entry_alloca(args[0]->getType(),"user.write");
                    b_.CreateStore(args[0],buffer);
                    auto* count=b_.CreateSelect(b_.CreateICmpULE(args[1],b_.getInt64(64)),
                                               args[1],b_.getInt64(0));
                    auto* write=llvm::InlineAsm::get(llvm::FunctionType::get(i64(),{ptr(),i64(),i64()},false),
                        "ecall","={x10},{x10},{x11},{x17},~{memory}",true);
                    value=b_.CreateCall(write,{buffer,count,b_.getInt64(2)});
                }
                else if (const auto* reg=virt_register(inst.op)) {
                    llvm::Value* location_bits=b_.getInt64(reg->address);
                    const bool signal=inst.op==Op::VirtSignal;
                    const bool clear=inst.op==Op::VirtClearIpi;
                    if (inst.op==Op::VirtCompare || signal || clear) {
                        // A peer may only be signalled. Acknowledgement and
                        // timer programming always address the executing hart.
                        llvm::Value* hart=nullptr;
                        if (signal) hart=args.at(0);
                        else {
                            auto* read_hart=llvm::InlineAsm::get(llvm::FunctionType::get(i64(),false),
                                "csrr $0, mhartid","=r",true);
                            hart=b_.CreateCall(read_hart);
                        }
                        constexpr auto slots=(virt_register(Op::VirtTime)->address-
                                              virt_register(Op::VirtCompare)->address)/8;
                        guard(b_.CreateICmpULT(hart,b_.getInt64(slots)),error_site,location,
                              SYNTREL_BAD_ARGUMENT,f.result);
                        location_bits=b_.CreateAdd(location_bits,b_.CreateShl(hart,signal || clear?2:3));
                    }
                    auto* address=b_.CreateIntToPtr(location_bits,ptr());
                    const llvm::Align alignment(reg->bits/8);
                    auto* barrier=llvm::InlineAsm::get(llvm::FunctionType::get(b_.getVoidTy(),false),
                        "fence iorw, iorw","~{memory}",true);
                    b_.CreateCall(barrier);
                    if (reg->read) value=b_.CreateAlignedLoad(b_.getIntNTy(reg->bits),address,alignment,true);
                    else {
                        auto* payload=signal || clear?b_.getInt32(signal?1:0):args.at(0);
                        b_.CreateAlignedStore(payload,address,alignment,true);
                        value=zero(inst.result.type);
                    }
                    b_.CreateCall(barrier);
                }
                else if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
                    const auto& target=*code_.definitions.at(inst.callee);
                    value=b_.CreateInsertValue(zero(inst.result.type),target_function(inst.callee),{0});
                    // Concrete function sites are one-based. Zero requests
                    // a dynamic call site for a source-less core function.
                    auto* origin=detail::iteration_core(target)?b_.getInt32(0):site_number(callee_site(target));
                    value=b_.CreateInsertValue(value,origin,{1});
                    if (inst.op==Op::ClosureCreate) {
                        auto capture=target.capture_type();
                        llvm::Value* tuple=zero(capture);
                        for (unsigned i=0;i<args.size();++i) tuple=b_.CreateInsertValue(tuple,args[i],{i});
                        auto* box=checked_list(runtime("syntrel_shared_create",ptr(),{ptr(),ptr(),ptr()},
                            {list_context_,list_descriptor(capture),element_slot(capture,tuple)}),error_site,location,f.result);
                        value=b_.CreateInsertValue(value,box,{2});
                    }
                }
                else if (inst.op==Op::FunctionWiden) {
                    value=args[0];Handles copied;handles(inst.result.type,value,copied);
                    transfer(copied,{},error_site,location,f.result);
                }
                else if (inst.op==Op::RangeAdvance)
                    value=range_advance(inst,args,types,error_site,location,f.result);
                else if (inst.op==Op::SharedCreate) {
                    const auto& payload=inst.result.type.elements[0];
                    value=checked_list(runtime("syntrel_shared_create",ptr(),{ptr(),ptr(),ptr()},
                        {list_context_,list_descriptor(payload),element_slot(payload,args[0])}),error_site,location,f.result);
                } else if (inst.op==Op::SharedGet) {
                    auto* address=runtime("syntrel_shared_get",ptr(),{ptr()},{args[0]});
                    guard(b_.CreateIsNotNull(address),error_site,location,SYNTREL_INTERNAL,f.result);
                    value=load_slot(inst.result.type,address);
                    Handles copied;handles(inst.result.type,value,copied);
                    transfer(copied,{},error_site,location,f.result);
                }
                else if (inst.op==Op::TaskGroup)
                    value=task_group(inst,args,steps,depth,error_site,location,f.result);
                else if (is_stream(inst.op))
                    value=stream_operation(inst,args,error_site,location,f.result);
                else if (inst.op==Op::ReadGroup)
                    value=read_group(inst,args,error_site,location,f.result);
                else if (inst.op==Op::Child)
                    value=child_operation(inst,args,error_site,location,f.result);
                else if (inst.op==Op::ProcessPipeline)
                    value=process_pipeline(inst,args,error_site,location,f.result);
                else if (inst.op==Op::ArrayFill && inst.result.type.indirect_array())
                    value=heap_array(inst.result.type,element_slot(inst.result.type.elements[0],args[0]),true,error_site,location,f.result);
                else if (inst.op==Op::List || (inst.op==Op::Array && inst.result.type.indirect_array()))
                    value=list_construct(inst,args,types,error_site,location,f.result);
                else if ((inst.op==Op::Equal || inst.op==Op::NotEqual) && types.at(inst.operands[0]).has_list_equality()) {
                    const auto& t=types.at(inst.operands[0]);
                    compare_list_work(t,args[0],args[1],error_site,location,f.result);
                    value=equal(t,args[0],args[1]);
                    if (inst.op==Op::NotEqual) value=b_.CreateNot(value);
                }
                else if ((inst.op==Op::Slice || inst.op==Op::TrySlice) && types.at(inst.operands[0]).is_array())
                    value=list_operation(inst,args,types,error_site,location,f.result);
                else if (inst.op==Op::Add && !inst.transferred.empty()) {
                    value=checked_list(runtime("syntrel_list_concat_cow",ptr(),{ptr(),ptr(),ptr(),i32()},
                        {list_context_,args[0],args[1],local_list(inst.operands[0])}),error_site,location,f.result,inst.op);
                }
                else if (inst.op==Op::ReplaceIndex && !inst.transferred.empty()) {
                    auto* index=normalized_index(args[1],types.at(inst.operands[1]));
                    auto* slot=element_slot(inst.result.type.sequence_element(),args[2]);
                    value=runtime("syntrel_list_replace_cow",ptr(),{ptr(),ptr(),i64(),ptr(),i32()},
                        {list_context_,args[0],index,slot,local_list(inst.operands[0])});
                    guard_index(b_.CreateIsNotNull(value),error_site,location,f.result,args[1],
                        &types.at(inst.operands[1]),[&]{return list_length(args[0]);},false,inst.op);
                }
                else if (inst.op==Op::ListRemove) {
                    auto* index=normalized_index(args[1],types.at(inst.operands[1]));
                    auto* result=inst.transferred.empty()
                        ?runtime("syntrel_list_remove_at",ptr(),{ptr(),ptr(),i64()},{list_context_,args[0],index})
                        :runtime("syntrel_list_remove_at_cow",ptr(),{ptr(),ptr(),i64(),i32()},
                            {list_context_,args[0],index,local_list(inst.operands[0])});
                    value=result;
                    guard_index(b_.CreateIsNotNull(value),error_site,location,f.result,args[1],
                        &types.at(inst.operands[1]),[&]{return list_length(args[0]);},false,inst.op);
                }
                else if (inst.op==Op::ListInsert) {
                    auto* index=normalized_index(args[1],types.at(inst.operands[1]));
                    auto* slot=element_slot(inst.result.type.sequence_element(),args[2]);
                    if (cost==detail::CostKind::Update) shifted=b_.CreateICmpULT(index,list_length(args[0]));
                    auto* inserted=inst.transferred.empty()
                        ?runtime("syntrel_list_insert",ptr(),{ptr(),ptr(),i64(),ptr()},{list_context_,args[0],index,slot})
                        :runtime("syntrel_list_insert_cow",ptr(),{ptr(),ptr(),i64(),ptr(),i32()},
                            {list_context_,args[0],index,slot,local_list(inst.operands[0])});
                    value=inserted;
                    guard_index(b_.CreateIsNotNull(value),error_site,location,f.result,args[1],
                        &types.at(inst.operands[1]),[&]{return list_length(args[0]);},false,inst.op);
                }
                else if (inst.op==Op::ListAppendCow) {
                    auto* slot=element_slot(inst.result.type.sequence_element(),args[1]);
                    value=checked_list(runtime("syntrel_list_append_cow",ptr(),{ptr(),ptr(),ptr(),i32()},
                        {list_context_,args[0],slot,local_list(inst.operands[0])}),error_site,location,f.result,inst.op);
                }
                else if (!inst.operands.empty() && types.at(inst.operands[0]).heap_sequence() &&
                         (inst.op==Op::ListLength || inst.op==Op::ListToArray || inst.op==Op::Add || inst.op==Op::ListAppend ||
                          inst.op==Op::CheckIndex || inst.op==Op::ReplaceIndex || inst.op==Op::Index ||
                          inst.op==Op::GetIndex || inst.op==Op::Slice || inst.op==Op::TrySlice)) {
                    projected=pos+1<block.instructions.size() && can_project_slot(inst,block.instructions[pos+1])
                        ?&block.instructions[pos+1]:nullptr;
                    // CheckIndex immediately followed by Index on the same live
                    // list can share a bounds-checked address. Keep both step
                    // charges and defer the load/ownership transfer to Index.
                    const auto* next=pos+1<block.instructions.size()?&block.instructions[pos+1]:nullptr;
                    if (inst.op==Op::CheckIndex && next && next->op==Op::Index &&
                        next->operands[0]==inst.operands[0] && next->operands[1]==inst.result.id) {
                        auto& raw=types.at(inst.operands[1]);
                        value=normalized_index(args[1],raw);
                        checked_slot=list_address(args[0],value);
                        guard_index(b_.CreateIsNotNull(checked_slot),error_site,location,f.result,args[1],&raw,
                                    [&]{return list_length(args[0]);});
                    } else {
                        value=list_operation(inst,args,types,error_site,location,f.result,projected,checked_slot);
                        checked_slot=nullptr;
                    }
                }
                else if (inst.op==Op::TryConvert)
                    value=try_convert(inst,args[0],types.at(inst.operands[0]),error_site,location,f.result);
                else if (inst.op==Op::TryConstruct)
                    value=try_construct(inst,args,error_site,location,f.result);
                else if (inst.op==Op::SearchBound) {
                    auto* absolute=b_.CreateAdd(args[0],args[2]);
                    auto* valid=b_.CreateAnd(b_.CreateICmpULE(args[2],args[1]),b_.CreateICmpUGE(absolute,args[0]));
                    value=b_.CreateSelect(valid,absolute,b_.getInt64(UINT64_MAX));
                }
                else if (inst.op==Op::RelativeHit) {
                    auto* hit=b_.CreateExtractValue(args[0],{2,0});
                    auto* present=b_.CreateIsNotNull(b_.CreateExtractValue(args[0],{0}));
                    auto* relative=b_.CreateInsertValue(args[0],b_.CreateSub(hit,args[1]),{2,0});
                    value=b_.CreateSelect(b_.CreateAnd(present,b_.CreateICmpUGE(hit,args[1])),relative,zero(inst.result.type));
                }
                else if (inst.op==Op::ClampOffset)
                    value=b_.CreateSelect(b_.CreateICmpULT(args[0],args[1]),args[0],args[1]);
                else if (inst.op==Op::ViewIndex || inst.op==Op::CheckedViewIndex) {
                    auto* relative=normalized_index(args[2],types.at(inst.operands[2]));
                    auto* absolute=b_.CreateAdd(args[0],relative);
                    auto* valid=b_.CreateAnd(b_.CreateICmpULT(relative,args[1]),b_.CreateICmpUGE(absolute,args[0]));
                    if (inst.op==Op::CheckedViewIndex) {
                        guard_index(valid,error_site,location,f.result,args[2],
                            &types.at(inst.operands[2]),[&]{return args[1];});
                        value=absolute;
                    } else value=b_.CreateSelect(valid,absolute,b_.getInt64(UINT64_MAX));
                }
                else if (inst.op==Op::ReadLE || inst.op==Op::ReadBE)
                    value=read_number_bytes(inst.result.type,args[0],inst.op==Op::ReadLE,args.size()==2?args[1]:nullptr);
                else if (inst.op==Op::WriteLE || inst.op==Op::WriteBE) {
                    const auto& source=types.at(inst.operands[0]);
                    auto count=byte_count(source);
                    auto* packed=b_.CreateIntCast(args[0],b_.getIntNTy(count*8),source.is_signed());
                    auto* data=element_slot(Type::natural(count*8),byte_order(packed,inst.op==Op::WriteLE));
                    value=checked_blob(runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                        {blob_context_,data,b_.getInt64(count),b_.getInt32(0)}),error_site,location,f.result);
                }
                else if (inst.op==Op::BytesToArray) {
                    const auto& array=inst.result.type;
                    auto* size=blob_length(args[0]);
                    guard(b_.CreateICmpEQ(size,b_.getInt64(array.extent)),error_site,location,SYNTREL_INDEX,f.result);
                    auto* data=blob_data(args[0]);
                    value=array.indirect_array()?heap_array(array,data,false,error_site,location,f.result):
                          array.extent?load_slot(array,data):zero(array);
                }
                else if (inst.op==Op::ArrayToBytes) {
                    const auto& array=types.at(inst.operands[0]);
                    auto* extent=b_.getInt64(array.extent);
                    auto* count=args.size()==2?args[1]:extent;
                    if (args.size()==2)
                        guard(b_.CreateICmpULE(count,extent),error_site,location,SYNTREL_INDEX,f.result);
                    auto* data=array.indirect_array()?list_address(args[0],b_.getInt64(0)):element_slot(array,args[0]);
                    value=checked_blob(runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                        {blob_context_,data,count,b_.getInt32(0)}),error_site,location,f.result);
                }
                else if (inst.op==Op::ArrayLength)
                    value=b_.getInt64(types.at(inst.operands[0]).extent);
                else if (inst.op==Op::CheckIndex || inst.op==Op::ReplaceIndex)
                    value=array_write(inst,types.at(inst.operands[0]),types.at(inst.operands[1]),
                                      args,error_site,location,f.result);
                else if ((inst.op==Op::Index || inst.op==Op::GetIndex) && types.at(inst.operands[0]).is_array())
                    value=array_index(inst,types.at(inst.operands[0]),types.at(inst.operands[1]),
                                      args[0],args[1],error_site,location,f.result);
                else if (inst.op==Op::CodePoint)
                    value=b_.CreateZExt(args[0],i32());
                else if (inst.op==Op::FloatText) {
                    const auto width=types.at(inst.operands[0]).bits;
                    auto* size=runtime("syntrel_float_format",i32(),{i64(),i32(),ptr()},
                        {b_.CreateZExtOrTrunc(args[0],i64()),b_.getInt32(width),fixed_scratch_});
                    guard(b_.CreateICmpNE(size,b_.getInt32(0)),error_site,location,SYNTREL_INTERNAL,f.result);
                    value=checked_blob(runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                        {blob_context_,fixed_scratch_,b_.CreateZExt(size,i64()),b_.getInt32(1)}),error_site,location,f.result);
                }
                else if (inst.op==Op::ParseInt) {
                    const auto& result=inst.result.type;
                    const auto& target=result.type_arguments[0];
                    auto* code=runtime("syntrel_blob_parse_int",i32(),{ptr(),i32(),i32(),ptr()},
                        {args[0],b_.getInt32(target.bits),b_.getInt32(target.is_signed()),fixed_scratch_});
                    guard(b_.CreateICmpULE(code,b_.getInt32(2)),error_site,location,SYNTREL_BLOB_MEMORY,f.result);
                    auto* packed=llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(target)*8));
                    auto* bits=b_.CreateTruncOrBitCast(byte_order(b_.CreateAlignedLoad(packed,fixed_scratch_,llvm::Align(1)),true),ty(target));
                    auto* ok=b_.CreateICmpEQ(code,b_.getInt32(0));
                    auto* error=b_.CreateSelect(ok,b_.getInt32(0),b_.CreateSub(code,b_.getInt32(1)));
                    value=b_.CreateSelect(ok,result_ok(result,bits),result_error(result,error));
                }
                else if (inst.op==Op::ParseFloat) {
                    const auto& result=inst.result.type;
                    const auto& target=result.type_arguments[0];
                    auto* data=blob_data(args[0]);
                    auto* size=blob_length(args[0]);
                    b_.CreateStore(b_.getInt64(0),float_parse_bits_);
                    auto* code=runtime("syntrel_float_parse",i32(),{ptr(),i64(),i32(),ptr()},
                        {data,size,b_.getInt32(target.bits),float_parse_bits_});
                    guard(b_.CreateICmpULE(code,b_.getInt32(SYNTREL_FLOAT_TEXT_TOO_LONG)),
                          error_site,location,SYNTREL_INTERNAL,f.result);
                    auto* ok=b_.CreateICmpEQ(code,b_.getInt32(SYNTREL_FLOAT_TEXT_OK));
                    auto* bits=b_.CreateZExtOrTrunc(b_.CreateLoad(i64(),float_parse_bits_),ty(target));
                    auto* error=b_.CreateSelect(ok,b_.getInt32(0),b_.CreateSub(code,b_.getInt32(1)));
                    value=b_.CreateInsertValue(zero(result),b_.CreateZExt(b_.CreateNot(ok),i32()),{0});
                    value=b_.CreateInsertValue(value,bits,{1,0});
                    value=b_.CreateInsertValue(value,error,{2,0,0});
                }
                else if (inst.op==Op::IntegerText) {
                    const auto& from=types.at(inst.operands[0]);
                    llvm::Value* text;
                    if (from.is_big_integer()) {
                        auto create=module_.getOrInsertFunction("syntrel_blob_from_bytes",
                            llvm::FunctionType::get(ptr(),{ptr(),ptr(),i64(),i32()},false)).getCallee();
                        text=runtime("syntrel_big_to_decimal",ptr(),{ptr(),ptr(),ptr(),ptr()},
                            {args[0],blob_context_,create,decimal_status_});
                        auto* code=b_.CreateLoad(i32(),decimal_status_);
                        guard_code(b_.CreateICmpEQ(code,status(SYNTREL_OK)),error_site,location,code,f.result);
                    } else {
                        auto* packed_type=llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(from)*8));
                        auto* packed=b_.CreateZExtOrTrunc(args[0],packed_type);
                        b_.CreateAlignedStore(byte_order(packed,true),fixed_scratch_,llvm::Align(1));
                        text=runtime("syntrel_blob_from_integer",ptr(),{ptr(),ptr(),i32(),i32()},
                            {blob_context_,fixed_scratch_,b_.getInt32(from.bits),b_.getInt32(from.is_signed())});
                    }
                    value=checked_blob(text,error_site,location,f.result);
                }
                else if (inst.op==Op::VariantText) {
                    // Index immutable name data by the verified tag. Payloads never enter the formatter.
                    const auto& names=types.at(inst.operands[0]).fields;
                    auto* entry=llvm::StructType::get(context_,{ptr(),i64()});
                    std::vector<llvm::Constant*> entries;
                    for (const auto& name:names)
                        entries.push_back(llvm::ConstantStruct::get(entry,{b_.CreateGlobalString(name),b_.getInt64(name.size())}));
                    auto* array=llvm::ArrayType::get(entry,entries.size());
                    auto* table=new llvm::GlobalVariable(module_,array,true,llvm::GlobalValue::PrivateLinkage,
                        llvm::ConstantArray::get(array,entries),"variant.names");
                    auto* tag=b_.CreateExtractValue(args[0],{0});
                    auto* selected=b_.CreateLoad(entry,b_.CreateInBoundsGEP(array,table,{b_.getInt32(0),tag}));
                    value=checked_blob(runtime("syntrel_blob_from_bytes",ptr(),{ptr(),ptr(),i64(),i32()},
                        {blob_context_,b_.CreateExtractValue(selected,{0}),b_.CreateExtractValue(selected,{1}),b_.getInt32(1)}),
                        error_site,location,f.result);
                }
                else if (inst.op==Op::CharText) {
                    value=checked_blob(runtime("syntrel_blob_from_scalar",ptr(),{ptr(),i32()},
                        {blob_context_,b_.CreateZExt(args[0],i32())}),error_site,location,f.result);
                }
                else if (inst.op==Op::WrapDistinct || inst.op==Op::UnwrapDistinct) {
                    if (inst.op==Op::WrapDistinct) {
                        if (inst.result.type.range)
                            guard(range_valid(inst.result.type,args[0]),error_site,location,SYNTREL_CONSTRAINT,f.result);
                        value=b_.CreateInsertValue(zero(inst.result.type),args[0],{0});
                    } else value=b_.CreateExtractValue(args[0],{0});
                    if (inst.transferred.empty()) {
                        Handles copied;
                        handles(inst.result.type,value,copied);
                        transfer(copied,{},error_site,location,f.result);
                    }
                }
                else if (inst.op==Op::IsVariant)
                    value=b_.CreateICmpEQ(b_.CreateExtractValue(args[0],{0}),b_.getInt32(*inst.index));
                else if (inst.op==Op::Array || inst.op==Op::ArrayFill || inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::Project || inst.op==Op::ReplaceField
                         || inst.op==Op::SharedGet || inst.op==Op::MakeVariant || inst.op==Op::VariantProject) {
                    if (inst.op==Op::ArrayFill) {
                        value=zero(inst.result.type);
                        for (unsigned i=0;i<inst.result.type.extent;++i) value=b_.CreateInsertValue(value,args[0],{i});
                    } else if ((inst.op==Op::Array || inst.op==Op::Tuple || inst.op==Op::Product)) {
                        value=zero(inst.result.type);
                        for (unsigned i=0;i<args.size();++i) value=b_.CreateInsertValue(value,args[i],{i});
                    } else if (inst.op==Op::Project) value=b_.CreateExtractValue(args[0],{*inst.index});
                    else if (inst.op==Op::ReplaceField) value=b_.CreateInsertValue(args[0],args[1],{*inst.index});
                    else if (inst.op==Op::MakeVariant) {
                        auto tag=*inst.index;
                        llvm::Value* payload=zero(inst.result.type.elements[tag]);
                        for (unsigned i=0;i<args.size();++i) payload=b_.CreateInsertValue(payload,args[i],{i});
                        value=b_.CreateInsertValue(zero(inst.result.type),b_.getInt32(tag),{0});
                        value=b_.CreateInsertValue(value,payload,{tag+1});
                    } else {
                        guard(b_.CreateICmpEQ(b_.CreateExtractValue(args[0],{0}),b_.getInt32(*inst.variant)),
                              error_site,location,SYNTREL_VARIANT,f.result);
                        value=b_.CreateExtractValue(args[0],{*inst.variant+1,*inst.index});
                    }
                    if ((inst.op==Op::Product || inst.op==Op::ReplaceField) && !inst.result.type.invariants.empty())
                        guard(invariant_valid(inst.result.type,value),error_site,location,SYNTREL_INVARIANT,f.result);
                    // A consumed projection transfers the selected field.
                    // Constructors retain only the fields that were copied.
                    if (inst.transferred.empty()) {
                        Handles copied;
                        handles(inst.result.type,value,copied);
                        transfer(copied,{},error_site,location,f.result);
                    } else if (inst.op==Op::ReplaceField) {
                        const auto& fields=inst.result.type.elements;
                        const auto field=*inst.index;
                        Handles copied,dropped;
                        if (inst.transferred.front()==0) {
                            handles(fields[field],b_.CreateExtractValue(args[0],{field}),dropped);
                        } else {
                            for (unsigned i=0;i<fields.size();++i)
                                if (i!=field && owned_leaves(fields[i]))
                                    handles(fields[i],b_.CreateExtractValue(args[0],{i}),copied);
                        }
                        if (inst.transferred.back()!=1) handles(fields[field],args[1],copied);
                        transfer(copied,dropped,error_site,location,f.result);
                    } else if (&inst==projected) {
                        // Only the selected leaf was pinned by project_slot.
                    } else if (inst.op==Op::Project || inst.op==Op::VariantProject) {
                        const auto& source=types.at(inst.operands[0]);
                        const auto& payload=inst.variant?source.elements[*inst.variant]:source;
                        // Release each sibling occurrence, even if it aliases
                        // the selected field. Only the active tag owns data.
                        Handles dropped;
                        for (unsigned i=0;i<payload.elements.size();++i) {
                            if (i==*inst.index || !owned_leaves(payload.elements[i])) continue;
                            auto* sibling=inst.variant?b_.CreateExtractValue(args[0],{*inst.variant+1,i}):
                                                       b_.CreateExtractValue(args[0],{i});
                            handles(payload.elements[i],sibling,dropped);
                        }
                        if (!dropped.empty()) transfer({},dropped,error_site,location,f.result);
                    } else if (inst.transferred.size()!=args.size()) {
                        Handles copied;
                        auto next=inst.transferred.begin();
                        for (std::size_t i=0;i<args.size();++i) {
                            if (next!=inst.transferred.end() && *next==i) ++next;
                            else handles(types.at(inst.operands[i]),args[i],copied);
                        }
                        transfer(copied,{},error_site,location,f.result);
                    }
                }
                else if (inst.op==Op::ConvertExact && inst.result.type.is_float()) {
                    const auto& from=types.at(inst.operands[0]);
                    auto* target=float_type(inst.result.type);
                    if (from==inst.result.type) value=args[0];
                    else if (from.is_float())
                        value=float_bits(inst.result.type,b_.CreateFPExt(b_.CreateBitCast(args[0],float_type(from)),target));
                    else value=float_bits(inst.result.type,from.is_signed()?b_.CreateSIToFP(args[0],target):b_.CreateUIToFP(args[0],target));
                }
                else if (inst.op==Op::ConvertExact && inst.result.type.is_big_integer())
                    value=big_convert(args[0],types.at(inst.operands[0]),error_site,location,f.result);
                else if (inst.op!=Op::Call && !inst.operands.empty() && types.at(inst.operands[0]).is_blob())
                    value=blob_operation(inst,args,types,error_site,location,f.result);
                else if (inst.op!=Op::Call && !inst.operands.empty() && types.at(inst.operands[0]).is_big_integer()) {
                    if (finish_division) {
                        auto* second=runtime("syntrel_big_division_finish",ptr(),{ptr()},{runtime_context_});
                        value=checked_big(second,error_site,location,f.result);
                        finish_division=false;
                    } else {
                        if ((inst.op==Op::FloorDiv || inst.op==Op::Mod) && pos+1<block.instructions.size()) {
                            const auto& next=block.instructions[pos+1];
                            finish_division=next.op==(inst.op==Op::Mod?Op::FloorDiv:Op::Mod) &&
                                inst.operands==next.operands && inst.literal==next.literal;
                        }
                        value=big_operation(inst,args,types,error_site,location,f.result,finish_division);
                    }
                }
                else switch (inst.op) {
                case Op::Constant: value=llvm::ConstantInt::get(context_,inst.literal->bits); break;
                case Op::Require: case Op::Ensure: case Op::Assert:
                    guard(args[0],error_site,location,inst.op==Op::Require?SYNTREL_PRECONDITION:
                        inst.op==Op::Ensure?SYNTREL_POSTCONDITION:SYNTREL_ASSERTION,f.result);
                    value=zero(Type::unit());
                    break;
                case Op::Not: case Op::BitNot: value=b_.CreateNot(args[0]); break;
                case Op::Equal: value=equal(types.at(inst.operands[0]),args[0],args[1]); break;
                case Op::NotEqual: value=b_.CreateNot(equal(types.at(inst.operands[0]),args[0],args[1])); break;
                case Op::Less: case Op::LessEqual: case Op::Greater: case Op::GreaterEqual: {
                    const auto& type=types.at(inst.operands[0]);
                    if (type.is_float()) {
                        auto predicate=inst.op==Op::Less?llvm::CmpInst::FCMP_OLT:inst.op==Op::LessEqual?llvm::CmpInst::FCMP_OLE:
                            inst.op==Op::Greater?llvm::CmpInst::FCMP_OGT:llvm::CmpInst::FCMP_OGE;
                        value=float_comparison(type,predicate,args[0],args[1]);
                        break;
                    }
                    bool sign=type.is_signed();
                    auto predicate=inst.op==Op::Less?(sign?llvm::CmpInst::ICMP_SLT:llvm::CmpInst::ICMP_ULT)
                        :inst.op==Op::LessEqual?(sign?llvm::CmpInst::ICMP_SLE:llvm::CmpInst::ICMP_ULE)
                        :inst.op==Op::Greater?(sign?llvm::CmpInst::ICMP_SGT:llvm::CmpInst::ICMP_UGT)
                        :(sign?llvm::CmpInst::ICMP_SGE:llvm::CmpInst::ICMP_UGE);
                    value=b_.CreateICmp(predicate,args[0],args[1]);
                    break;
                }
                case Op::FloatPower: {
                    auto* bits=runtime("syntrel_float_pow",i64(),{i64(),i64(),i32()},
                        {b_.CreateZExtOrTrunc(args[0],i64()),b_.CreateZExtOrTrunc(args[1],i64()),
                         b_.getInt32(inst.result.type.bits)});
                    value=b_.CreateZExtOrTrunc(bits,args[0]->getType());
                    break;
                }
                case Op::Add: case Op::Sub: case Op::Mul: case Op::FloatDiv:
                    if (inst.result.type.is_float()) {
                        auto* fp=float_type(inst.result.type);
                        auto* a=b_.CreateBitCast(args[0],fp);
                        auto* b=b_.CreateBitCast(args[1],fp);
                        auto op=inst.op==Op::Add?llvm::Instruction::FAdd:inst.op==Op::Sub?llvm::Instruction::FSub:
                            inst.op==Op::Mul?llvm::Instruction::FMul:llvm::Instruction::FDiv;
                        value=float_bits(inst.result.type,b_.CreateBinOp(op,a,b));
                    } else if ((inst.op==Op::Add || inst.op==Op::Sub || inst.op==Op::Mul) && verified_checks_.contains(inst.result.id)) {
                        ++removed_arithmetic_;
                        value=inst.op==Op::Add?b_.CreateAdd(args[0],args[1]):
                              inst.op==Op::Sub?b_.CreateSub(args[0],args[1]):b_.CreateMul(args[0],args[1]);
                    } else value=arithmetic(inst.op,inst.result.type,args[0],args[1],error_site,location,f.result);
                    break;
                case Op::Neg:
                    if (inst.result.type.is_float())
                        value=float_bits(inst.result.type,b_.CreateFNeg(b_.CreateBitCast(args[0],float_type(inst.result.type))));
                    else if (verified_checks_.contains(inst.result.id)) {
                        ++removed_arithmetic_;
                        value=b_.CreateNeg(args[0]);
                    } else value=arithmetic(Op::Sub,inst.result.type,zero(inst.result.type),args[0],error_site,location,f.result);
                    break;
                case Op::FloorDiv: case Op::Mod:
                    value=division(inst.op,inst.result.type,args[0],args[1],error_site,location,f.result);
                    break;
                case Op::BitAnd: value=b_.CreateAnd(args[0],args[1]); break;
                case Op::BitOr: value=b_.CreateOr(args[0],args[1]); break;
                case Op::BitXor: value=b_.CreateXor(args[0],args[1]); break;
                case Op::Shl: case Op::Shr: {
                    auto count_type=types.at(inst.operands[1]);
                    auto* count=args[1];
                    if (count_type.is_big_integer()) {
                        count=count_value(count,count_type,error_site,location,f.result);
                        count_type=Type::natural(64);
                    }
                    if (verified_checks_.contains(inst.result.id)) {
                        ++removed_shifts_;
                        auto* amount=b_.CreateZExtOrTrunc(count,ty(inst.result.type));
                        value=inst.op==Op::Shl?b_.CreateShl(args[0],amount):
                              inst.result.type.is_signed()?b_.CreateAShr(args[0],amount):b_.CreateLShr(args[0],amount);
                    } else value=shift(inst.op,inst.result.type,args[0],count_type,count,error_site,location,f.result);
                    break;
                }
                case Op::ConvertExact:
                    value=types.at(inst.operands[0]).is_signed()?b_.CreateSExtOrTrunc(args[0],ty(inst.result.type))
                        :b_.CreateZExtOrTrunc(args[0],ty(inst.result.type));
                    break;
                case Op::CallIndirect: {
                    const auto& callable=types.at(inst.operands[0]);
                    guard(b_.CreateICmpUGT(depth,b_.getInt64(1)),error_site,location,SYNTREL_DEPTH_LIMIT,f.result);
                    if (guarded_stack_) guard(room_for_call(stack_floor_),error_site,location,SYNTREL_STACK_LIMIT,f.result);
                    auto* code_pointer=b_.CreateExtractValue(args[0],{0});
                    auto* callee_site=b_.CreateExtractValue(args[0],{1});
                    auto* inherited=b_.CreateSelect(b_.CreateIsNull(callee_site),failure_site(location),b_.getInt32(0));
                    std::vector<llvm::Value*> params={steps,error_site,b_.CreateSub(depth,b_.getInt64(1))};
                    forward_context(params);
                    params.push_back(b_.CreateExtractValue(args[0],{2}));
                    if (entry_.bigint_runtime || entry_.blob_runtime || entry_.list_runtime) {
                        Handles copied;
                        std::vector<bool> moved;
                        if (!inst.transferred.empty()) {
                            moved.resize(args.size());
                            for (auto position:inst.transferred) moved[position]=true;
                        }
                        for (std::size_t i=0;i<callable.parameter_count();++i) {
                            if (!moved.empty() && moved[i+1]) continue;
                            auto mode=callable.parameter_mode(i);
                            if (mode!=ParameterMode::Borrow && (mode!=ParameterMode::Inout || owned_inout(mode,callable.elements[i])))
                                handles(callable.elements[i],args[i+1],copied);
                        }
                        if (!copied.empty()) transfer_dynamic(copied,{},error_site,b_.CreateOr(callee_site,inherited),f.result);
                    }
                    params.insert(params.end(),args.begin()+1,args.end());
                    std::vector<llvm::Type*> param_types;
                    for (auto* arg:params) param_types.push_back(arg->getType());
                    auto* signature=llvm::FunctionType::get(result_type(inst.result.type),param_types,false);
                    b_.CreateAlignedStore(inherited,error_site,llvm::Align(1));
                    auto* returned=b_.CreateCall(signature,code_pointer,params);
                    if (bare_stack_ && returned->isIndirectCall()) callback_sites_.emplace_back(&inst,returned);
                    auto* code=b_.CreateExtractValue(returned,{0});
                    auto* ok=llvm::BasicBlock::Create(context_,"indirect.ok",native);
                    auto* failed=llvm::BasicBlock::Create(context_,"indirect.failed",native);
                    b_.CreateCondBr(b_.CreateICmpEQ(code,status(SYNTREL_OK)),ok,failed);
                    b_.SetInsertPoint(failed);
                    trace_caller(f,inst,error_site,location,b_.CreateIsNull(callee_site));
                    b_.CreateRet(outcome(f.result,code,zero(f.result)));
                    b_.SetInsertPoint(ok);value=b_.CreateExtractValue(returned,{1});
                    break;
                }
                case Op::Call: {
                    guard(b_.CreateICmpUGT(depth,b_.getInt64(1)),error_site,location,SYNTREL_DEPTH_LIMIT,f.result);
                    if (guarded_stack_) guard(room_for_call(stack_floor_),error_site,location,SYNTREL_STACK_LIMIT,f.result);
                    std::vector<llvm::Value*> params={steps,error_site,b_.CreateSub(depth,b_.getInt64(1))};
                    forward_context(params);
                    params.push_back(null());
                    if (entry_.bigint_runtime || entry_.blob_runtime || entry_.list_runtime) {
                        const auto& callee=*code_.definitions.at(inst.callee);
                        Handles copied;
                        std::vector<bool> moved;
                        if (!inst.transferred.empty()) {
                            moved.resize(callee.parameters.size());
                            for (auto position:inst.transferred) moved[position]=true;
                        }
                        for (std::size_t i=0;i<callee.parameters.size();++i)
                            if (!callee.borrowed(i) && (moved.empty() || !moved[i])) handles(callee.parameters[i].type,args[i],copied);
                        if (!copied.empty()) {
                            auto* origin=detail::iteration_core(callee)?failure_site(location):site_number(callee_site(callee));
                            transfer_dynamic(copied,{},error_site,origin,f.result);
                        }
                    }
                    params.insert(params.end(),args.begin(),args.end());
                    if (detail::iteration_core(*code_.definitions.at(inst.callee)))
                        b_.CreateAlignedStore(failure_site(location),error_site,llvm::Align(1));
                    auto* returned=b_.CreateCall(target_function(inst.callee),params);
                    auto* code=b_.CreateExtractValue(returned,{0});
                    auto* ok=llvm::BasicBlock::Create(context_,"call.ok",native);
                    auto* failed=llvm::BasicBlock::Create(context_,"call.failed",native);
                    b_.CreateCondBr(b_.CreateICmpEQ(code,status(SYNTREL_OK)),ok,failed);
                    b_.SetInsertPoint(failed);
                    trace_caller(f,inst,error_site,location,b_.getInt1(detail::iteration_core(*code_.definitions.at(inst.callee))));
                    b_.CreateRet(outcome(f.result,code,zero(f.result)));
                    b_.SetInsertPoint(ok);
                    value=b_.CreateExtractValue(returned,{1});
                    break;
                }
                default: codegen_error("operation not implemented by native backend");
                }
                if (previous_caller) runtime("syntrel_profile_pop",b_.getVoidTy(),{i64()},{previous_caller});
                if (cost!=detail::CostKind::None) {
                    llvm::Value* accumulator=nullptr;
                    if (auto it=blob_reservations_.find(inst.result.id);it!=blob_reservations_.end())
                        accumulator=args[it->second.prepend?1:0];
                    emit_cost(cost,inst.op,location,before,value,args.empty()?nullptr:args[0],shifted,capacity,occupied,detach_mode,accumulator);
                }
                if (has_cow && creates_local_list(inst.op) && inst.result.type.is_list())
                    local_results.emplace(inst.result.id,b_.getInt32(1));
                else if (has_cow && forwards_local_list(inst.op,inst.result.type))
                    local_results.emplace(inst.result.id,local_list(inst.operands[0]));
                // Each moved occurrence now belongs to the result or callee.
                for (auto i:inst.transferred) {
                    auto reg=inst.operands[i];
                    if (parameter_registers.contains(reg)) moved_inputs.insert(reg);
                    else block_registers.erase(reg);
                }
                regs.emplace(inst.result.id,value);
                own(inst.result.id,inst.result.type,value);
            }
            for (const auto& [_,owned]:block_registers) block_owned.append(owned);
            // Reuse the projections that dominate this exit. Re-extracting
            // an aggregate creates distinct SSA values for the same leaves.
            auto acquire_reg=[&](Reg reg,Handles& acquired) {
                if (auto it=block_registers.find(reg);it!=block_registers.end())
                    acquired.append(it->second);
                else if (auto param=parameter_registers.find(reg);param!=parameter_registers.end())
                    acquired.append(param->second);
                else handles(types.at(reg),regs.at(reg),acquired);
            };
            const auto& exit=block.exit;
            auto location=site(exit.span,f.name);
            if (paid_until<=block.instructions.size()) consume(steps,error_site,location,f.result);
            if (exit.kind==ExitKind::MatchFailure) {
                b_.CreateAlignedStore(site_number(location),error_site,llvm::Align(1));
                b_.CreateRet(outcome(f.result,status(SYNTREL_MATCH_FAILURE),zero(f.result)));
            } else if (exit.kind==ExitKind::Return) {
                auto* returned=regs.at(*exit.value);
                Handles acquired;
                acquire_reg(*exit.value,acquired);
                if (moved_inputs.empty()) block_owned.append(parameter_owned);
                else for (const auto& [reg,owned]:parameter_registers)
                    if (!moved_inputs.contains(reg)) block_owned.append(owned);
                transfer_exit(acquired,block_owned,error_site,location,f.result);
                b_.CreateRet(outcome(f.result,status(SYNTREL_OK),returned));
            } else {
                // Distinguish parallel CFG edges, including two edges from
                // one branch to the same target with different arguments.
                auto* predecessor=b_.GetInsertBlock();
                std::vector<llvm::BasicBlock*> bridges;
                for (const auto& edge : exit.edges) {
                    auto* bridge=llvm::BasicBlock::Create(context_,"edge",native);
                    bridges.push_back(bridge);
                    b_.SetInsertPoint(bridge);
                    Handles acquired;
                    for (auto reg:edge.arguments) acquire_reg(reg,acquired);
                    transfer_exit(acquired,block_owned,error_site,location,f.result);
                    auto* incoming=b_.GetInsertBlock();
                    for (std::size_t i=0;i<edge.arguments.size();++i) {
                        auto r=edge.arguments[i];
                        phis[edge.target][i]->addIncoming(regs.at(r),incoming);
                        if (auto it=local_phis.find(f.blocks[edge.target].parameters[i].id);it!=local_phis.end())
                            it->second->addIncoming(local_list(r),incoming);
                    }
                    b_.CreateBr(blocks[edge.target]);
                }
                b_.SetInsertPoint(predecessor);
                if (exit.kind==ExitKind::Jump) b_.CreateBr(bridges[0]);
                else b_.CreateCondBr(regs.at(*exit.value),bridges[0],bridges[1]);
            }
        }
        iteration_caller_=nullptr;
    }
    void wrapper_guard(llvm::Value* condition, std::int32_t failure) {
        auto* wrapper=b_.GetInsertBlock()->getParent();
        auto* ok=llvm::BasicBlock::Create(context_,"entry.ok",wrapper);
        auto* failed=llvm::BasicBlock::Create(context_,"entry.failed",wrapper);
        b_.CreateCondBr(condition,ok,failed);
        b_.SetInsertPoint(failed);
        b_.CreateRet(status(failure));
        b_.SetInsertPoint(ok);
    }
    void measure_one(std::string_view symbol,llvm::Value* ctx,llvm::Value* out) {
        if (!ctx || !out) return;
        auto* f=b_.GetInsertBlock()->getParent();
        auto* measure=llvm::BasicBlock::Create(context_,"entry.measure",f);
        auto* finish=llvm::BasicBlock::Create(context_,"entry.clean",f);
        b_.CreateCondBr(b_.CreateIsNotNull(out),measure,finish);
        b_.SetInsertPoint(measure);
        auto* bytes=runtime(symbol,i64(),{ptr()},{ctx});
        b_.CreateAlignedStore(bytes,out,llvm::Align(1));b_.CreateBr(finish);
        b_.SetInsertPoint(finish);
    }
    void clean_one(std::string_view peak_symbol,std::string_view destroy_symbol,llvm::Value* ctx,llvm::Value* peak) {
        if (!ctx) return;
        measure_one(peak_symbol,ctx,peak);
        runtime(destroy_symbol,b_.getVoidTy(),{ptr()},{ctx});
    }
    void clean_context(llvm::Value* ctx,llvm::Value* peak) {
        measure_one("syntrel_list_work",list_context_,wrapper_list_work_);
        clean_one("syntrel_list_peak","syntrel_list_context_destroy",list_context_,wrapper_list_peak_);
        clean_one("syntrel_big_peak","syntrel_big_context_destroy",ctx,peak);
        clean_one("syntrel_blob_peak","syntrel_blob_context_destroy",blob_context_,wrapper_blob_peak_);
    }
    void big_wrapper_guard(llvm::Value* condition,llvm::Value* failure,llvm::Value* ctx,llvm::Value* peak,
                           llvm::Value* record=nullptr,llvm::Value* public_site=nullptr) {
        auto* f=b_.GetInsertBlock()->getParent();
        auto* ok=llvm::BasicBlock::Create(context_,"entry.ok",f);
        auto* failed=llvm::BasicBlock::Create(context_,"entry.failed",f);
        b_.CreateCondBr(condition,ok,failed);
        b_.SetInsertPoint(failed);
        if (record) {
            b_.CreateAlignedStore(b_.CreateLoad(i32(),record),public_site,llvm::Align(1));
            auto* flags=b_.CreateLoad(i32(),failure_field(record,1));
            auto* publish=llvm::BasicBlock::Create(context_,"index.publish",f);
            auto* done=llvm::BasicBlock::Create(context_,"index.done",f);
            b_.CreateCondBr(b_.CreateIsNotNull(flags),publish,done);
            b_.SetInsertPoint(publish);
            auto word=[&](unsigned i){return b_.CreateLoad(i64(),failure_field(record,i));};
            runtime("syntrel_process_failure_v2",b_.getVoidTy(),{ptr(),i64(),i64(),i64(),i32(),i32()},
                    {public_site,word(2),word(3),word(4),flags,b_.CreateLoad(i32(),failure_field(record,6))});
            b_.CreateBr(done);
            b_.SetInsertPoint(done);
        }
        clean_context(ctx,peak);
        b_.CreateRet(failure);
        b_.SetInsertPoint(ok);
    }
    template<class Emit>
    llvm::Value* select_variant(llvm::Value* tag,std::size_t count,llvm::Type* result,const Emit& emit) {
        auto* f=b_.GetInsertBlock()->getParent();
        auto* invalid=llvm::BasicBlock::Create(context_,"enum.invalid.tag",f);
        auto* merge=llvm::BasicBlock::Create(context_,"enum.merge",f);
        auto* dispatch=b_.CreateSwitch(tag,invalid,count);
        std::vector<std::pair<llvm::Value*,llvm::BasicBlock*>> values;
        for (unsigned i=0;i<count;++i) {
            auto* block=llvm::BasicBlock::Create(context_,"enum.variant",f);
            dispatch->addCase(b_.getInt32(i),block);
            b_.SetInsertPoint(block);
            auto* value=emit(i);
            values.emplace_back(value,b_.GetInsertBlock());
            b_.CreateBr(merge);
        }
        // Tags are validated on decode, and created only by verified
        // constructors. A defensive default never touches inactive fields.
        b_.SetInsertPoint(invalid); b_.CreateBr(merge);
        b_.SetInsertPoint(merge);
        auto* phi=b_.CreatePHI(result,count+1);
        phi->addIncoming(llvm::Constant::getNullValue(result),invalid);
        for (auto [value,block]:values) phi->addIncoming(value,block);
        return phi;
    }
    template<class Check>
    llvm::Value* decode(const Type& t,llvm::Value* args,llvm::Value* args_size,llvm::Value* offset,
                        const Check& check,bool prescanned=false) {
        if (decode_stack_) decode_stack_->check();
        if (t.heap_sequence()) {
            if (!prescanned) {
                auto* end=entry_alloca(i64(),"list.prescan.offset");
                b_.CreateStore(b_.CreateLoad(i64(),offset),end);
                auto* code=runtime("syntrel_list_prescan",i32(),{ptr(),ptr(),ptr(),i64(),ptr()},
                    {list_context_,wire_descriptor(t),args,args_size,end});
                check(b_.CreateICmpEQ(code,status(0)),code);
            }
            auto* count=t.is_array()?b_.getInt64(t.extent):decode(Type::natural(64),args,args_size,offset,check,true);
            auto* builder=runtime("syntrel_list_begin",ptr(),{ptr(),ptr(),i64(),ptr()},
                {list_context_,list_descriptor(t.elements[0]),count,null()});
            check(b_.CreateIsNotNull(builder),list_status());
            fold(count,b_.getFalse(),[&](llvm::Value*,llvm::Value* state) {
                auto* value=decode(t.elements[0],args,args_size,offset,check,true);
                auto* code=runtime("syntrel_list_put",i32(),{ptr(),ptr(),ptr()},
                    {list_context_,builder,element_slot(t.elements[0],value)});
                check(b_.CreateICmpEQ(code,status(0)),code);return state;
            });
            auto* value=runtime("syntrel_list_finish",ptr(),{ptr(),ptr()},{list_context_,builder});
            check(b_.CreateIsNotNull(value),list_status());
            return value;
        }
        if (t.is_sum()) {
            auto* tag=decode(Type::natural(32),args,args_size,offset,check,prescanned);
            check(b_.CreateICmpULT(tag,b_.getInt32(t.elements.size())),status(SYNTREL_BAD_ARGUMENT));
            return select_variant(tag,t.elements.size(),ty(t),[&](unsigned i)->llvm::Value* {
                llvm::Value* payload=zero(t.elements[i]);
                for (unsigned j=0;j<t.elements[i].elements.size();++j)
                    payload=b_.CreateInsertValue(payload,decode(t.elements[i].elements[j],args,args_size,offset,check,prescanned),{j});
                auto* aggregate=b_.CreateInsertValue(zero(t),tag,{0});
                return b_.CreateInsertValue(aggregate,payload,{i+1});
            });
        }
        if (t.is_storage_product() && t.storage_count()) {
            llvm::Value* value=zero(t);
            for (unsigned i=0;i<t.storage_count();++i)
                value=b_.CreateInsertValue(value,decode(t.storage_element(i),args,args_size,offset,check,prescanned),{i});
            if (t.is_distinct() && t.range)
                check(range_valid(t,b_.CreateExtractValue(value,{0})),status(SYNTREL_BAD_ARGUMENT));
            if (!t.invariants.empty()) check(invariant_valid(t,value),status(SYNTREL_BAD_ARGUMENT));
            return value;
        }
        if (t.is_blob()) {
            auto* value=runtime("syntrel_blob_decode",ptr(),{ptr(),ptr(),i64(),ptr(),i32()},
                                {blob_context_,args,args_size,offset,b_.getInt32(t.is_text())});
            check(b_.CreateIsNotNull(value),blob_status());
            return value;
        }
        if (t.is_big_integer()) {
            auto* value=runtime("syntrel_big_decode",ptr(),{ptr(),ptr(),i64(),ptr()},{runtime_context_,args,args_size,offset});
            check(b_.CreateIsNotNull(value),runtime_status(runtime_context_));
            return value;
        }
        auto count=byte_count(t);
        auto* at=b_.CreateAlignedLoad(i64(),offset,llvm::Align(8));
        check(b_.CreateICmpULE(at,args_size),status(SYNTREL_BAD_ARGUMENT));
        check(b_.CreateICmpUGE(b_.CreateSub(args_size,at),b_.getInt64(count)),status(SYNTREL_BAD_ARGUMENT));
        auto* packed_type=llvm::IntegerType::get(context_,static_cast<unsigned>(count*8));
        auto* address=b_.CreateGEP(b_.getInt8Ty(),args,at);
        auto* packed=byte_order(b_.CreateAlignedLoad(packed_type,address,llvm::Align(1)),true);
        if (t==Type::unit() || t.is_storage_product()) check(b_.CreateICmpEQ(packed,llvm::ConstantInt::get(packed_type,0)),status(SYNTREL_BAD_ARGUMENT));
        else if (width(t)!=count*8)
            check(b_.CreateICmpULE(packed,llvm::ConstantInt::get(packed_type,
                  llvm::APInt::getLowBitsSet(packed_type->getBitWidth(),width(t)))),status(SYNTREL_BAD_ARGUMENT));
        b_.CreateAlignedStore(b_.CreateAdd(at,b_.getInt64(count)),offset,llvm::Align(8));
        if (t.is_storage_product()) return zero(t);
        auto* value=b_.CreateZExtOrTrunc(packed,ty(t));
        if (t.is_char()) check(char_valid(value),status(SYNTREL_BAD_ARGUMENT));
        return value;
    }
    llvm::Value* encoded_size(const Type& t,llvm::Value* v) {
        if (t.is_shared() || t.is_callable()) return b_.getInt64(UINT64_MAX);
        if (!t.variable_encoding()) return b_.getInt64(byte_count(t));
        if (t.heap_sequence()) {
            auto* bytes=runtime("syntrel_list_encoded_size",i64(),{ptr()},{v});
            if (t.is_list()) return bytes;
            return b_.CreateSelect(b_.CreateICmpEQ(bytes,b_.getInt64(UINT64_MAX)),bytes,b_.CreateSub(bytes,b_.getInt64(8)));
        }
        if (t.is_big_integer()) return runtime("syntrel_big_encoded_size",i64(),{ptr()},{v});
        if (t.is_blob()) return runtime("syntrel_blob_encoded_size",i64(),{ptr()},{v});
        if (t.is_sum()) {
            auto* tag=b_.CreateExtractValue(v,{0});
            auto* payload=select_variant(tag,t.elements.size(),i64(),[&](unsigned i)->llvm::Value* {
                llvm::Value* total=b_.getInt64(0);
                for (unsigned j=0;j<t.elements[i].elements.size();++j)
                    total=sat_add(total,encoded_size(t.elements[i].elements[j],b_.CreateExtractValue(v,{i+1,j})));
                return total;
            });
            return sat_add(b_.getInt64(4),payload);
        }
        llvm::Value* total=b_.getInt64(0);
        for (unsigned i=0;i<t.storage_count();++i)
            total=sat_add(total,encoded_size(t.storage_element(i),b_.CreateExtractValue(v,{i})));
        return total;
    }
    // Caller preflights the complete result size before the first store.
    llvm::Value* encode(const Type& t,llvm::Value* value,llvm::Value* output,llvm::Value* offset,
                        llvm::Value* ctx,llvm::Value* peak) {
        if (t.heap_sequence()) {
            auto* count=list_length(value);
            auto* start=offset;
            if (t.is_list()) {
                b_.CreateAlignedStore(byte_order(count,true),b_.CreateGEP(b_.getInt8Ty(),output,offset),llvm::Align(1));
                start=b_.CreateAdd(offset,b_.getInt64(8));
            }
            return fold(count,start,[&](llvm::Value* index,llvm::Value* at) {
                return encode(t.elements[0],list_item(t.elements[0],value,index),output,at,ctx,peak);
            });
        }
        if (t.is_sum()) {
            auto* tag=b_.CreateExtractValue(value,{0});
            auto* start=encode(Type::natural(32),tag,output,offset,ctx,peak);
            return select_variant(tag,t.elements.size(),i64(),[&](unsigned i)->llvm::Value* {
                auto* at=start;
                for (unsigned j=0;j<t.elements[i].elements.size();++j)
                    at=encode(t.elements[i].elements[j],b_.CreateExtractValue(value,{i+1,j}),output,at,ctx,peak);
                return at;
            });
        }
        if (t.is_storage_product()) {
            if (!t.storage_count()) {
                auto* address=b_.CreateGEP(b_.getInt8Ty(),output,offset);
                b_.CreateAlignedStore(b_.getInt8(0),address,llvm::Align(1));
                return b_.CreateAdd(offset,b_.getInt64(1));
            }
            for (unsigned i=0;i<t.storage_count();++i)
                offset=encode(t.storage_element(i),b_.CreateExtractValue(value,{i}),output,offset,ctx,peak);
            return offset;
        }
        auto* address=b_.CreateGEP(b_.getInt8Ty(),output,offset);
        auto* count=encoded_size(t,value);
        if (t.is_blob()) {
            auto* code=runtime("syntrel_blob_encode",i32(),{ptr(),ptr(),i64()},{value,address,count});
            big_wrapper_guard(b_.CreateICmpEQ(code,status(0)),code,ctx,peak);
        } else if (t.is_big_integer()) {
            auto* code=runtime("syntrel_big_encode",i32(),{ptr(),ptr(),i64()},{value,address,count});
            big_wrapper_guard(b_.CreateICmpEQ(code,status(0)),code,ctx,peak);
        } else {
            auto* packed_type=llvm::IntegerType::get(context_,static_cast<unsigned>(byte_count(t)*8));
            b_.CreateAlignedStore(byte_order(b_.CreateZExtOrTrunc(value,packed_type),true),address,llvm::Align(1));
        }
        return b_.CreateAdd(offset,count);
    }
    void project_process(llvm::Value* value,llvm::Value* output) {
        const auto& type=root_.result;
        const Type* success_type=&type;
        llvm::Value* success=value;
        llvm::Value* tag=b_.getInt32(SYNTREL_PROCESS_SUCCESS);
        llvm::Value* failure_detail=b_.getInt32(UINT32_MAX);
        llvm::Value* failure_written=b_.getInt64(0);
        if (type.is_result()) {
            tag=b_.CreateExtractValue(value,{0});
            success=b_.CreateExtractValue(value,{1,0});
            success_type=&type.type_arguments[0];
            const auto& error_type=type.type_arguments[1];
            if (error_type.is_sum()) {
                auto* error=b_.CreateExtractValue(value,{2,0});
                failure_detail=b_.CreateExtractValue(error,{0});
                if (inferred_errors(error_type)) {
                    ProcessErrors layout(&error_type);
                    auto* member=failure_detail;
                    failure_detail=b_.getInt32(UINT32_MAX);
                    for (unsigned i=0;i<layout.offsets.size();++i) {
                        auto* active=b_.CreateICmpEQ(member,b_.getInt32(i));
                        llvm::Value* detail=b_.getInt32(layout.offsets[i]);
                        if (error_type.elements[i].elements[0].is_sum())
                            detail=b_.CreateAdd(detail,b_.CreateExtractValue(error,{i+1,0,0}));
                        failure_detail=b_.CreateSelect(active,detail,failure_detail);
                    }
                    if (layout.console)
                        failure_written=b_.CreateSelect(b_.CreateICmpEQ(failure_detail,b_.getInt32(1)),
                            b_.CreateExtractValue(error,{1,0,2,0}),b_.getInt64(0));
                } else if (error_type==Type::console_error())
                    failure_written=b_.CreateSelect(b_.CreateICmpEQ(failure_detail,b_.getInt32(1)),
                        b_.CreateExtractValue(error,{2,0}),b_.getInt64(0));
            }
        }
        llvm::Value* success_detail=b_.getInt32(0);
        if (*success_type!=Type::unit())
            success_detail=b_.CreateZExt(b_.CreateExtractValue(success,{0}),i32());
        auto* failed=b_.CreateICmpEQ(tag,b_.getInt32(SYNTREL_PROCESS_ERR));
        auto* detail=b_.CreateSelect(failed,failure_detail,success_detail);
        auto* written=b_.CreateSelect(failed,failure_written,b_.getInt64(0));
        // The process runner reads this struct in the target’s native byte order.
        // No size query, walk or serialization of the arbitrary Err payload.
        b_.CreateAlignedStore(tag,output,llvm::Align(1));
        b_.CreateAlignedStore(detail,b_.CreateGEP(b_.getInt8Ty(),output,b_.getInt64(4)),llvm::Align(1));
        b_.CreateAlignedStore(written,b_.CreateGEP(b_.getInt8Ty(),output,b_.getInt64(8)),llvm::Align(1));
    }
    // Keep the five-argument process ABI, including when a floating-point
    // environment or stack guard surrounds the instrumented entry.
    void profile_wrapper() {
        auto* body=module_.getFunction("syntrel_process_entry");
        body->setName("syntrel_profile_body");
        body->setLinkage(llvm::GlobalValue::InternalLinkage);
        auto* signature=llvm::FunctionType::get(i32(),{ptr(),i64(),ptr(),ptr(),ptr()},false);
        auto* wrapper=llvm::Function::Create(signature,llvm::GlobalValue::ExternalLinkage,
                                             "syntrel_process_entry",module_);
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"entry",wrapper));
        auto* result=runtime("syntrel_profile_run",i32(),{ptr(),ptr(),i64(),ptr(),ptr(),ptr()},
            {body,wrapper->getArg(0),wrapper->getArg(1),wrapper->getArg(2),wrapper->getArg(3),wrapper->getArg(4)});
        b_.CreateRet(result);
    }
    NativeEntry finish_entry() {
        if (entry_.float_runtime) float_wrapper();
        auto* exported=module_.getFunction(process_?"syntrel_process_entry":detail::native_entry_symbol(entry_));
        if (exported) c_integer_abi(exported,nullptr,true);
        if (profile_costs_ && artifact_source_) {
            profile_wrapper();
            c_integer_abi(module_.getFunction("syntrel_process_entry"),nullptr,true);
        }
        artifact_metadata();
        return std::move(entry_);
    }
    void artifact_metadata() {
        if (!artifact_source_) return;
        if (compact_sites()) {
            // Keep the original table until every MIR location has been used.
            std::vector<NativeSite> selected;
            selected.reserve(process_sites_.size());
            for (auto index:process_sites_) selected.push_back(std::move(entry_.sites[index]));
            entry_.sites=std::move(selected);
        }
        const auto source=*artifact_source_;
        auto* text_type=llvm::StructType::get(context_,{ptr(),i64()});
        auto* site_type=llvm::StructType::get(context_,{text_type,i64(),i64(),i64(),text_type,text_type});
        std::map<std::string,llvm::Constant*,std::less<>> strings;
        auto text=[&](std::string_view item)->llvm::Constant* {
            llvm::Constant* data=null();
            if (!item.empty()) {
                auto it=strings.find(item);
                if (it==strings.end()) {
                    data=metadata(llvm::ConstantDataArray::getString(context_,llvm::StringRef(item),false),"artifact.text");
                    strings.emplace(std::string(item),data);
                } else data=it->second;
            }
            return llvm::ConstantStruct::get(text_type,{data,b_.getInt64(item.size())});
        };
        ProcessLocations locations(source);
        auto make_site=[&](const Span& span,std::string_view arithmetic,std::string_view diagnostic)->llvm::Constant* {
            const auto [line,column]=locations.at(span.file,span.begin);
            return llvm::ConstantStruct::get(site_type,{text(span.file),b_.getInt64(span.begin),
                b_.getInt64(line),b_.getInt64(column),text(arithmetic),text(diagnostic)});
        };
        std::vector<llvm::Constant*> sites;
        if (!process_ && entry_.sites.size()>detail::component_site_limit)
            throw Diagnostic("E_LIMIT","component diagnostic site budget exhausted",root_.span);
        sites.reserve(entry_.sites.size());
        for (const auto& site:entry_.sites) {
            // List updates have no assertion text. Their diagnostic field
            // can hold ready-to-print notes without changing the process ABI.
            std::string notes;
            auto append_notes=[&](bool nonlocal) {
                for (const auto& use:site.list_hints(nonlocal)) {
                    if (use.span.file.empty()) continue;
                    auto [line,column]=locations.at(use.span.file,use.span.begin);
                    notes+="  "+use.label+": "+use.span.file+":";
                    notes+=line?std::to_string(line)+":"+std::to_string(column):std::to_string(use.span.begin);
                    notes+='\n';
                }
            };
            if (site.nonlocal_count) {
                append_notes(true);
                notes=std::string(list_origin_tag)+std::to_string(notes.size())+"\n"+notes;
            }
            if (!site.list_hints(false).empty()) {
                if (site.diagnostic==index_calculation_tag) notes+=index_calculation_tag;
                else notes+=site.diagnostic==list_owner_tag || site.diagnostic.starts_with(list_parameter_tag)?
                            list_owner_tag:list_uses_tag;
                append_notes(false);
            }
            if (site.diagnostic.starts_with(list_parameter_tag)) notes.insert(0,site.diagnostic);
            sites.push_back(make_site(site.span,site.arithmetic?site.arithmetic->str():std::string{},
                                      notes.empty()?site.diagnostic:notes));
        }
        auto* all_sites=metadata_array(site_type,sites,"artifact.sites");
        auto* entry_site=make_site(entry_.span,{}, {});
        if (!process_) {
            auto* info_type=llvm::StructType::get(context_,{i32(),i32(),i32(),i32(),text_type,i64(),i64(),ptr(),site_type});
            auto contract=detail::component_contract(root_);
            auto* info=llvm::ConstantStruct::get(info_type,{b_.getInt32(sizeof(detail::ComponentMetadata)),
                b_.getInt32(detail::component_flags(entry_)|(process_limits_.trace_calls?detail::ComponentTrace:0u)),b_.getInt32(sites.size()),b_.getInt32(0),
                text(contract),b_.getInt64(entry_.args_bytes),b_.getInt64(entry_.result_bytes),all_sites,entry_site});
            new llvm::GlobalVariable(module_,info_type,true,llvm::GlobalValue::ExternalLinkage,info,detail::component_symbol);
            return;
        }
        if (process_limits_.wall_ms)
            new llvm::GlobalVariable(module_,i32(),true,llvm::GlobalValue::ExternalLinkage,
                b_.getInt32(process_limits_.wall_ms),"syntrel_process_wall_ms");
        std::vector<llvm::Constant*> variants;
        unsigned flags=entry_.parameters.empty()?0:SYNTREL_PROCESS_ARGV;
        if (!tests_.empty()) flags|=SYNTREL_PROCESS_TEST;
        if (entry_.io_runtime) flags|=SYNTREL_PROCESS_CONSOLE;
        if (process_limits_.trace_calls) flags|=SYNTREL_PROCESS_TRACE;
        std::string error_name;
        if (root_.result.is_result()) {
            const auto& error=root_.result.type_arguments[1];
            ProcessErrors layout(&error);
            error_name=layout.name;
            for (const auto& name:layout.variants) variants.push_back(text(name));
            if (layout.console) flags|=SYNTREL_PROCESS_CONSOLE_ERROR;
        }
        auto* info_type=llvm::StructType::get(context_,{i32(),i32(),i32(),i32(),text_type,ptr(),ptr(),site_type});
        auto* info=llvm::ConstantStruct::get(info_type,{b_.getInt32(flags),b_.getInt32(variants.size()),
            b_.getInt32(sites.size()),b_.getInt32(process_limits_.output_timeout_ms),text(error_name),metadata_array(text_type,variants,"process.variants"),
            all_sites,entry_site});
        new llvm::GlobalVariable(module_,info_type,true,llvm::GlobalValue::ExternalLinkage,info,"syntrel_process_info");
    }
    // Only private ORC entries accept an opaque output context for a
    // variable result. The public packed ABI always takes a byte buffer.
    template<class Check>
    llvm::Value* result_storage(detail::ResultBuffer mode,llvm::Value* output,llvm::Value* capacity,
                                llvm::Value* value,Check check) {
        if (!entry_.result.variable_encoding()) return output;
        auto* size=encoded_size(entry_.result,value);
        check(b_.CreateAnd(b_.CreateICmpNE(size,b_.getInt64(UINT64_MAX)),b_.CreateICmpUGE(capacity,size)),
              status(SYNTREL_OUTPUT_SIZE));
        if (mode!=detail::ResultBuffer::Jit) return output;
        auto* bytes=runtime("syntrel_jit_result",ptr(),{ptr(),i64()},{output,size});
        check(b_.CreateIsNotNull(bytes),status(SYNTREL_OUTPUT_SIZE));
        return bytes;
    }
    void big_wrapper(detail::ResultBuffer mode=detail::ResultBuffer::Caller) {
        blob_context_=wrapper_blob_peak_=list_context_=wrapper_list_peak_=wrapper_list_work_=runtime_context_=nullptr;
        slot_scratch_.clear();
        bool list_parameters=entry_.list_runtime || entry_.io_runtime;
        bool blob_parameters=entry_.blob_runtime || list_parameters;
        std::vector<llvm::Type*> parameter_types{ptr(),i64(),ptr(),i64(),i64(),i64(),i32(),i64()};
        if (blob_parameters) {parameter_types.push_back(i64());parameter_types.push_back(i64());}
        if (list_parameters) {parameter_types.push_back(i64());parameter_types.push_back(i64());parameter_types.push_back(i64());}
        parameter_types.push_back(ptr()); // big peak
        if (blob_parameters) parameter_types.push_back(ptr());
        if (list_parameters) {parameter_types.push_back(ptr());parameter_types.push_back(ptr());}
        if (entry_.io_runtime) {parameter_types.push_back(ptr());parameter_types.push_back(i64());parameter_types.push_back(ptr());}
        parameter_types.push_back(ptr()); // error site
        if (process_) {
            parameter_types={ptr(),i64(),ptr(),ptr(),ptr()};
            if (mode==detail::ResultBuffer::Jit || profile_costs_) parameter_types.insert(parameter_types.end(),5,ptr());
        }
        auto* signature=llvm::FunctionType::get(i32(),parameter_types,false);
        auto* wrapper=llvm::Function::Create(signature,llvm::GlobalValue::ExternalLinkage,
            process_?"syntrel_process_entry":detail::native_entry_symbol(entry_),module_);
        wrapper=stack_entry(wrapper);
        auto arg=wrapper->arg_begin();
        llvm::Value* args=&*arg++;
        llvm::Value* args_size=&*arg++;
        llvm::Value* output=&*arg++;
        llvm::Value *output_size,*budget,*depth,*bits,*live,*blob_limit,*blob_live,*list_elements,*list_live,*list_work;
        llvm::Value *peak=nullptr,*sink=nullptr,*io_limit=nullptr,*io_written=nullptr,*error_site;
        if (process_) {
            const auto& limits=process_limits_;
            output_size=b_.getInt64(sizeof(syntrel_process_outcome));
            budget=b_.getInt64(limits.steps);depth=b_.getInt64(limits.call_depth);
            bits=b_.getInt32(limits.bigint_bits);live=b_.getInt64(limits.bigint_live_bytes);
            blob_limit=b_.getInt64(limits.blob_bytes);blob_live=b_.getInt64(limits.blob_live_bytes);
            list_elements=b_.getInt64(limits.list_elements);list_live=b_.getInt64(limits.list_live_bytes);
            list_work=b_.getInt64(limits.list_work_bytes);
            error_site=&*arg++;sink=&*arg++;
            io_limit=b_.getInt64(limits.io_bytes);io_written=null();
            if (mode==detail::ResultBuffer::Jit || profile_costs_) {
                peak=&*arg++;wrapper_blob_peak_=&*arg++;
                wrapper_list_peak_=&*arg++;wrapper_list_work_=&*arg++;
                io_written=&*arg++;
            }
        } else {
            output_size=&*arg++;budget=&*arg++;depth=&*arg++;bits=&*arg++;live=&*arg++;
            blob_limit=blob_parameters?&*arg++:nullptr;
            blob_live=blob_parameters?&*arg++:nullptr;
            list_elements=list_parameters?&*arg++:nullptr;
            list_live=list_parameters?&*arg++:nullptr;
            list_work=list_parameters?&*arg++:nullptr;
            peak=&*arg++;
            if (blob_parameters) wrapper_blob_peak_=&*arg++;
            if (list_parameters) {wrapper_list_peak_=&*arg++;wrapper_list_work_=&*arg++;}
            sink=entry_.io_runtime?&*arg++:nullptr;
            io_limit=entry_.io_runtime?&*arg++:nullptr;
            io_written=entry_.io_runtime?&*arg++:nullptr;
            error_site=&*arg++;
        }
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"entry",wrapper));
        wrapper_guard(b_.CreateIsNotNull(error_site),SYNTREL_BAD_ARGUMENT);
        b_.CreateAlignedStore(status(0),error_site,llvm::Align(1));
        if (entry_.io_runtime) {
            // C context has the platform layout of {pointer, uint64, uint64, pointer}.
            auto* state=llvm::StructType::get(context_,{ptr(),i64(),i64(),ptr()});
            console_context_=entry_alloca(state,"console.context");
            runtime("syntrel_console_init",b_.getVoidTy(),{ptr(),ptr(),i64(),ptr()},{console_context_,sink,io_limit,io_written});
        }
        if (entry_.capture_runtime) {
            capture_remaining_=entry_alloca(i64(),"capture.remaining");
            b_.CreateStore(b_.getInt64(process_?process_limits_.process_attempts:ExecutionLimits{}.process_attempts),capture_remaining_);
        }
        if (entry_.files_runtime) {
            files_remaining_=entry_alloca(i64(),"files.remaining");
            b_.CreateAlignedStore(b_.getInt64(process_?process_limits_.file_io_bytes:ExecutionLimits{}.file_io_bytes),files_remaining_,llvm::Align(8));
        }
        llvm::Value* test_index=nullptr;
        if (!tests_.empty()) {
            wrapper_guard(b_.CreateAnd(b_.CreateIsNotNull(args),b_.CreateICmpEQ(args_size,b_.getInt64(4))),
                          SYNTREL_BAD_ARGUMENT);
            test_index=b_.CreateAlignedLoad(i32(),args,llvm::Align(1));
            wrapper_guard(b_.CreateICmpULT(test_index,b_.getInt32(tests_.size())),SYNTREL_BAD_ARGUMENT);
            args_size=b_.getInt64(0);
        }
        check_buffer_sizes(args_size,output_size);
        auto* valid_ptr=b_.CreateIsNotNull(output);
        if (entry_.args_bytes) valid_ptr=b_.CreateAnd(valid_ptr,b_.CreateIsNotNull(args));
        wrapper_guard(valid_ptr,SYNTREL_BAD_ARGUMENT);
        wrapper_guard(b_.CreateICmpNE(depth,b_.getInt64(0)),SYNTREL_DEPTH_LIMIT);
        wrapper_guard(b_.CreateICmpULE(bits,b_.getInt32(maximum_bigint_bits)),SYNTREL_BIGINT_CONFIGURATION);
        wrapper_guard(b_.CreateICmpUGE(args_size,b_.getInt64(entry_.args_bytes)),SYNTREL_BAD_ARGUMENT);
        if (!process_) {
            if (entry_.result.variable_encoding())
                wrapper_guard(b_.CreateICmpUGE(output_size,b_.getInt64(entry_.result_bytes)),SYNTREL_OUTPUT_SIZE);
            else wrapper_guard(b_.CreateICmpEQ(output_size,b_.getInt64(entry_.result_bytes)),SYNTREL_BAD_ARGUMENT);
        }

        const bool narrow=module_.getDataLayout().getPointerSizeInBits()==32;
        if (blob_parameters)
            wrapper_guard(b_.CreateICmpULE(blob_limit,b_.getInt64(narrow?INT32_MAX-1:maximum_blob_bytes)),SYNTREL_BLOB_CONFIGURATION);
        if (entry_.list_runtime)
            wrapper_guard(b_.CreateICmpULE(list_elements,b_.getInt64(maximum_list_elements)),SYNTREL_LIST_CONFIGURATION);
        llvm::Value* ctx=nullptr;
        if (entry_.bigint_runtime) {
            ctx=runtime("syntrel_big_context_create",ptr(),{i32(),i64()},{bits,live});
            wrapper_guard(b_.CreateIsNotNull(ctx),SYNTREL_BIGINT_MEMORY);
            runtime_context_=ctx;
        }
        if (entry_.blob_runtime) {
            auto* candidate=runtime("syntrel_blob_context_create_v2",ptr(),{i64(),i64()},{blob_limit,blob_live});
            big_wrapper_guard(b_.CreateIsNotNull(candidate),status(SYNTREL_BLOB_MEMORY),ctx,peak);
            blob_context_=candidate;
        }
        if (entry_.list_runtime) {
            auto* big_domain=ctx?runtime("syntrel_big_domain",ptr(),{ptr()},{ctx}):null();
            auto* blob_domain=blob_context_?runtime("syntrel_blob_domain",ptr(),{ptr()},{blob_context_}):null();
            auto* candidate=runtime("syntrel_list_context_create",ptr(),{i64(),i64(),i64(),ptr(),ptr()},
                {list_elements,list_live,list_work,big_domain,blob_domain});
            big_wrapper_guard(b_.CreateIsNotNull(candidate),status(SYNTREL_LIST_MEMORY),ctx,peak);
            list_context_=candidate;
        }
        auto* offset=b_.CreateAlloca(i64(),nullptr,"args.offset");
        b_.CreateAlignedStore(b_.getInt64(0),offset,llvm::Align(8));
        auto* steps=b_.CreateAlloca(i64(),nullptr,"steps");
        b_.CreateAlignedStore(budget,steps,llvm::Align(8));
        llvm::Value* record=nullptr;
        if (failure_details_) {
            record=entry_alloca(failure_record(),"process.failure");
            b_.CreateStore(b_.getInt32(0),record);
            b_.CreateStore(b_.getInt32(0),failure_field(record,1));
        }
        std::vector<llvm::Value*> params={steps,record?record:error_site,depth};
        if (guarded_stack_) {
            auto* floor=wrapper->getArg(wrapper->arg_size()-1);
            big_wrapper_guard(room_for_call(floor),status(SYNTREL_STACK_LIMIT),ctx,peak);
            params.push_back(floor);
        }
        if (partition_) params.push_back(make_context({ctx,blob_context_,list_context_,console_context_,files_remaining_,capture_remaining_}));
        else {
            if (entry_.bigint_runtime) params.push_back(ctx);
            if (entry_.blob_runtime) params.push_back(blob_context_);
            if (entry_.list_runtime) params.push_back(list_context_);
            if (entry_.io_runtime) params.push_back(console_context_);
            if (entry_.files_runtime) params.push_back(files_remaining_);
            if (entry_.capture_runtime) params.push_back(capture_remaining_);
        }
        params.push_back(null());
        auto check=[&](llvm::Value* condition,llvm::Value* failure) {
            big_wrapper_guard(condition,failure,ctx,peak);
        };
        Handles borrowed_inputs;
        for (std::size_t i=0;i<entry_.parameters.size();++i) {
            const auto& t=entry_.parameters[i];
            auto* value=decode(t,args,args_size,offset,check);
            params.push_back(value);
            if (root_.borrowed(i)) handles(t,value,borrowed_inputs);
        }
        check(b_.CreateICmpEQ(b_.CreateAlignedLoad(i64(),offset,llvm::Align(8)),args_size),status(SYNTREL_BAD_ARGUMENT));
        // Decoded owned inputs transfer into the root frame. A borrowed
        // input remains wrapper-owned until the callee acquired its result.
        auto* primary=target_function(root_.name);
        llvm::Value* selected=primary;
        if (test_index) {
            // All test functions have the same Unit() signature and runtime slots.
            std::vector<llvm::Constant*> targets;
            for (const auto* test:tests_) targets.push_back(target_function(test->name));
            auto* type=llvm::ArrayType::get(ptr(),targets.size());
            auto* table=new llvm::GlobalVariable(module_,type,true,llvm::GlobalValue::PrivateLinkage,
                llvm::ConstantArray::get(type,targets),"test.functions");
            selected=b_.CreateLoad(ptr(),b_.CreateInBoundsGEP(type,table,{b_.getInt32(0),test_index}));
        }
        auto* returned=b_.CreateCall(primary->getFunctionType(),selected,params);
        auto* code=b_.CreateExtractValue(returned,{0});
        big_wrapper_guard(b_.CreateICmpEQ(code,status(0)),code,ctx,peak,record,error_site);
        auto* value=b_.CreateExtractValue(returned,{1});
        if (!borrowed_inputs.empty()) {
            if (entry_.list_runtime) {
                auto* refs=b_.CreateAlloca(ref_type(),b_.getInt64(borrowed_inputs.size()),"root.borrowed");
                auto* released=runtime("syntrel_list_transfer",i32(),{ptr(),ptr(),i64(),ptr(),i64()},
                    {list_context_,null(),b_.getInt64(0),pack_refs(borrowed_inputs,refs),b_.getInt64(borrowed_inputs.size())});
                check(b_.CreateICmpEQ(released,status(0)),released);
            } else {
                auto release=[&](std::string_view symbol,llvm::Value* domain,const std::vector<llvm::Value*>& refs) {
                    if (refs.empty()) return;
                    auto* slots=b_.CreateAlloca(ptr(),b_.getInt64(refs.size()),"root.borrowed");
                    for (std::size_t i=0;i<refs.size();++i)
                        b_.CreateStore(refs[i],b_.CreateGEP(ptr(),slots,b_.getInt64(i)));
                    auto* released=runtime(symbol,i32(),{ptr(),ptr(),i64(),ptr(),i64()},
                        {domain,null(),b_.getInt64(0),slots,b_.getInt64(refs.size())});
                    check(b_.CreateICmpEQ(released,status(0)),released);
                };
                release("syntrel_big_transfer",ctx,borrowed_inputs.big);
                release("syntrel_blob_transfer",blob_context_,borrowed_inputs.blob);
            }
        }
        Handles result_handles;
        handles(entry_.result,value,result_handles);
        llvm::Value* expected_big=b_.getInt64(0),*expected_blob=b_.getInt64(0),*expected_list=b_.getInt64(0);
        for (auto* handle:result_handles.big)
            expected_big=sat_add(expected_big,runtime("syntrel_big_payload",i64(),{ptr()},{handle}));
        for (auto* handle:result_handles.blob)
            expected_blob=sat_add(expected_blob,runtime("syntrel_blob_payload",i64(),{ptr()},{handle}));
        if (!result_handles.list.empty()) {
            auto* charge=entry_alloca(charge_type(),"result.charge");
            for (auto* handle:result_handles.list) {
                runtime("syntrel_list_charge",b_.getVoidTy(),{ptr(),ptr()},{handle,charge});
                auto* measured=b_.CreateLoad(charge_type(),charge);
                expected_big=sat_add(expected_big,b_.CreateExtractValue(measured,{0}));
                expected_blob=sat_add(expected_blob,b_.CreateExtractValue(measured,{1}));
                expected_list=sat_add(expected_list,b_.CreateExtractValue(measured,{2}));
            }
        }
        auto verify_retained=[&](std::string_view symbol,llvm::Value* c,llvm::Value* expected) {
            if (!c) return;
            check(b_.CreateICmpEQ(runtime(symbol,i64(),{ptr()},{c}),expected),status(SYNTREL_INTERNAL));
        };
        verify_retained("syntrel_big_live",ctx,expected_big);
        verify_retained("syntrel_blob_live",blob_context_,expected_blob);
        verify_retained("syntrel_list_live",list_context_,expected_list);
        if (process_) project_process(value,output);
        else {
            output=result_storage(mode,output,output_size,value,check);
            encode(entry_.result,value,output,b_.getInt64(0),ctx,peak);
        }
        clean_context(ctx,peak);
        b_.CreateRet(status(0));
    }
    void check_buffer_sizes(llvm::Value* args_size,llvm::Value* output_size) {
        // The wire uses u64 lengths even on targets with 32-bit pointers.
        if (module_.getDataLayout().getPointerSizeInBits()==32) {
            wrapper_guard(b_.CreateICmpULE(args_size,b_.getInt64(UINT32_MAX)),SYNTREL_BAD_ARGUMENT);
            wrapper_guard(b_.CreateICmpULE(output_size,b_.getInt64(UINT32_MAX)),SYNTREL_BAD_ARGUMENT);
        }
    }
    static bool abi_word(const Type& t) { return t.is_fixed_integer() && t.bits==64; }
    bool short_words(const std::vector<Type>& types) const {
        return bare_stack_ && !types.empty() && types.size()<=16 &&
               std::all_of(types.begin(),types.end(),abi_word);
    }
    // Test the actual address once for each buffer. Volatile on the aligned
    // arm keeps LLVM from merging the two paths into byte accesses. The
    // packed ABI is little-endian on RV64 and each word has all bits valid.
    std::vector<llvm::Value*> packed_words(llvm::Value* buffer,unsigned count,llvm::Value* result=nullptr) {
        auto* fn=b_.GetInsertBlock()->getParent();
        auto* aligned=llvm::BasicBlock::Create(context_,"words.aligned",fn);
        auto* bytes=llvm::BasicBlock::Create(context_,"words.bytes",fn);
        auto* join=llvm::BasicBlock::Create(context_,"words.done",fn);
        auto* low=b_.CreateAnd(b_.CreatePtrToInt(buffer,i64()),b_.getInt64(7));
        b_.CreateCondBr(b_.CreateIsNull(low),aligned,bytes);
        auto emit=[&](llvm::BasicBlock* block,llvm::Align alignment) {
            b_.SetInsertPoint(block);
            std::vector<llvm::Value*> values;
            for (unsigned i=0;i<count;++i) {
                auto* address=b_.CreateGEP(i64(),buffer,b_.getInt64(i));
                if (result) {
                    auto* word=result->getType()->isStructTy()?b_.CreateExtractValue(result,{i}):result;
                    b_.CreateAlignedStore(word,address,alignment,block==aligned);
                } else values.push_back(b_.CreateAlignedLoad(i64(),address,alignment,block==aligned));
            }
            b_.CreateBr(join);
            return values;
        };
        auto words=emit(aligned,llvm::Align(8));
        auto fallback=emit(bytes,llvm::Align(1));
        b_.SetInsertPoint(join);
        for (unsigned i=0;i<words.size();++i) {
            auto* phi=b_.CreatePHI(i64(),2);
            phi->addIncoming(words[i],aligned);
            phi->addIncoming(fallback[i],bytes);
            words[i]=phi;
        }
        return words;
    }
    // RV64 packed inputs are little-endian and may start at any byte.
    // Copy once to private aligned storage before any user code runs.
    template<class Check>
    llvm::Value* unpack_words(const Type& t,llvm::Value* args,llvm::Value* args_size,llvm::Value* offset,
                              const Check& check,llvm::Function* wrapper) {
        auto* slot=entry_alloca(ty(t),"array.input");
        auto* at=b_.CreateAlignedLoad(i64(),offset,llvm::Align(8));
        check(b_.CreateICmpULE(at,args_size),status(SYNTREL_BAD_ARGUMENT));
        check(b_.CreateICmpUGE(b_.CreateSub(args_size,at),b_.getInt64(byte_count(t))),status(SYNTREL_BAD_ARGUMENT));
        auto* input=b_.CreateGEP(b_.getInt8Ty(),args,at);
        // A preceding field may shift this array even when args is aligned.
        // Test the first word once. All subsequent words have the same residue.
        auto* before=b_.GetInsertBlock();
        auto* aligned=llvm::BasicBlock::Create(context_,"array.aligned",wrapper);
        auto* bytes=llvm::BasicBlock::Create(context_,"array.bytes",wrapper);
        auto* done=llvm::BasicBlock::Create(context_,"array.ready",wrapper);
        auto* low=b_.CreateAnd(b_.CreatePtrToInt(input,i64()),b_.getInt64(7));
        b_.CreateCondBr(b_.CreateIsNull(low),aligned,bytes);
        for (auto* loop:{aligned,bytes}) {
            b_.SetInsertPoint(loop);
            auto* index=b_.CreatePHI(i64(),2);
            index->addIncoming(b_.getInt64(0),before);
            auto* address=b_.CreateGEP(i64(),input,index);
            auto* word=b_.CreateAlignedLoad(i64(),address,llvm::Align(loop==aligned?8:1),loop==aligned);
            // Keep the copy freestanding even when LLVM recognizes memcpy.
            b_.CreateStore(word,b_.CreateGEP(i64(),slot,index),true);
            auto* next=b_.CreateAdd(index,b_.getInt64(1));
            index->addIncoming(next,loop);
            auto* back=b_.CreateCondBr(b_.CreateICmpULT(next,b_.getInt64(t.extent)),loop,done);
            // Keep both copies bounded in code size, even for known extents.
            auto* keep_loop=llvm::MDNode::get(context_,llvm::MDString::get(context_,"llvm.loop.unroll.disable"));
            auto* id=llvm::MDNode::getDistinct(context_,{nullptr,keep_loop});
            id->replaceOperandWith(0,id);
            back->setMetadata(llvm::LLVMContext::MD_loop,id);
        }
        b_.SetInsertPoint(done);
        b_.CreateAlignedStore(b_.CreateAdd(at,b_.getInt64(byte_count(t))),offset,llvm::Align(8));
        return slot;
    }
    void wrapper(detail::ResultBuffer mode) {
        runtime_context_=blob_context_=list_context_=nullptr;slot_scratch_.clear();
        std::vector<llvm::Type*> parameters={ptr(),i64(),ptr(),i64(),i64(),i64(),ptr()};
        if (bare_stack_) parameters.push_back(i64());
        auto* signature=llvm::FunctionType::get(i32(),parameters,false);
        auto* wrapper=llvm::Function::Create(signature,llvm::GlobalValue::ExternalLinkage,"syntrel_entry",module_);
        if (bare_stack_) target_function(root_.name)->addFnAttr(llvm::Attribute::NoInline);
        else wrapper=stack_entry(wrapper);
        auto arg=wrapper->arg_begin();
        llvm::Value* args=&*arg++;
        llvm::Value* args_size=&*arg++;
        llvm::Value* output=&*arg++;
        llvm::Value* output_size=&*arg++;
        llvm::Value* budget=&*arg++;
        llvm::Value* depth=&*arg++;
        llvm::Value* error_site=&*arg++;
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"entry",wrapper));
        wrapper_guard(b_.CreateIsNotNull(error_site),SYNTREL_BAD_ARGUMENT);
        b_.CreateAlignedStore(status(0),error_site,llvm::Align(1));
        bool dynamic_args=std::any_of(entry_.parameters.begin(),entry_.parameters.end(),[](const Type& t){return t.variable_encoding();});
        auto* valid_args=dynamic_args?b_.CreateICmpUGE(args_size,b_.getInt64(entry_.args_bytes)):
            b_.CreateICmpEQ(args_size,b_.getInt64(entry_.args_bytes));
        auto* valid_result=entry_.result.variable_encoding()?b_.CreateICmpUGE(output_size,b_.getInt64(entry_.result_bytes)):
            b_.CreateICmpEQ(output_size,b_.getInt64(entry_.result_bytes));
        check_buffer_sizes(args_size,output_size);
        auto* valid_ptr=b_.CreateIsNotNull(output);
        if (entry_.args_bytes) valid_ptr=b_.CreateAnd(valid_ptr,b_.CreateIsNotNull(args));
        wrapper_guard(b_.CreateAnd(valid_ptr,valid_args),SYNTREL_BAD_ARGUMENT);
        wrapper_guard(valid_result,entry_.result.variable_encoding()?SYNTREL_OUTPUT_SIZE:SYNTREL_BAD_ARGUMENT);
        auto* steps=bare_stack_?entry_alloca(i64(),"steps"):b_.CreateAlloca(i64(),nullptr,"steps");
        b_.CreateAlignedStore(budget,steps,llvm::Align(8));
        std::vector<llvm::Value*> params={steps,error_site,depth};
        if (guarded_stack_) {
            auto* floor=wrapper->getArg(wrapper->arg_size()-1);
            wrapper_guard(room_for_call(floor),SYNTREL_STACK_LIMIT);
            params.push_back(floor);
        }
        params.push_back(null());
        auto check=[&](llvm::Value* condition,llvm::Value* failure) { wrapper_guard(condition,static_cast<int32_t>(llvm::cast<llvm::ConstantInt>(failure)->getZExtValue())); };
        if (short_words(entry_.parameters)) {
            // valid_args already checked the exact length of this fixed layout.
            auto words=packed_words(args,entry_.parameters.size());
            params.insert(params.end(),words.begin(),words.end());
        } else {
            auto* offset=bare_stack_?entry_alloca(i64(),"args.offset"):b_.CreateAlloca(i64(),nullptr,"args.offset");
            auto read=[&](const Type& t) {
                return input_words(t)?unpack_words(t,args,args_size,offset,check,wrapper):
                    decode(t,args,args_size,offset,check);
            };
            if (borrow_words_ && !dynamic_args) {
                // valid_args checked the fixed layout. Finish the array loops
                // first so individual scalar bytes need not spill across them.
                const auto first=params.size();
                params.resize(first+entry_.parameters.size());
                for (bool arrays:{true,false}) {
                    std::uint64_t at=0;
                    for (std::size_t i=0;i<entry_.parameters.size();++i) {
                        const auto& t=entry_.parameters[i];
                        if (input_words(t)==arrays) {
                            b_.CreateAlignedStore(b_.getInt64(at),offset,llvm::Align(8));
                            params[first+i]=read(t);
                        }
                        at+=byte_count(t);
                    }
                }
            } else {
                b_.CreateAlignedStore(b_.getInt64(0),offset,llvm::Align(8));
                for (const auto& t:entry_.parameters) params.push_back(read(t));
                check(b_.CreateICmpEQ(b_.CreateAlignedLoad(i64(),offset,llvm::Align(8)),args_size),status(SYNTREL_BAD_ARGUMENT));
            }
        }
        wrapper_guard(b_.CreateICmpNE(depth,b_.getInt64(0)),SYNTREL_DEPTH_LIMIT);
        // A packed caller may supply an unaligned diagnostic address. Use one
        // aligned word for all internal calls and publish it at the boundary.
        if (bare_stack_) {
            params[1]=entry_alloca(i32(),"local.site");
            b_.CreateStore(status(0),params[1]);
        }
        auto* returned=b_.CreateCall(target_function(root_.name),params);
        if (bare_stack_) b_.CreateAlignedStore(b_.CreateLoad(i32(),params[1]),error_site,llvm::Align(1));
        auto* code=b_.CreateExtractValue(returned,{0});
        auto* success=llvm::BasicBlock::Create(context_,"success",wrapper);
        auto* failure=llvm::BasicBlock::Create(context_,"failure",wrapper);
        b_.CreateCondBr(b_.CreateICmpEQ(code,status(0)),success,failure);
        b_.SetInsertPoint(failure);
        b_.CreateRet(code);
        b_.SetInsertPoint(success);
        llvm::Value* value=b_.CreateExtractValue(returned,{1});
        output=result_storage(mode,output,output_size,value,check);
        if (bare_stack_ && abi_word(entry_.result)) packed_words(output,1,value);
        else if (entry_.result.is_tuple() && short_words(entry_.result.elements))
            packed_words(output,entry_.result.elements.size(),value);
        else encode(entry_.result,value,output,b_.getInt64(0),nullptr,nullptr);
        b_.CreateRet(status(0));
    }
    void float_wrapper() {
        const auto* symbol=process_?"syntrel_process_entry":detail::native_entry_symbol(entry_);
        auto* body=module_.getFunction(symbol);
        body->setName("syntrel_float_body");
        body->setLinkage(llvm::GlobalValue::InternalLinkage);
        body->addFnAttr(llvm::Attribute::NoInline);
        auto* wrapper=llvm::Function::Create(body->getFunctionType(),llvm::GlobalValue::ExternalLinkage,symbol,module_);
        b_.SetInsertPoint(llvm::BasicBlock::Create(context_,"entry",wrapper));
        auto* scope=b_.CreateAlloca(llvm::ArrayType::get(i64(),sizeof(syntrel_float_scope)/sizeof(uint64_t)));
        std::vector<llvm::Value*> args;
        for (auto& arg:wrapper->args()) args.push_back(&arg);
        const auto sink_index=process_?4:entry_.io_runtime?args.size()-4:args.size();
        auto* sink=runtime("syntrel_float_enter",ptr(),{ptr(),ptr()},{scope,
            sink_index<args.size()?args[sink_index]:null()});
        if (sink_index<args.size()) args[sink_index]=sink;
        auto* outcome=b_.CreateCall(body,args);
        runtime("syntrel_float_leave",b_.getVoidTy(),{ptr()},{scope});
        b_.CreateRet(outcome);
    }

public:
    Generator(llvm::LLVMContext& context,llvm::Module& module,const NativeGraph& code,const Function& root,
              const NativeOptions& options,bool process=false,std::optional<ProcessSource> source={})
        : context_(context),module_(module),b_(context),code_(code),root_(root),
          integer_bits_(std::min(options.integer_bits,4096u)),process_(process),
          reserve_list_growth_(options.reserve_list_growth),reserve_blob_growth_(options.reserve_blob_growth),
          failure_details_(process && options.failure_details),process_limits_(options.process_limits),artifact_source_(source),
          entry_(detail::describe_native_entry(root_,process_)),guarded_stack_(process && options.process_limits.call_depth==SIZE_MAX) {}
    // A library probe needs the process runtime slots but has no entry
    // arguments to serialize. In particular a public function may take a closure.
    Generator(llvm::LLVMContext& context,llvm::Module& module,const NativeGraph& code,
              const NativeOptions& options)
        : context_(context),module_(module),b_(context),code_(code),root_(*code.discovered.front()),
          integer_bits_(std::min(options.integer_bits,4096u)),process_(true),
          process_limits_(options.process_limits) {}
    NativeEntry inventory_only() {
        inventory();
        return entry_;
    }
    NativeEntry body_requirements(const Function& fn,const NativeEntry& global) {
        inventory(fn);
        // A callable can carry a boxed environment. A task launcher also
        // forks the memory domains of its children, including indirect uses.
        if (callable_values_) entry_.list_runtime=global.list_runtime;
        if (entry_.task_runtime) {
            entry_.list_runtime=global.list_runtime;
            entry_.blob_runtime=global.blob_runtime;
            entry_.bigint_runtime=global.bigint_runtime;
            entry_.files_runtime=global.files_runtime;
        }
        return std::move(entry_);
    }
    NativeEntry body(Partition& plan,const NativeEntry& abi,const Function& fn,FunctionObject& unit,bool profile) {
        profile_costs_=profile;
        partition_=&plan;
        body_unit_=&unit;
        entry_=abi;
        function(fn);
        return std::move(entry_);
    }
    NativeEntry projection(Partition& plan,NativeEntry entry,bool profile) {
        profile_costs_=profile;
        partition_=&plan;
        entry_=std::move(entry);
        for (const auto& [name,base]:plan.bases) {
            auto* global=new llvm::GlobalVariable(module_,i32(),true,llvm::GlobalValue::ExternalLinkage,
                b_.getInt32(base),"lang.sites."+name);
            global->setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
        for (const auto& [name,type]:plan.descriptors) list_descriptor(type);
        big_wrapper();
        return finish_entry();
    }
    void bodies() {
        inventory();
        borrow_words_=can_borrow_words();
        for (const auto* fn:code_.ordered) declare(*fn);
        for (const auto* fn:code_.ordered) function(*fn);
    }
    void library(std::span<const Function* const> roots) {
        bodies();
        // Keep each independently callable root alive through global DCE.
        for (auto* root:roots) {
            auto* fn=declare(*root);
            fn->setLinkage(llvm::GlobalValue::ExternalLinkage);
            fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
    }
    std::size_t removed_arithmetic() const { return removed_arithmetic_; }
    std::size_t removed_shifts() const { return removed_shifts_; }
    std::size_t removed_indices() const { return removed_indices_; }
    void promote_callbacks() const {
        if (callback_sites_.empty()) return;
        const auto calls=detail::finite_calls(code_);
        for (auto [inst,site]:callback_sites_)
            if (auto it=calls.find(inst);it!=calls.end())
                detail::promote_finite_call(*site,it->second,functions_);
    }
    void capture_stack_names(detail::PreparedNative& generated) const {
        // Save names before the optimizer can inline or discard functions.
        for (const auto& [source,fn]:functions_)
            generated.stack_names.emplace(fn->getName().str(),source);
    }
    NativeEntry run(detail::ResultBuffer mode,std::span<const Function* const> tests={},
                    const compiler_stack::Guard* decode_stack=nullptr) {
        profile_costs_=mode==detail::ResultBuffer::ProfiledProcess;
        // Packed JIT calls supply the element limit at invocation time.
        packed_jit_=!process_ && mode==detail::ResultBuffer::Jit;
        decode_stack_=decode_stack;
        tests_=tests;
        bare_stack_=mode==detail::ResultBuffer::BareStack;
        if (bare_stack_ && !objects::freestanding(module_.getTargetTriple().str()))
            throw Diagnostic("E_TARGET","--stack-guard requires riscv64-none or riscv64-virt");
        guarded_stack_|=!process_ && mode!=detail::ResultBuffer::Caller;
        bodies();
        if (module_.getDataLayout().getPointerSizeInBits()==32 && process_) {
            const auto& target=module_.getTargetTriple();
            if (entry_.capture_runtime && (!target.isOSLinux() || target.isAndroid()))
                throw Diagnostic("E_TARGET","32-bit process capture requires Linux");
            if (entry_.float_runtime && !target.isOSLinux() && !target.isWindowsGNUEnvironment())
                throw Diagnostic("E_TARGET","32-bit Float processes require Linux, Android or Windows");
            if (process_limits_.blob_bytes==maximum_blob_bytes) process_limits_.blob_bytes=INT32_MAX-1;
            if (process_limits_.blob_bytes>INT32_MAX-1)
                throw Diagnostic("E_LIMIT","32-bit process blob limit exceeds 2147483646 bytes");
        } else if (module_.getTargetTriple().isMIPS32() &&
                   (entry_.io_runtime || entry_.files_runtime ||
                    entry_.capture_runtime || entry_.task_runtime))
            throw Diagnostic("E_TARGET","MIPS O32 packed functions support only the bigint, blob, list and float runtimes");
        if (process_ || entry_.bigint_runtime || entry_.blob_runtime || entry_.list_runtime) big_wrapper(mode);
        else wrapper(mode);
        return finish_entry();
    }
};

} // namespace

namespace {
detail::PreparedNative new_module(const NativeOptions& options,syntrel_bundle_cpu cpu=SYNTREL_BUNDLE_GENERIC,OutputABI abi=OutputABI::Host) {
    detail::PreparedNative generated;
    generated.context=std::make_unique<llvm::LLVMContext>();
    generated.target=machine(options,cpu,abi);
    generated.module=std::make_unique<llvm::Module>("syntrel",*generated.context);
    generated.module->setTargetTriple(generated.target->getTargetTriple());
    generated.module->setDataLayout(generated.target->createDataLayout());
    return generated;
}
detail::PreparedNative prepare(const NativeGraph& code,const Function& root,const NativeOptions& options,
                               bool process,std::optional<ProcessSource> source={},syntrel_bundle_cpu cpu=SYNTREL_BUNDLE_GENERIC,
                               detail::ResultBuffer mode=detail::ResultBuffer::Caller, bool standalone=false) {
    // A retry builds an entirely private LLVM module. No code has been
    // published or executed while generating the argument decoder.
    return compiler_stack::run([&] {
        compiler_stack::Guard stack;
        auto abi=standalone?OutputABI::Process:
            !process && !source && mode!=detail::ResultBuffer::Jit?OutputABI::Packed:OutputABI::Host;
        auto generated=new_module(options,cpu,abi);
        Generator generator(*generated.context,*generated.module,code,root,options,process,source);
        generated.entry=generator.run(mode,{},&stack);
        generated.removed_indices=generator.removed_indices();
        generated.removed_arithmetic=generator.removed_arithmetic();
        generated.removed_shifts=generator.removed_shifts();
        if (mode==detail::ResultBuffer::BareStack) {
            generator.capture_stack_names(generated);
            generator.promote_callbacks();
        }
        verify_llvm(*generated.module);
        optimize(*generated.module,*generated.target,options.optimization);
        return generated;
    });
}
// LLVM reports final stack sizes after prologue/epilogue insertion, including
// register spills. A single bound covers direct and indirect calls alike.
struct FrameSizes final : llvm::DiagnosticHandler {
    detail::StackFrames measured;
    bool collect_names{};
    bool handleDiagnostics(const llvm::DiagnosticInfo& info) override {
        if (auto* stack=llvm::dyn_cast<llvm::DiagnosticInfoStackSize>(&info)) {
            measured.largest=std::max(measured.largest,stack->getStackSize());
            if (collect_names) {
                auto& size=measured.sizes[stack->getFunction().getName().str()];
                size=std::max(size,stack->getStackSize());
            }
            return true;
        }
        return false;
    }
};
struct GuardedFrames {
    detail::StackFrames frames;
    detail::StackPath machine;
};
void fill_stack_window(llvm::SmallVectorImpl<char>& bytes,uint64_t size,GuardedFrames* guarded) {
    auto image=llvm::object::ObjectFile::createObjectFile(
        llvm::MemoryBufferRef({bytes.data(),bytes.size()},"syntrel"));
    if (!image) codegen_error(llvm::toString(image.takeError()));
    if (guarded) guarded->machine=detail::rv64::machine_path(**image,guarded->frames);
    for (auto section:(*image)->sections()) {
        auto name=section.getName();
        if (!name) codegen_error(llvm::toString(name.takeError()));
        if (*name!="__lang_stack" && *name!=".lang_stack") continue;
        auto data=section.getContents();
        if (!data) codegen_error(llvm::toString(data.takeError()));
        if (data->size()<8 || llvm::support::endian::read64le(data->data())!=UINT64_MAX)
            codegen_error("invalid stack window section");
        // This dedicated, relocation-free word is part of the compiler's
        // own in-memory output. Never rewrite a linked or external image.
        auto* slot=bytes.data()+(data->data()-bytes.data());
        if ((*image)->isLittleEndian()) llvm::support::endian::write64le(slot,size);
        else llvm::support::endian::write64be(slot,size);
        return;
    }
    codegen_error("missing stack window section");
}
std::vector<uint8_t> object_bytes(detail::PreparedNative& generated,uint64_t* unit_size=nullptr,
                                  uint64_t other_frames=0,GuardedFrames* guarded=nullptr) {
    const bool bare_stack=guarded!=nullptr;
    auto* window=generated.module->getNamedGlobal("lang.stack.window");
    bool projection=window && window->hasInitializer();
    FrameSizes* frames=nullptr;
    if (projection || unit_size || bare_stack) {
        auto handler=std::make_unique<FrameSizes>();
        frames=handler.get();
        frames->collect_names=bare_stack;
        generated.context->setDiagnosticHandler(std::move(handler));
        for (auto& f:*generated.module) if (!f.isDeclaration()) f.addFnAttr("warn-stack-size","0");
    }
    llvm::SmallVector<char,0> bytes;
    llvm::raw_svector_ostream out(bytes);
    llvm::legacy::PassManager passes;
    if (bare_stack) generated.target->Options.EmitStackSizeSection=true;
    if (generated.target->addPassesToEmitFile(passes,out,nullptr,llvm::CodeGenFileType::ObjectFile,false))
        codegen_error("target does not support object emission");
    passes.run(*generated.module);
    const auto largest=frames?frames->measured.largest:0;
    if (unit_size) *unit_size=largest;
    if (guarded) guarded->frames=std::move(frames->measured);
    if (projection || bare_stack) {
        // Both the host query and the out-of-line RV64 root need a non-leaf wrapper.
        if (!largest) codegen_error("target did not report native stack frame sizes");
        if (bare_stack && largest%16) codegen_error("unaligned RV64 frame bound");
        fill_stack_window(bytes,std::max(other_frames,largest),guarded);
    }
    return {bytes.begin(),bytes.end()};
}
}
std::vector<uint8_t> detail::native_object_bytes(PreparedNative& generated) {
    return object_bytes(generated);
}
NativeEntry detail::describe_native_entry(const Function& root,bool process) {
    check_entry_identity(root);
    NativeEntry entry{root.name,root.span,{},root.result,0,0,{}};
    if (!process) entry.result_bytes=byte_count(root.result);
    for (const auto& p:root.parameters) {
        entry.parameters.push_back(p.type);
        auto bytes=byte_count(p.type);
        if (bytes>std::numeric_limits<std::uint64_t>::max()-entry.args_bytes)
            throw Diagnostic("E_LIMIT","native entry argument layout too large",root.span);
        entry.args_bytes+=bytes;
    }
    return entry;
}
detail::PreparedNative detail::prepare_native(const VerifiedModule& input,std::string_view name,const NativeOptions& options,ResultBuffer mode) {
    const auto& root=input.function(name);
    return prepare(native_graph(input,root),root,options,false,{},SYNTREL_BUNDLE_GENERIC,mode);
}
detail::PreparedNative detail::prepare_jit_process(const VerifiedModule& input,const NativeOptions& options,bool profile) {
    const auto& root=input.entrypoint();
    auto hosted=options;
    hosted.failure_details=true;
    auto generated=prepare(native_graph(input,root),root,hosted,true,{},SYNTREL_BUNDLE_GENERIC,
                           profile?ResultBuffer::ProfiledProcess:ResultBuffer::Jit);
    generated.module->getFunction("syntrel_process_entry")->setName(jit_process_symbol);
    return generated;
}

// Join literals over every possible call, skipping the callable operand.
// The entry and captured values never inherit a caller's literal ceiling.
static auto argument_ceilings(const NativeGraph& code,const detail::FiniteCalls& calls) {
    std::unordered_map<const Function*,detail::ArgumentCeilings> result;
    for (auto* caller:code.discovered) {
        const auto& reached=code.blocks.at(caller->name);
        for (std::size_t i=0;i<caller->blocks.size();++i) if (reached[i]) {
            std::unordered_map<Reg,std::uint64_t> literals;
            for (const auto& inst:caller->blocks[i].instructions) {
                const auto& type=inst.result.type;
                if (inst.op==Op::Constant && type.kind==TypeKind::Unsigned && type.bits<=64)
                    literals.emplace(inst.result.id,inst.literal->bits.getZExtValue());
                auto site=calls.find(&inst);
                if (site==calls.end()) continue;
                for (const auto* callee:site->second) {
                    if (callee==code.discovered.front()) continue;
                    auto& bounds=result[callee];
                    for (std::size_t j=0;j<callee->visible_parameter_count();++j) {
                        const auto& param=callee->parameters[j];
                        if (param.type.kind!=TypeKind::Unsigned || param.type.bits>64 ||
                            param.type.overflow!=OverflowPolicy::Checked) continue;
                        auto arg=literals.find(inst.operands.at(j+call_argument_offset(inst.op)));
                        auto& cap=bounds[param.id];
                        cap=arg==literals.end()?UINT64_MAX:std::max(cap,arg->second);
                    }
                }
            }
        }
    }
    for (auto& [fn,bounds]:result)
        std::erase_if(bounds,[](const auto& item){return item.second==UINT64_MAX;});
    return result;
}

StepBound step_bound(const VerifiedModule& module,std::string_view entry) {
    // A function depends on its entry segment and every globally bounded
    // loop segment. Blocks depend on possible callees and uncut successors.
    // Only edges into globally bounded headers can be cut.
    struct Dependency {
        std::size_t target;
        std::uint64_t times;
        const Span* site;
        std::size_t alternatives=1; // consecutive edges belonging to one call
    };
    struct Node {
        const Function* function{};
        const Block* block{}; // null for function roots
        std::vector<Dependency> dependencies;
        std::optional<std::uint64_t> per_entry;
        bool bounded_by_parent{};
        StepBound cost{0,1};
        enum { Unseen,Active,Done } state=Unseen;
    };
    const auto code=native_graph(module,module.function(entry));
    const auto calls=detail::finite_calls(code);
    auto ceilings=argument_ceilings(code,calls);
    std::unordered_map<std::string_view,std::size_t> ids;
    std::vector<Node> nodes(code.discovered.size());
    for (auto* f:code.discovered) ids.emplace(f->name,ids.size());
    // Function references alone do not invoke their targets.
    std::vector<std::size_t> pending{0};
    std::vector<RelatedSpan> issues;
    for (std::size_t q=0;q<pending.size();++q) {
        const auto id=pending[q];
        if (nodes[id].function) continue;
        const auto& f=*code.discovered[id];
        const auto& reached=code.blocks.at(f.name);
        const auto visits=detail::loop_visits(f,code.definitions,ceilings[&f]);
        const auto base=nodes.size();
        nodes.resize(base+f.blocks.size());
        auto& root=nodes[id];
        root.function=&f;
        root.dependencies.push_back({base,1,&f.span});
        for (std::size_t i=0;i<f.blocks.size();++i) if (reached[i]) {
            const auto& block=f.blocks[i];
            auto& node=nodes[base+i];
            node.function=&f;
            node.block=&block;
            if (auto it=visits.total.find(i);it!=visits.total.end())
                root.dependencies.push_back({base+i,it->second,&block.exit.span});
            if (auto it=visits.per_entry.find(i);it!=visits.per_entry.end()) node.per_entry=it->second;
            node.bounded_by_parent=visits.at_most.contains(i);
            for (const auto& inst:block.instructions) {
                if (inst.op==Op::TaskGroup || !inst.task_callees.empty())
                    issues.push_back({"step-bound requires direct synchronous calls in "+f.name,inst.span});
                if (!is_call(inst.op)) continue;
                auto site=calls.find(&inst);
                if (site==calls.end()) {
                    issues.push_back({"unknown indirect call target in "+f.name,inst.span});
                    continue;
                }
                const auto first=node.dependencies.size();
                for (auto* target:site->second) {
                    const auto callee=ids.at(target->name);
                    node.dependencies.push_back({callee,1,&inst.span});
                    if (!nodes[callee].function) pending.push_back(callee);
                }
                node.dependencies[first].alternatives=site->second.size();
            }
            for (const auto& edge:block.exit.edges) if (!visits.total.contains(edge.target))
                node.dependencies.push_back({base+edge.target,1,&block.exit.span});
        }
    }

    // Iterative postorder keeps deep call chains off the host stack. A
    // residual cycle has no proven total, even if a local bound exists.
    std::vector<std::pair<std::size_t,std::size_t>> stack{{0,0}};
    nodes[0].state=Node::Active;
    while (!stack.empty()) {
        auto& [id,next]=stack.back();
        auto& node=nodes[id];
        if (next<node.dependencies.size()) {
            const auto& edge=node.dependencies[next++];
            auto& target=nodes[edge.target];
            if (target.state==Node::Unseen) {
                target.state=Node::Active;
                stack.emplace_back(edge.target,0);
            } else if (target.state==Node::Active) {
                const auto& name=target.function->name;
                if (!target.block) issues.push_back({"recursive call to "+name,*edge.site});
                else {
                    std::string reason="unknown loop visit bound";
                    if (target.per_entry) {
                        reason=target.bounded_by_parent?"total visits bounded by the enclosing loop":
                                                        "unknown number of loop entries";
                        reason+=" ("+std::to_string(*target.per_entry)+" visits per entry)";
                    }
                    issues.push_back({reason+" in "+name,target.block->exit.span});
                }
            }
            continue;
        }
        if (issues.empty()) {
            // Reserve UINT64_MAX, the runtime sentinel for unlimited steps.
            auto add=[&](std::uint64_t steps,std::uint64_t times,const Span& span) {
                if (times && steps>(UINT64_MAX-1-node.cost.steps)/times)
                    throw Diagnostic("E_STEP_BOUND","step bound exceeds the largest finite budget in "+
                                     node.function->name,span);
                node.cost.steps+=times*steps;
            };
            std::uint64_t suffix=0;
            for (std::size_t i=0;i<node.dependencies.size();) {
                const auto& edge=node.dependencies[i];
                const auto end=i+edge.alternatives;
                std::uint64_t charge=0;
                for (;i<end;++i) {
                    const auto& target=nodes[node.dependencies[i].target];
                    charge=std::max(charge,target.cost.steps);
                    node.cost.call_depth=std::max(node.cost.call_depth,target.cost.call_depth+(!target.block));
                }
                if (node.block && nodes[edge.target].block) suffix=std::max(suffix,charge);
                else add(charge,edge.times,*edge.site);
            }
            if (node.block) {
                add(node.block->instructions.size()+1,1,node.block->exit.span);
                add(suffix,1,node.block->exit.span);
            }
        }
        node.state=Node::Done;
        stack.pop_back();
    }
    if (!issues.empty()) {
        auto first=std::move(issues.front());
        issues.erase(issues.begin());
        throw Diagnostic("E_STEP_BOUND",std::move(first.label),std::move(first.span),std::move(issues));
    }
    return nodes.front().cost;
}

std::string step_graph(const VerifiedModule& module,std::string_view entry) {
    const auto code=native_graph(module,module.function(entry));
    const auto calls=detail::finite_calls(code);
    auto ceilings=argument_ceilings(code,calls);
    std::unordered_map<std::string_view,std::size_t> ids;
    for (auto* f:code.discovered) ids.emplace(f->name,ids.size());
    std::ostringstream out;
    for (const auto* f:code.discovered) {
        const auto& reached=code.blocks.at(f->name);
        out<<"function\t"<<ids.at(f->name)<<'\t'<<f->name<<'\n';
        const auto visits=detail::loop_visits(*f,code.definitions,ceilings[f]);
        for (std::size_t i=0;i<f->blocks.size();++i) if (reached[i]) {
            const auto& block=f->blocks[i];
            // consume() charges each instruction and the terminator once.
            // Retain repeated calls, including two calls in the same block.
            out<<"block\t"<<i<<'\t'<<block.instructions.size()+1<<'\t'<<block.exit.span.begin<<'\t';
            for (const auto& edge:block.exit.edges) out<<edge.target<<' ';
            out<<'\t';
            for (const auto& inst:block.instructions) {
                if (inst.op==Op::TaskGroup || !inst.task_callees.empty())
                    throw Diagnostic("E_ARGUMENT","step-graph requires direct synchronous calls",inst.span);
                if (!is_call(inst.op)) continue;
                auto site=calls.find(&inst);
                if (site==calls.end())
                    throw Diagnostic("E_ARGUMENT","unknown indirect call target in "+f->name,inst.span);
                for (std::size_t j=0;j<site->second.size();++j) {
                    if (j) out<<'|';
                    out<<ids.at(site->second[j]->name);
                }
                out<<' ';
            }
            out<<'\n';
            if (auto count=visits.total.find(i);count!=visits.total.end())
                out<<"visits\t"<<i<<'\t'<<count->second<<'\n';
            if (auto count=visits.per_entry.find(i);count!=visits.per_entry.end())
                out<<"visits_per_entry\t"<<i<<'\t'<<count->second<<'\n';
            if (auto parent=visits.at_most.find(i);parent!=visits.at_most.end())
                out<<"visits_le\t"<<i<<'\t'<<parent->second<<'\n';
        }
    }
    return out.str();
}

NativeIR emit_llvm_ir(const VerifiedModule& module,std::string_view entry,NativeOptions options) {
    auto generated=detail::prepare_native(module,entry,options);
    std::string text;
    llvm::raw_string_ostream out(text);
    generated.module->print(out,nullptr);
    return {generated.target->getTargetTriple().str(),std::move(generated.entry),out.str()};
}
std::vector<std::string> object_imports(const NativeObject& object) {
    llvm::StringRef bytes(reinterpret_cast<const char*>(object.object.data()),object.object.size());
    auto image=llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes,"syntrel"));
    if (!image) codegen_error(llvm::toString(image.takeError()));
    if (objects::freestanding(object.target)) {
        if (!llvm::isa<llvm::object::ELFObjectFileBase>(image->get()))
            throw Diagnostic("E_TARGET",object.target+" requires ELF");
        for (const auto& section:(*image)->sections())
            if (llvm::object::ELFSectionRef(section).getFlags() & llvm::ELF::SHF_TLS)
                throw Diagnostic("E_TARGET",object.target+" cannot use thread-local storage");
    }
    std::vector<std::string> imports;
    for (const auto& symbol:(*image)->symbols()) {
        auto flags=symbol.getFlags();
        if (!flags) codegen_error(llvm::toString(flags.takeError()));
        if (!(*flags & llvm::object::SymbolRef::SF_Undefined)) continue;
        auto name=symbol.getName();
        if (!name) codegen_error(llvm::toString(name.takeError()));
        imports.push_back(name->str());
    }
    std::sort(imports.begin(),imports.end());
    return imports;
}
// The RV64 entry uses no stack until even the largest emitted frame fits.
// a7 carries the caller's lower bound, then bottom + two frames. Reserve
// both caller and callee in case shrink-wrapping delays the caller prologue
// past the in-function sp read. Subtract first to avoid wrapping addresses.
static void bare_stack_entry(llvm::Module& module,const std::string& symbol) {
    auto* body=module.getFunction("syntrel_entry");
    if (!body || body->isDeclaration()) codegen_error("missing RV64 entry");
    for (const auto& fn:module) for (const auto& block:fn) for (const auto& inst:block)
        if (const auto* slot=llvm::dyn_cast<llvm::AllocaInst>(&inst))
            if (!slot->isStaticAlloca() || slot->getAlign()>llvm::Align(16))
                throw Diagnostic("E_TARGET","--stack-guard requires fixed RV64 stack frames");
    body->setName("lang.stack.body");
    body->setLinkage(llvm::GlobalValue::InternalLinkage);
    llvm::appendToCompilerUsed(module,{body});
    static_assert(SYNTREL_STACK_LIMIT==40);
    module.appendModuleInlineAsm(
        ".pushsection .lang_stack,\"a\",@progbits\n.balign 8\n.Lstack_window: .quad -1\n.popsection\n"
        ".text\n.balign 4\n.globl "+symbol+"\n.type "+symbol+",@function\n"+symbol+R"(:
    .option push
    .option norelax
    beqz a7, .Lstack_fail
    andi t0, sp, 15
    bnez t0, .Lstack_fail
    bltu sp, a7, .Lstack_fail
    sub t1, sp, a7
    lla t0, .Lstack_window
    ld t0, 0(t0)
    bltu t1, t0, .Lstack_fail
    sub t1, t1, t0
    bltu t1, t0, .Lstack_fail
    add a7, a7, t0
    add a7, a7, t0
    tail lang.stack.body
.Lstack_fail:
    li a0, 40
    ret
    .option pop
)" + ".size "+symbol+", .-"+symbol+"\n");
}
// Save names and edges after inlining, before code generation mutates IR.
struct StackNode {
    std::vector<std::string> calls;
    std::string_view issue;
};
using StackCalls=std::unordered_map<std::string,StackNode>;
static StackCalls guarded_calls(const llvm::Module& module) {
    StackCalls graph;
    for (const auto& fn:module) {
        if (fn.isDeclaration()) continue;
        auto& node=graph[fn.getName().str()];
        for (const auto& block:fn) for (const auto& inst:block) {
            const auto* call=llvm::dyn_cast<llvm::CallBase>(&inst);
            if (!call || call->isInlineAsm()) continue;
            auto* target=call->getCalledFunction();
            if (target && target->isIntrinsic()) continue;
            if (!target) node.issue="indirect call";
            else if (target->isDeclaration()) node.issue="external call";
            else node.calls.push_back(target->getName().str());
        }
    }
    return graph;
}
static NativeObject packed_object(const VerifiedModule& module,std::string_view entry,const NativeOptions& options,
                                  detail::ResultBuffer mode,std::string_view label={}) {
    auto generated=detail::prepare_native(module,entry,options,mode);
    std::string symbol;
    const bool bare_stack=mode==detail::ResultBuffer::BareStack;
    if (bare_stack) {
        symbol="syntrel_entry_stack";
        if (!label.empty()) symbol+="_as_"+std::string(label);
        bare_stack_entry(*generated.module,symbol);
    } else if (!label.empty()) {
        // Rename only the packed wrapper, after optimization and before target decoration.
        // Keep the ABI family in the name so a runtime change breaks stale links.
        const auto* abi=detail::native_entry_symbol(generated.entry);
        auto* wrapper=generated.module->getFunction(abi);
        if (!wrapper || wrapper->isDeclaration()) codegen_error("missing packed entry wrapper");
        symbol=std::string(abi)+"_as_"+std::string(label);
        if (generated.module->getNamedValue(symbol))
            throw Diagnostic("E_ABI","duplicate export symbol "+symbol,generated.entry.span);
        wrapper->setName(symbol);
        if (wrapper->getName()!=symbol) codegen_error("packed export symbol was changed");
    }
    uint64_t frame=0;
    auto graph=bare_stack?guarded_calls(*generated.module):StackCalls{};
    GuardedFrames guarded;
    auto bytes=object_bytes(generated,bare_stack?&frame:nullptr,0,bare_stack?&guarded:nullptr);
    NativeObject object{generated.target->getTargetTriple().str(),std::move(generated.entry),std::move(bytes),
                        std::move(symbol),frame,generated.removed_indices};
    object.removed_arithmetic=generated.removed_arithmetic;
    object.removed_shifts=generated.removed_shifts;
    object.stack_machine_depth=guarded.machine.depth;
    if (bare_stack) {
        auto ir=detail::stack_path<std::string>("lang.stack.body",
            [&](const std::string& fn,auto& out,uint64_t& size) -> std::string_view {
                auto it=graph.find(fn);
                if (it==graph.end()) return "unresolved call target";
                size=guarded.frames.size(fn);
                out=std::move(it->second.calls);
                return it->second.issue;
            },[](const std::string& name) { return name; });
        // Keep two full frames free even for checks left behind by inlining.
        auto peak=std::max(ir.bytes,guarded.machine.bytes);
        auto label=[&](const std::string& name) {
            if (name=="lang.stack.body") return std::string("ABI");
            auto source=generated.stack_names.find(name);
            return source==generated.stack_names.end()?name:source->second;
        };
        // Prefer a source-level cause when both stages failed.
        object.stack_path_from_ir=!ir.depth || (guarded.machine.depth && ir.bytes>guarded.machine.bytes);
        const auto& path=object.stack_path_from_ir?ir:guarded.machine;
        if (!path.depth || frame>(UINT64_MAX-peak)/2) {
            object.stack_unknown=path.depth?"guard reserve overflow":path.issue;
            for (const auto& name:path.symbols) object.stack_unknown_path.push_back(label(name));
        } else {
            object.stack_path_bytes=peak;
            object.stack_reserve_bytes=peak+2*frame;
            for (const auto& name:path.symbols)
                object.stack_path.push_back({label(name),guarded.frames.size(name),
                                             !guarded.frames.sizes.contains(name)});
        }
    }
    if (objects::freestanding(object.target)) {
        const auto imports=object_imports(object);
        if (!imports.empty()) throw Diagnostic("E_TARGET",object.target+" requires external symbol "+
            imports.front()+" in "+std::string(entry),module.function(entry).span);
    }
    return object;
}
NativeObject emit_object(const VerifiedModule& module,std::string_view entry,NativeOptions options) {
    return packed_object(module,entry,options,detail::ResultBuffer::Caller);
}
static void check_export_label(std::string_view label) {
    auto letter=[](char c){return (c>='a' && c<='z') || (c>='A' && c<='Z');};
    if (label.empty() || !letter(label.front()) || !std::ranges::all_of(label,[&](char c){
            return letter(c) || (c>='0' && c<='9') || c=='_';
        }))
        throw Diagnostic("E_ARGUMENT","--export expects an ASCII label matching [A-Za-z][A-Za-z0-9_]*");
}
NativeObject emit_stack_object(const VerifiedModule& module,std::string_view entry,NativeOptions options,
                               std::optional<std::string_view> label) {
    if (label) check_export_label(*label);
    return packed_object(module,entry,options,detail::ResultBuffer::BareStack,label.value_or(""));
}
NativeObject emit_named_object(const VerifiedModule& module,std::string_view entry,std::string_view label,
                               NativeOptions options) {
    check_export_label(label);
    return packed_object(module,entry,options,detail::ResultBuffer::Caller,label);
}
NativeObject detail::emit_guarded_object(const VerifiedModule& module,std::string_view entry,const NativeOptions& options) {
    return packed_object(module,entry,options,ResultBuffer::GuardedCaller);
}
std::vector<std::uint8_t> emit_library_probe(const VerifiedModule& module,std::span<const std::string_view> names,
                                             NativeOptions options) {
    auto generated=new_module(options);
    if (names.empty()) return {};
    std::vector<const Function*> roots;
    for (auto name:names) roots.push_back(&module.function(name));
    const auto code=native_graph(module,roots);
    Generator(*generated.context,*generated.module,code,options).library(roots);
    verify_llvm(*generated.module);
    optimize(*generated.module,*generated.target,options.optimization);
    auto bytes=object_bytes(generated);
    if (bytes.empty()) codegen_error("empty library object");
    return bytes;
}
NativeObject emit_component_object(const VerifiedModule& module,std::string_view name,ProcessSource source,bool trace) {
    const auto& root=module.function(name);
    if (root.implicit_script || root.capture_count)
        throw Diagnostic("E_COMPONENT_ABI","select a concrete named function for the component",root.span);
    NativeOptions options;
    options.process_limits.trace_calls=trace;
    auto generated=prepare(native_graph(module,root),root,options,false,source);
    auto bytes=object_bytes(generated);
    return {generated.target->getTargetTriple().str(),std::move(generated.entry),std::move(bytes)};
}
static ProcessObject process_artifact(detail::PreparedNative& generated,uint64_t other_frames=0) {
    auto bytes=object_bytes(generated,nullptr,other_frames);
    return {generated.target->getTargetTriple().str(),generated.entry.bigint_runtime,generated.entry.blob_runtime,
        generated.entry.list_runtime,generated.entry.io_runtime,std::move(bytes),generated.entry.float_runtime,generated.entry.files_runtime,generated.entry.capture_runtime,generated.entry.task_runtime,generated.entry.tcp_runtime};
}
ProcessObject emit_test_object(const VerifiedModule& module,std::span<const std::string_view> names,
                               NativeOptions options,ProcessSource source) {
    if (names.empty() || names.size()>UINT32_MAX) throw Diagnostic("E_TEST","invalid test suite size");
    std::vector<const Function*> roots;
    for (auto name:names) {
        const auto& fn=module.function(name);
        if (!fn.parameters.empty() || fn.capture_count || fn.result!=Type::unit() ||
            fn.implicit_script || fn.entry_attribute || (fn.inferred_effects & effect_io))
            throw Diagnostic("E_TEST","expected a Unit test without arguments or I/O",fn.span);
        roots.push_back(&fn);
    }
    const auto code=native_graph(module,roots);
    auto generated=new_module(options);
    generated.entry=Generator(*generated.context,*generated.module,code,*roots.front(),options,true,source)
        .run(detail::ResultBuffer::Caller,roots);
    verify_llvm(*generated.module);
    optimize(*generated.module,*generated.target,options.optimization);
    return process_artifact(generated);
}

detail::PreparedNative detail::prepare_standalone(const VerifiedModule& module,const NativeOptions& options,ProcessSource source) {
    const auto& root=module.entrypoint();
    return prepare(native_graph(module,root),root,options,true,source,
                           SYNTREL_BUNDLE_GENERIC,detail::ResultBuffer::Caller,true);
}
ProcessObject detail::emit_profiled_process(const VerifiedModule& module,const NativeOptions& options,ProcessSource source) {
    const auto& root=module.entrypoint();
    auto generated=prepare(native_graph(module,root),root,options,true,source,
                           SYNTREL_BUNDLE_GENERIC,ResultBuffer::ProfiledProcess,true);
    return process_artifact(generated);
}
ProcessObject emit_process_object(const VerifiedModule& module,NativeOptions options,ProcessSource source) {
    auto generated=detail::prepare_standalone(module,options,source);
    return process_artifact(generated);
}

namespace {
class ProfileConstants {
    llvm::Module& module_;
    llvm::LLVMContext& context_;
    llvm::IRBuilder<> builder_;
    llvm::StructType* text_type_;

    llvm::Constant* text(std::string_view value) {
        auto* bytes=llvm::ConstantDataArray::getString(context_,llvm::StringRef(value),false);
        auto* global=new llvm::GlobalVariable(module_,bytes->getType(),true,llvm::GlobalValue::PrivateLinkage,
                                              bytes,"bundle.text");
        return llvm::ConstantStruct::get(text_type_,{global,builder_.getInt64(value.size())});
    }
public:
    llvm::StructType* const type;
    explicit ProfileConstants(llvm::Module& module):module_(module),context_(module.getContext()),builder_(context_),
        text_type_(llvm::StructType::get(context_,{builder_.getPtrTy(),builder_.getInt64Ty()})),
        type(llvm::StructType::get(context_,{text_type_,text_type_})) {}
    llvm::Constant* profile(const ProcessProfile& item) {
        return llvm::ConstantStruct::get(type,{text(item.name),text(item.contract)});
    }
};
}
syntrel_bundle_cpu host_bundle_specialization() {
    llvm::Triple target(llvm::Triple::normalize(llvm::sys::getDefaultTargetTriple()));
    if (target.getArch()==llvm::Triple::aarch64) return SYNTREL_BUNDLE_ARM_CSSC;
    if (target.getArch()==llvm::Triple::x86_64 && target.isOSLinux()) return SYNTREL_BUNDLE_X86_V3;
    return SYNTREL_BUNDLE_GENERIC;
}
ProcessObject emit_process_component(const VerifiedModule& verified,const ProcessProfile& profile,ProcessSource source,
                                     syntrel_bundle_cpu cpu,bool trace) {
    NativeOptions options;
    options.process_limits.trace_calls=trace;
    return emit_process_component(verified,profile,source,cpu,options);
}
ProcessObject emit_process_component(const VerifiedModule& verified,const ProcessProfile& profile,ProcessSource source,
                                     syntrel_bundle_cpu cpu,const NativeOptions& options) {
    const auto& root=verified.entrypoint();
    auto generated=prepare(native_graph(verified,root),root,options,true,source,cpu);
    auto& module=*generated.module;
    auto* entry=module.getFunction("syntrel_process_entry");
    auto* metadata=module.getNamedGlobal("syntrel_process_info");
    entry->setName(SYNTREL_BUNDLE_ENTRY_SYMBOL);
    llvm::IRBuilder<> builder(*generated.context);
    ProfileConstants profiles(module);
    auto* type=llvm::StructType::get(*generated.context,{builder.getInt32Ty(),builder.getInt32Ty(),profiles.type,
                                                        metadata->getValueType()});
    auto* value=llvm::ConstantStruct::get(type,{builder.getInt32(sizeof(syntrel_bundle_info)),builder.getInt32(cpu),
                                               profiles.profile(profile),metadata->getInitializer()});
    new llvm::GlobalVariable(module,type,true,llvm::GlobalValue::ExternalLinkage,value,SYNTREL_BUNDLE_INFO_SYMBOL);
    metadata->eraseFromParent();
    verify_llvm(module);
    return process_artifact(generated);
}
ProcessObject emit_bundle_index(std::span<const ProcessProfile> profiles,syntrel_bundle_cpu cpu,const NativeOptions& options) {
    auto generated=new_module(options);
    const auto& limits=options.process_limits;
    auto& module=*generated.module;
    llvm::IRBuilder<> builder(*generated.context);
    ProfileConstants records(module);
    std::vector<llvm::Constant*> values;
    values.reserve(profiles.size());
    for (const auto& profile:profiles) values.push_back(records.profile(profile));
    auto* array=llvm::ArrayType::get(records.type,values.size());
    auto* table=new llvm::GlobalVariable(module,array,true,llvm::GlobalValue::PrivateLinkage,
                                         llvm::ConstantArray::get(array,values),"bundle.profiles");
    auto* type=llvm::StructType::get(*generated.context,{builder.getInt32Ty(),builder.getInt32Ty(),builder.getPtrTy()});
    auto* index=llvm::ConstantStruct::get(type,{builder.getInt32(values.size()),builder.getInt32(cpu),table});
    new llvm::GlobalVariable(module,type,true,llvm::GlobalValue::ExternalLinkage,index,"syntrel_bundle_profiles_v2");
    const uint32_t timeouts[]={limits.wall_ms,limits.output_timeout_ms};
    auto* policy=llvm::ConstantDataArray::get(*generated.context,timeouts);
    new llvm::GlobalVariable(module,policy->getType(),true,llvm::GlobalValue::ExternalLinkage,policy,"syntrel_bundle_timeouts_v1");
    verify_llvm(module);
    return process_artifact(generated);
}

// Lookup precedes even LLVMContext and TargetMachine creation for a body.
// The wrapper owns source coordinates and shared list descriptors.
static ProcessObjectBuild partitioned_process(const NativeGraph& code,
        const Function& root,const NativeOptions& options,ProcessSource source,
        std::shared_ptr<const ProcessObject> previous,std::array<uint8_t,32>& projection,bool profile) {
    auto generated=new_module(options);
    std::size_t reused=0;
    std::map<std::array<uint8_t,32>,std::shared_ptr<const FunctionObject>> index;
    if (previous) for (const auto& unit:previous->units) index.emplace(unit->key,unit);
    Partition plan;
    const auto abi=Generator(*generated.context,*generated.module,code,root,options,true).inventory_only();
    auto merged=abi;
    std::vector<std::shared_ptr<const FunctionObject>> units;
    units.reserve(code.ordered.size());
    for (const auto* fn:code.ordered) {
        auto local_abi=Generator(*generated.context,*generated.module,code,root,options,true)
            .body_requirements(*fn,abi);
        auto key=detail::NativeBodyKey{}.digest(*fn,local_abi,code.workers.contains(fn->name),
                                                code.blocks.at(fn->name),code.definitions);
        plan.bases.emplace_back(Partition::symbol(fn->name),static_cast<uint32_t>(merged.sites.size()));
        if (auto found=index.find(key);found!=index.end()) {
            const auto& unit=*found->second;
            for (const auto& type:unit.descriptors)
                plan.descriptors.try_emplace(Partition::descriptor(type),type);
            bool limited=options.failure_details && needs_list_notes(options.process_limits);
            replay_sites(code,*fn,unit,merged.sites,profile,profile || limited,options.failure_details);
            units.push_back(found->second);
            ++reused;
        } else {
            auto unit=std::make_shared<FunctionObject>();
            unit->key=key;
            Partition body;
            auto local=new_module(options);
            local.entry=Generator(*local.context,*local.module,code,root,options,true)
                .body(body,local_abi,*fn,*unit,profile);
            verify_llvm(*local.module);
            for (auto& [name,type]:body.descriptors) {
                plan.descriptors.try_emplace(name,type);
                unit->descriptors.push_back(std::move(type));
            }
            auto& sites=local.entry.sites;
            merged.sites.insert(merged.sites.end(),std::make_move_iterator(sites.begin()),std::make_move_iterator(sites.end()));
            optimize(*local.module,*local.target,options.optimization);
            unit->bytes=object_bytes(local,options.process_limits.call_depth==SIZE_MAX?&unit->stack_frame:nullptr);
            units.push_back(std::move(unit));
        }
        if (merged.sites.size()>std::numeric_limits<uint32_t>::max())
            codegen_error("too many diagnostic sites");
    }
    ProcessLocations locations(source);
    auto current=detail::NativeBodyKey{}.projection(merged,locations,options.process_limits);
    if (previous && !previous->object.empty() && previous->units==units && current==projection)
        return {std::move(previous),true,reused};
    projection=current;
    generated.entry=Generator(*generated.context,*generated.module,code,root,options,true,source)
        .projection(plan,std::move(merged),profile);
    verify_llvm(*generated.module);
    optimize(*generated.module,*generated.target,options.optimization);
    uint64_t largest=0;
    for (const auto& unit:units) largest=std::max(largest,unit->stack_frame);
    auto result=process_artifact(generated,largest);
    result.units=std::move(units);
    return {std::make_shared<const ProcessObject>(std::move(result)),false,reused};
}

struct ProcessObjectCache::Entry {
    bool profile{};
    struct Location {
        std::string file;
        uint64_t offset;
        std::pair<uint64_t,uint64_t> position;
    };
    std::shared_ptr<const ProcessObject> artifact;
    NativeOptions options;
    std::string root;
    std::vector<Function> functions;
    std::vector<Location> locations;
    std::array<uint8_t,32> projection{};
    std::size_t bytes{};

    static void charge_unit(detail::MIRCharge& charge,const FunctionObject& unit) {
        charge.add(sizeof(FunctionObject));
        charge.capacity(unit.bytes);
        charge.capacity(unit.callee_sites);
        charge.capacity(unit.descriptors);
        for (const auto& type:unit.descriptors) charge.type(type);
    }
    static detail::MIRCharge base_charge(const ProcessObject& artifact,const NativeOptions& options,const std::string& root,
                                         std::size_t budget) {
        detail::MIRCharge charge(budget);
        charge.add(sizeof(Entry)+sizeof(ProcessObject));
        charge.string(root);
        charge.string(options.target);
        charge.string(artifact.target);
        charge.capacity(artifact.object);
        charge.capacity(artifact.units);
        for (const auto& unit:artifact.units) {
            charge_unit(charge,*unit);
            if (charge.over_budget()) break;
        }
        return charge;
    }
    std::size_t charge(std::size_t budget) const {
        auto charge=base_charge(*artifact,options,root,budget);
        charge.capacity(functions);
        for (const auto& fn:functions) charge.function(fn);
        charge.capacity(locations);
        for (const auto& location:locations) charge.string(location.file);
        return charge.total();
    }
};

ProcessObjectCache::ProcessObjectCache(std::size_t byte_budget,bool separate_functions)
    :byte_budget_(byte_budget),separate_functions_(separate_functions) {}
ProcessObjectCache::~ProcessObjectCache()=default;
void ProcessObjectCache::clear() {entry_.reset();}
std::size_t ProcessObjectCache::charged_bytes() const {return entry_?entry_->bytes:0;}

void ProcessObjectCache::trim_to(std::size_t bytes) {
    if (!entry_ || entry_->bytes<=bytes) return;
    if (!separate_functions_ || bytes<sizeof(Entry)+sizeof(ProcessObject)) {
        clear();
        return;
    }
    // A partial snapshot is only a lookup table. Never mutate the artifact
    // held by the linker or return the partial snapshot as a complete hit.
    auto current=std::move(entry_);
    auto retained=std::make_shared<ProcessObject>();
    auto base=Entry::base_charge(*retained,current->options,current->root,bytes);
    if (base.total()>=bytes) return;
    auto available=bytes-base.total();
    const auto& units=current->artifact->units;
    std::vector<std::pair<std::size_t,std::size_t>> costs;
    for (std::size_t i=0;i<units.size();++i) {
        detail::MIRCharge cost(available);
        cost.add(sizeof(units[i]));
        Entry::charge_unit(cost,*units[i]);
        if (!cost.over_budget()) costs.emplace_back(cost.total(),i);
    }
    std::sort(costs.begin(),costs.end());
    std::size_t count=0;
    for (const auto& item:costs) {
        if (item.first>available) break;
        available-=item.first;
        ++count;
    }
    if (!count) return;
    retained->units.reserve(count);
    for (std::size_t i=0;i<count;++i) retained->units.push_back(units[costs[i].second]);
    current->artifact=std::move(retained);
    current->bytes=current->charge(bytes);
    if (current->bytes<=bytes) entry_=std::move(current);
}

ProcessObjectBuild ProcessObjectCache::compile(const VerifiedModule& module,NativeOptions options,ProcessSource source) {
    return compile(module,std::move(options),source,false);
}
ProcessObjectBuild ProcessObjectCache::compile(const VerifiedModule& module,NativeOptions options,ProcessSource source,bool profile) {
    if (entry_ && entry_->profile!=profile) clear();
    if (!byte_budget_ && !separate_functions_) {
        auto object=profile?detail::emit_profiled_process(module,options,source):emit_process_object(module,options,source);
        return {std::make_shared<const ProcessObject>(std::move(object)),false};
    }
    const auto& root=module.entrypoint();
    const auto code=native_graph(module,root);
    if (separate_functions_) {
        auto candidate=std::make_unique<Entry>();
        candidate->profile=profile;
        candidate->root=root.name;
        candidate->options=options;
        // The execution policy belongs to the wrapper. Other options can
        // change machine code or the target ABI and invalidate all bodies.
        auto body_options=options;
        if (entry_) body_options.process_limits=entry_->options.process_limits;
        // Tracing and enabling/disabling step checks change function bodies.
        // Changes between two finite budgets only affect the wrapper.
        body_options.process_limits.trace_calls=options.process_limits.trace_calls;
        if ((body_options.process_limits.call_depth==SIZE_MAX)!=(options.process_limits.call_depth==SIZE_MAX))
            body_options.process_limits.call_depth=options.process_limits.call_depth;
        if ((body_options.process_limits.steps==UINT64_MAX)!=(options.process_limits.steps==UINT64_MAX))
            body_options.process_limits.steps=options.process_limits.steps;
        if (entry_ && entry_->options==body_options) {
            candidate->artifact=entry_->artifact;
            candidate->projection=entry_->projection;
        }
        auto built=partitioned_process(code,root,options,source,candidate->artifact,candidate->projection,profile);
        if (!built.reused) {
            candidate->artifact=built.artifact;
            candidate->bytes=candidate->charge(byte_budget_);
            entry_=std::move(candidate);
            trim_to(byte_budget_);
        }
        return built;
    }
    ProcessLocations locations(source);
    if (entry_ && entry_->options==options && entry_->root==root.name &&
        std::equal(entry_->functions.begin(),entry_->functions.end(),code.ordered.begin(),code.ordered.end(),
                   [](const Function& old,const Function* current){return old==*current;}) &&
        std::all_of(entry_->locations.begin(),entry_->locations.end(),[&](const auto& site) {
            return locations.at(site.file,site.offset)==site.position;
        }))
        return {entry_->artifact,true,entry_->artifact->units.size()};

    auto generated=prepare(code,root,options,true,source,SYNTREL_BUNDLE_GENERIC,
                           profile?detail::ResultBuffer::ProfiledProcess:detail::ResultBuffer::Caller);
    auto artifact=std::make_shared<const ProcessObject>(process_artifact(generated));
    auto charge=Entry::base_charge(*artifact,options,root.name,byte_budget_);
    charge.objects<Function>(code.ordered.size());
    charge.objects<Entry::Location>(generated.entry.sites.size());
    charge.add(sizeof(Entry::Location)); // entry span used for launcher diagnostics
    charge.string(generated.entry.span.file);
    for (const auto& site:generated.entry.sites) {
        charge.string(site.span.file);
        charge.objects<Entry::Location>(site.list_notes.size());
        for (const auto& use:site.list_notes) charge.string(use.span.file);
    }
    for (const auto* fn:code.ordered) {
        if (charge.total()>byte_budget_) return {std::move(artifact),false};
        charge.function(*fn);
    }
    if (charge.total()>byte_budget_) return {std::move(artifact),false};

    auto candidate=std::make_unique<Entry>();
    candidate->profile=profile;
    candidate->artifact=artifact;
    candidate->options=options;
    candidate->root=root.name;
    candidate->functions.reserve(code.ordered.size());
    for (const auto* fn:code.ordered) candidate->functions.push_back(*fn);
    candidate->locations.reserve(generated.entry.sites.size()+1);
    auto remember=[&](const Span& span) {
        candidate->locations.push_back({span.file,span.begin,locations.at(span.file,span.begin)});
    };
    for (const auto& site:generated.entry.sites) {
        remember(site.span);
        for (const auto& use:site.list_notes) remember(use.span);
    }
    remember(generated.entry.span);
    candidate->bytes=candidate->charge(byte_budget_);
    if (candidate->bytes>byte_budget_) return {std::move(artifact),false};
    entry_=std::move(candidate);
    return {std::move(artifact),false};
}
} // namespace lang
