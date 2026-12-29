#include "xcframework.hpp"
#include "object_targets.hpp"
#include "lang/native_abi.h"
#include <llvm/Support/Program.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace lang::detail {
namespace fs=std::filesystem;
#ifdef __APPLE__
namespace {
void write_file(const fs::path& path,std::string_view bytes) {
    std::ofstream out(path,std::ios::binary);
    out.write(bytes.data(),bytes.size());
    out.close();
    if (!out) throw Diagnostic("E_IO","cannot write "+path.string());
}

void run(const std::vector<std::string>& args) {
    std::vector<llvm::StringRef> refs(args.begin(),args.end());
    if (llvm::sys::ExecuteAndWait(args.front(),refs,std::nullopt,{std::nullopt,llvm::StringRef(),std::nullopt}))
        throw Diagnostic("E_LINK","iOS build failed in "+args.front());
}

void slice(const VerifiedModule& module,std::string_view entry,const fs::path& kit,
           const fs::path& work,const std::string& name,const char* profile,const fs::path& library) {
    NativeOptions options;
    options.target=objects::resolve(profile);
    const auto artifact=emit_guarded_object(module,entry,options);
    const auto& abi=artifact.entry;
    if (abi.io_runtime || abi.files_runtime || abi.task_runtime || abi.capture_runtime || abi.tcp_runtime)
        throw Diagnostic("E_TARGET","iOS framework entry cannot use console, files, tasks, processes or TCP");
    const auto object=work/"entry.o";
    write_file(object,{reinterpret_cast<const char*>(artifact.object.data()),artifact.object.size()});
    const auto sdk=artifact.target.ends_with("-simulator")?"iphonesimulator":"iphoneos";
    std::vector<std::string> args{"/usr/bin/xcrun","--sdk",sdk,"clang++","-target",artifact.target,
        "-std=c++20","-Os","-dynamiclib","-fapplication-extension","-Wl,-dead_strip",
        "-Wl,-install_name,@rpath/"+name+".framework/"+name,
        "-Wl,-exported_symbol,_"+name+"_call","-Wl,-exported_symbol,_"+name+"_limited",
        "-DSYN_CALL="+name+"_call","-DSYN_LIMITED="+name+"_limited","-I"+(kit/"include").string(),
        object.string(),"-o",library.string()};
    auto source=[&](const char* file){args.push_back((kit/"runtime"/file).string());};
    source("ios_entry.cpp");
    if (abi.bigint_runtime) {args.emplace_back("-DSYN_BIG"); source("bigint.cpp");}
    if (abi.blob_runtime) {args.emplace_back("-DSYN_BLOB"); source("blob.cpp");}
    if (abi.list_runtime) {args.emplace_back("-DSYN_LIST"); source("list.cpp"); source("list_wire.cpp");}
    if (abi.float_runtime) {source("float.cpp"); source("float_power.cpp"); source("float_text.cpp");}
    run(args);
}

void metadata(const fs::path& dir,const std::string& name,bool simulator) {
    fs::create_directories(dir/"Headers");
    fs::create_directories(dir/"Modules");
    std::ostringstream header;
    header<<"#pragma once\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
          <<"enum { "<<name<<"_OK = "<<SYNTREL_OK<<", "<<name<<"_OVERFLOW = "<<SYNTREL_OVERFLOW
          <<", "<<name<<"_STEP_LIMIT = "<<SYNTREL_STEP_LIMIT<<", "<<name<<"_DEPTH_LIMIT = "<<SYNTREL_DEPTH_LIMIT
          <<", "<<name<<"_BAD_ARGUMENT = "<<SYNTREL_BAD_ARGUMENT<<", "<<name<<"_OUTPUT_SIZE = "<<SYNTREL_OUTPUT_SIZE
          <<", "<<name<<"_STACK_LIMIT = "<<SYNTREL_STACK_LIMIT<<" };\n"
          <<"/* Disjoint buffers, packed little-endian values. Output unchanged on error. */\n";
    for (bool limited:{false,true}) {
        header<<"int32_t "<<name<<(limited?"_limited":"_call")
              <<"(const uint8_t *input, uint64_t size, uint8_t *output, uint64_t capacity, "
              <<(limited?"uint64_t steps, uint64_t depth, ":"")<<"uint32_t *site);\n";
    }
    header<<"#ifdef __cplusplus\n}\n#endif\n";
    write_file(dir/"Headers"/(name+".h"),header.str());
    write_file(dir/"Modules/module.modulemap","framework module "+name+" {\n  umbrella header \""+name+".h\"\n  export *\n}\n");
    auto identifier=name;
    std::ranges::replace(identifier,'_','-');
    write_file(dir/"Info.plist","<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>\n"
        "<key>CFBundleExecutable</key><string>"+name+"</string>\n"
        "<key>CFBundleIdentifier</key><string>org.syntrel."+identifier+"</string>\n"
        "<key>CFBundleName</key><string>"+name+"</string>\n"
        "<key>CFBundlePackageType</key><string>FMWK</string>\n"
        "<key>CFBundleVersion</key><string>1</string>\n"
        "<key>CFBundleShortVersionString</key><string>1.0</string>\n"
        "<key>MinimumOSVersion</key><string>15.0</string>\n"
        "<key>CFBundleSupportedPlatforms</key><array><string>"+(simulator?"iPhoneSimulator":"iPhoneOS")+
        "</string></array>\n</dict></plist>\n");
}
}
#endif

void package_ios(const VerifiedModule& module,std::string_view entry,const fs::path& kit,
                 const fs::path& work,const fs::path& output) {
    const auto name=output.stem().string();
    auto letter=[](char c){return (c>='a' && c<='z') || (c>='A' && c<='Z');};
    if (output.extension()!=".xcframework" || name.empty() || !letter(name.front()) ||
        !std::ranges::all_of(name,[&](char c){return letter(c) || c=='_' || (c>='0' && c<='9');}))
        throw Diagnostic("E_ARGUMENT","expected Name.xcframework with an ASCII letter followed by letters, digits or underscores");
    if (fs::exists(fs::symlink_status(output)))
        throw Diagnostic("E_IO","XCFramework destination already exists");
#ifdef __APPLE__
    const auto device=work/"device"/(name+".framework"),sim=work/"simulator"/(name+".framework");
    metadata(device,name,false);
    metadata(sim,name,true);
    slice(module,entry,kit,work,name,"ios-arm64",device/name);
    slice(module,entry,kit,work,name,"ios-simulator-arm64",work/"arm64");
    slice(module,entry,kit,work,name,"ios-simulator-x64",work/"x64");
    run({"/usr/bin/lipo","-create",(work/"arm64").string(),(work/"x64").string(),"-output",(sim/name).string()});
    const auto result=work/output.filename();
    run({"/usr/bin/xcodebuild","-create-xcframework","-framework",device.string(),
         "-framework",sim.string(),"-output",result.string()});
    if (::renamex_np(result.c_str(),output.c_str(),RENAME_EXCL))
        throw Diagnostic("E_IO","cannot publish "+output.string());
#else
    (void)module; (void)entry; (void)kit; (void)work;
    throw Diagnostic("E_TOOLCHAIN","building an iOS XCFramework requires macOS and Xcode");
#endif
}
}
