#pragma once
#include "native_call.hpp"
#include <array>
#include <ostream>

namespace lang::objects {
struct Target {
    std::string_view name, triple;
};

// Baselines for the packed ABI. The host application's deployment target
// must match or exceed the object minimum, including the simulator variant.
inline constexpr std::string_view bare_riscv="riscv64-unknown-none-elf";
inline constexpr std::string_view virt_riscv="riscv64-virt-none-elf";
inline bool freestanding(std::string_view triple) {
    return triple==bare_riscv || triple==virt_riscv;
}
inline constexpr Target targets[] = {
#ifdef SYNTREL_LLVM_WEBASSEMBLY
    {"js-wasm", "wasm32-unknown-unknown"},
    {"wasip1-wasm", "wasm32-unknown-wasi"},
#endif
    // Freestanding ELF inputs to the Plan 9 executable builder.
    {"plan9-386", "i686-unknown-plan9"},
    {"plan9-x64", "x86_64-unknown-plan9"},
#ifdef SYNTREL_LLVM_ARM
    {"plan9-arm", "armv7-unknown-plan9-eabi"},
#endif
    {"macos-arm64", "arm64-apple-macosx11.0"},
    {"macos-x64", "x86_64-apple-macosx11.0"},
    {"linux-386", "i686-unknown-linux-gnu"},
#ifdef SYNTREL_LLVM_SYSTEMZ
    {"linux-s390x", "s390x-unknown-linux-gnu"},
#endif
    {"linux-arm64", "aarch64-unknown-linux-gnu"},
    {"linux-x64", "x86_64-unknown-linux-gnu"},
#ifdef SYNTREL_LLVM_ARM
    {"linux-arm", "armv7-unknown-linux-gnueabihf"},
    {"android-arm", "armv7-unknown-linux-android24"},
#endif
#ifdef SYNTREL_LLVM_MIPS
    {"linux-mips64le", "mips64el-unknown-linux-gnuabi64"},
    {"linux-mips64", "mips64-unknown-linux-gnuabi64"},
    {"linux-mipsle", "mipsel-unknown-linux-gnu"},
    {"linux-mips", "mips-unknown-linux-gnu"},
#endif
#ifdef SYNTREL_LLVM_RISCV
    {"riscv64-none", bare_riscv},
    {"riscv64-virt", virt_riscv},
    {"linux-riscv64", "riscv64-unknown-linux-gnu"},
#endif
#ifdef SYNTREL_LLVM_LOONGARCH
    {"linux-loong64", "loongarch64-unknown-linux-gnu"},
#endif
#ifdef SYNTREL_LLVM_POWERPC
    {"aix-ppc64", "powerpc64-ibm-aix7.2.0.0"},
    {"linux-ppc64", "powerpc64-unknown-linux-musl"},
    {"linux-ppc64le", "powerpc64le-unknown-linux-gnu"},
#endif
    // LLVM uses the Solaris OS family for illumos as well.
    {"illumos-x64", "x86_64-unknown-solaris"},
    {"solaris-x64", "x86_64-unknown-solaris2.11"},
    {"dragonfly-x64", "x86_64-unknown-dragonfly"},
    {"freebsd-386", "i686-unknown-freebsd"},
    {"freebsd-x64", "x86_64-unknown-freebsd"},
    {"freebsd-arm64", "aarch64-unknown-freebsd"},
    {"netbsd-386", "i686-unknown-netbsd"},
    {"netbsd-x64", "x86_64-unknown-netbsd"},
    {"netbsd-arm64", "aarch64-unknown-netbsd"},
    {"openbsd-386", "i686-unknown-openbsd"},
    {"openbsd-x64", "x86_64-unknown-openbsd"},
    {"openbsd-arm64", "aarch64-unknown-openbsd"},
#ifdef SYNTREL_LLVM_ARM
    {"freebsd-arm", "armv7-unknown-freebsd-gnueabihf"},
    {"netbsd-arm", "armv7-unknown-netbsd-eabihf"},
    {"openbsd-arm", "armv7-unknown-openbsd"},
#endif
#ifdef SYNTREL_LLVM_POWERPC
    {"openbsd-ppc64", "powerpc64-unknown-openbsd"},
#endif
#ifdef SYNTREL_LLVM_RISCV
    {"openbsd-riscv64", "riscv64-unknown-openbsd"},
#endif
    {"windows-arm64", "aarch64-pc-windows-msvc"},
    {"windows-x64", "x86_64-pc-windows-msvc"},
    {"windows-386", "i686-w64-windows-gnu"},
    {"windows-arm64-gnu", "aarch64-w64-windows-gnu"},
    {"windows-x64-gnu", "x86_64-w64-windows-gnu"},
    {"android-386", "i686-linux-android24"},
    {"android-arm64", "aarch64-linux-android24"},
    {"android-x64", "x86_64-linux-android24"},
    {"ios-arm64", "arm64-apple-ios15.0"},
    {"ios-simulator-arm64", "arm64-apple-ios15.0-simulator"},
    {"ios-simulator-x64", "x86_64-apple-ios15.0-simulator"},
};

inline std::string resolve(std::string_view name) {
    for (auto target:targets)
        if (target.name==name) return std::string(target.triple);
    return std::string(name);
}

// Standalone PE builds use Zig's MinGW runtime. Keep MSVC object profiles intact.
inline std::string resolve_process(std::string_view name) {
    if (name=="windows-x64") name="windows-x64-gnu";
    if (name=="windows-arm64") name="windows-arm64-gnu";
    return resolve(name);
}

inline auto runtimes(const NativeEntry& e) {
    return std::array<std::pair<bool,const char*>,9>{{
        {e.bigint_runtime,"bigint"}, {e.blob_runtime,"blob"}, {e.list_runtime,"list"},
        {e.float_runtime,"float"}, {e.io_runtime,"console"}, {e.files_runtime,"files"},
        {e.capture_runtime,"capture"}, {e.task_runtime,"tasks"}, {e.tcp_runtime,"tcp"}}};
}

inline void report(std::ostream& out,const NativeObject& object) {
    const auto& e=object.entry;
    const auto* abi=object.stack_frame_bytes?"syntrel_entry_stack":detail::native_entry_symbol(e);
    out<<"target\t"<<object.target<<"\nentry\t";
    if (object.export_symbol.empty()) out<<abi;
    else out<<object.export_symbol<<"\nabi\t"<<abi;
    out<<"\nobject_bytes\t"<<object.object.size()<<'\n';
    if (object.removed_arithmetic) out<<"arithmetic_checks_elided\t"<<object.removed_arithmetic<<'\n';
    if (object.removed_shifts) out<<"shift_checks_elided\t"<<object.removed_shifts<<'\n';
    if (object.removed_indices) out<<"array_checks_elided\t"<<object.removed_indices<<'\n';
    if (object.stack_frame_bytes) out<<"stack_frame_bytes\t"<<object.stack_frame_bytes<<'\n';
    if (object.stack_machine_depth) out<<"stack_machine_depth\t"<<object.stack_machine_depth<<'\n';
    if (object.stack_path_bytes) out<<"stack_path_bytes\t"<<object.stack_path_bytes<<'\n';
    auto print_name=[&](std::string_view name) {
        for (unsigned char c:name) out.put(c<32 || c==127?'?':char(c));
    };
    if (!object.stack_unknown.empty()) {
        out<<"stack_unknown\t"<<object.stack_unknown
           <<"\nstack_unknown_origin\t"<<(object.stack_path_from_ir?"ir":"object")<<'\n';
        if (!object.stack_unknown_path.empty()) {
            out<<"stack_unknown_path\t";
            for (const auto& name:object.stack_unknown_path) {
                if (&name!=&object.stack_unknown_path.front()) out<<" -> ";
                print_name(name);
            }
            out<<'\n';
        }
    }
    if (!object.stack_path.empty()) {
        out<<"stack_path_origin\t"<<(object.stack_path_from_ir?"ir":"object")<<"\nstack_path\t";
        for (const auto& frame:object.stack_path) {
            if (&frame!=&object.stack_path.front()) out<<" -> ";
            print_name(frame.function);
            out<<" ("<<frame.bytes<<(frame.estimated?" B max)":" B)");
        }
        out<<'\n';
    }
    if (object.stack_reserve_bytes) out<<"stack_reserve_bytes\t"<<object.stack_reserve_bytes<<'\n';
    for (const auto& [needed,name]:runtimes(e))
        if (needed) out<<"runtime\t"<<name<<'\n';
    for (const auto& symbol:object_imports(object)) out<<"undefined\t"<<symbol<<'\n';
}
} // namespace lang::objects
