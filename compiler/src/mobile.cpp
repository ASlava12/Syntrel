#include "mobile.hpp"
#include "object_targets.hpp"
#include "lang/native_abi.h"
#include <llvm/Support/Program.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace lang::detail {
namespace fs=std::filesystem;
// Prefer an explicitly selected NDK. Never silently substitute the host
// compiler or a different installed version when that selection is invalid.
std::string android_driver(const llvm::Triple& target) {
    std::string name;
    switch (target.getArch()) {
    case llvm::Triple::x86: name="i686-linux-android"; break;
    case llvm::Triple::x86_64: name="x86_64-linux-android"; break;
    case llvm::Triple::arm: name="armv7a-linux-androideabi"; break;
    case llvm::Triple::aarch64: name="aarch64-linux-android"; break;
    default: throw Diagnostic("E_TARGET","unsupported Android architecture: "+target.str());
    }
    name+="24-clang++";
    for (auto key:{"ANDROID_NDK_HOME","ANDROID_NDK_ROOT"}) {
        const char* root=std::getenv(key);
        if (!root || !*root) continue;
#ifdef __APPLE__
        constexpr auto host="darwin-x86_64";
#else
        constexpr auto host="linux-x86_64";
#endif
        auto path=fs::path(root)/"toolchains/llvm/prebuilt"/host/"bin"/name;
        std::error_code ec;
        if (!fs::is_regular_file(path,ec) || !llvm::sys::fs::can_execute(path.string()))
            throw Diagnostic("E_TOOLCHAIN",std::string(key)+" does not provide "+path.string());
        return path.string();
    }
    if (auto driver=llvm::sys::findProgramByName(name)) return *driver;
    throw Diagnostic("E_TOOLCHAIN","set ANDROID_NDK_HOME or put "+name+" on PATH");
}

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
        throw Diagnostic("E_LINK","mobile build failed in "+args.front());
}

NativeEntry slice(const VerifiedModule& module,std::string_view entry,const fs::path& kit,
           const fs::path& work,const std::string& name,const char* profile,const fs::path& library) {
    NativeOptions options;
    options.target=objects::resolve(profile);
    auto artifact=emit_guarded_object(module,entry,options);
    const auto& abi=artifact.entry;
    if (abi.io_runtime || abi.files_runtime || abi.task_runtime || abi.capture_runtime || abi.tcp_runtime)
        throw Diagnostic("E_TARGET","mobile library entry cannot use console, files, tasks, processes or TCP");
    const auto object=work/"entry.o";
    write_file(object,{reinterpret_cast<const char*>(artifact.object.data()),artifact.object.size()});
    const llvm::Triple triple(artifact.target);
    std::vector<std::string> args;
    if (triple.isAndroid()) {
        std::string escaped;
        for (char c:name) {
            escaped+=c;
            if (c=='_') escaped+='1'; // JNI mangling
        }
        const auto prefix="Java_org_syntrel_"+escaped+"_";
        const auto exports=work/"exports.map";
        write_file(exports,"{ global: "+prefix+"call; "+prefix+"limited; local: *; };\n");
        args={android_driver(triple),"-std=c++20","-Os","-shared","-Wl,--strip-all","-fPIC","-static-libstdc++",
              "-ffunction-sections","-fdata-sections","-Wl,--gc-sections","-Wl,-z,defs",
              "-Wl,-z,max-page-size=16384","-Wl,-soname,"+library.filename().string(),
              "-Xlinker","--version-script="+exports.string(),"-DSYN_CALL=syn_call",
              "-DSYN_LIMITED=syn_limited","-DSYN_JNI_CALL="+prefix+"call",
              "-DSYN_JNI_LIMITED="+prefix+"limited",(kit/"runtime/android_entry.cpp").string()};
    } else {
        const auto sdk=artifact.target.ends_with("-simulator")?"iphonesimulator":"iphoneos";
        args={"/usr/bin/xcrun","--sdk",sdk,"clang++","-target",artifact.target,
              "-std=c++20","-Os","-dynamiclib","-fapplication-extension","-Wl,-dead_strip",
              "-Wl,-install_name,@rpath/"+name+".framework/"+name,
              "-Wl,-exported_symbol,_"+name+"_call","-Wl,-exported_symbol,_"+name+"_limited",
              "-DSYN_CALL="+name+"_call","-DSYN_LIMITED="+name+"_limited"};
        if (const auto binding=objc_binding(abi,name); !binding.name.empty()) {
            write_file(work/"binding.h","#include <stdint.h>\nint32_t "+name+
                       "_call(const uint8_t * _Nullable, uint64_t, uint8_t * _Nullable, uint64_t, uint32_t * _Nullable);\n"+binding.header);
            write_file(work/"binding.m",binding.body);
            const auto wrapper=(work/"binding.o").string();
            run({"/usr/bin/xcrun","--sdk",sdk,"clang","-target",artifact.target,"-Os","-fobjc-arc",
                 "-fapplication-extension","-c",(work/"binding.m").string(),"-o",wrapper});
            args.insert(args.end(),{wrapper,"-framework","Foundation",
                "-Wl,-exported_symbol,_OBJC_CLASS_$_"+binding.name,
                "-Wl,-exported_symbol,_OBJC_METACLASS_$_"+binding.name});
            for (const auto& item:binding.items)
                args.insert(args.end(),{"-Wl,-exported_symbol,_OBJC_CLASS_$_"+item,
                    "-Wl,-exported_symbol,_OBJC_METACLASS_$_"+item});
        }
    }
    args.insert(args.end(),{"-I"+(kit/"include").string(),object.string(),"-o",library.string()});
    auto source=[&](const char* file){args.push_back((kit/"runtime"/file).string());};
    source("mobile_entry.cpp");
    if (abi.bigint_runtime) {args.emplace_back("-DSYN_BIG"); source("bigint.cpp");}
    if (abi.blob_runtime) {args.emplace_back("-DSYN_BLOB"); source("blob.cpp");}
    if (abi.list_runtime) {args.emplace_back("-DSYN_LIST"); source("list.cpp"); source("list_wire.cpp");}
    if (abi.float_runtime) {source("float.cpp"); source("float_power.cpp"); source("float_text.cpp");}
    run(args);
    return std::move(artifact.entry);
}

void package_android(const VerifiedModule& module,std::string_view entry,const fs::path& kit,
                     const fs::path& work,const fs::path& output,const std::string& name) {
    const auto javac=llvm::sys::findProgramByName("javac"),jar=llvm::sys::findProgramByName("jar");
    if (!javac || !jar) throw Diagnostic("E_TOOLCHAIN","Android AAR requires javac and jar on PATH");
    const auto root=work/"aar",classes=work/"classes",source=work/(name+".java");
    fs::create_directories(root);
    fs::create_directories(classes);
    NativeEntry abi;
    for (auto [profile,folder]:{std::pair{"android-arm64","arm64-v8a"},std::pair{"android-x64","x86_64"},
                             std::pair{"android-386","x86"},std::pair{"android-arm","armeabi-v7a"}}) {
        if (objects::resolve(profile)==profile)
            throw Diagnostic("E_TARGET","Android AAR requires LLVM support for ARM, AArch64 and X86");
        auto dir=root/"jni"/folder;
        fs::create_directories(dir);
        abi=slice(module,entry,kit,work,name,profile,dir/("libsyntrel_"+name+".so"));
    }
    std::ostringstream java;
    java<<"package org.syntrel;\npublic final class "<<name<<" {\n"
        <<"  private "<<name<<"() {}\n"
        <<"  static { java.lang.System.loadLibrary(\"syntrel_"<<name<<"\"); }\n"
        <<"  public static final int OK="<<SYNTREL_OK<<", OVERFLOW="<<SYNTREL_OVERFLOW
        <<", STEP_LIMIT="<<SYNTREL_STEP_LIMIT<<", DEPTH_LIMIT="<<SYNTREL_DEPTH_LIMIT
        <<", BAD_ARGUMENT="<<SYNTREL_BAD_ARGUMENT<<", OUTPUT_SIZE="<<SYNTREL_OUTPUT_SIZE
        <<", LIST_MEMORY="<<SYNTREL_LIST_MEMORY<<", STACK_LIMIT="<<SYNTREL_STACK_LIMIT<<";\n"
        <<"  public static native int call(byte[] input, byte[] output);\n"
        <<"  public static native int limited(byte[] input, byte[] output, long steps, long depth, int[] site);\n"
        <<java_binding(abi,name)<<"}\n";
    write_file(source,java.str());
    write_file(root/"AndroidManifest.xml",
        "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" package=\"org.syntrel.generated."+name+"\">"
        "<uses-sdk android:minSdkVersion=\"24\"/></manifest>\n");
    write_file(root/"proguard.txt","-keep class org.syntrel."+name+" { *; }\n");
    write_file(root/"R.txt","");
    run({*javac,"--release","8","-Xlint:-options","-proc:none","-d",classes.string(),source.string()});
    run({*jar,"cMf",(root/"classes.jar").string(),"-C",classes.string(),"."});
    const auto archive=work/"library.aar";
    run({*jar,"cMf",archive.string(),"-C",root.string(),"."});
    std::error_code ec;
    fs::rename(archive,output,ec);
    if (ec) throw Diagnostic("E_IO","cannot publish Android AAR: "+ec.message());
}

#ifdef __APPLE__
void metadata(const fs::path& dir,const std::string& name,bool simulator,const NativeEntry& abi) {
    fs::create_directories(dir/"Headers");
    fs::create_directories(dir/"Modules");
    std::ostringstream header;
    header<<"#pragma once\n#include <stdbool.h>\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
          <<"enum { "<<name<<"_OK = "<<SYNTREL_OK<<", "<<name<<"_OVERFLOW = "<<SYNTREL_OVERFLOW
          <<", "<<name<<"_STEP_LIMIT = "<<SYNTREL_STEP_LIMIT<<", "<<name<<"_DEPTH_LIMIT = "<<SYNTREL_DEPTH_LIMIT
          <<", "<<name<<"_BAD_ARGUMENT = "<<SYNTREL_BAD_ARGUMENT<<", "<<name<<"_OUTPUT_SIZE = "<<SYNTREL_OUTPUT_SIZE
          <<", "<<name<<"_LIST_MEMORY = "<<SYNTREL_LIST_MEMORY<<", "<<name<<"_STACK_LIMIT = "<<SYNTREL_STACK_LIMIT<<" };\n"
          <<"/* Disjoint buffers, packed little-endian values. Output unchanged on error. */\n";
    for (bool limited:{false,true}) {
        header<<"int32_t "<<name<<(limited?"_limited":"_call")
              <<"(const uint8_t * _Nullable input, uint64_t size, uint8_t * _Nullable output, uint64_t capacity, "
              <<(limited?"uint64_t steps, uint64_t depth, ":"")<<"uint32_t * _Nullable site);\n";
    }
    header<<ios_scalars(abi,name)<<"#ifdef __cplusplus\n}\n#endif\n"<<objc_binding(abi,name).header;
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
#endif
}

void package_mobile(bool android,const VerifiedModule& module,std::string_view entry,const fs::path& kit,
                 const fs::path& work,const fs::path& output) {
    const auto name=output.stem().string();
    auto letter=[](char c){return (c>='a' && c<='z') || (c>='A' && c<='Z');};
    if (output.extension()!=(android?".aar":".xcframework") || name.empty() || !letter(name.front()) ||
        !std::ranges::all_of(name,[&](char c){return letter(c) || c=='_' || (c>='0' && c<='9');}))
        throw Diagnostic("E_ARGUMENT","expected "+std::string(android?"Name.aar":"Name.xcframework")+" with an ASCII letter followed by letters, digits or underscores");
    if (android) return package_android(module,entry,kit,work,output,name);
    if (fs::exists(fs::symlink_status(output)))
        throw Diagnostic("E_IO","XCFramework destination already exists");
#ifdef __APPLE__
    const auto device=work/"device"/(name+".framework"),sim=work/"simulator"/(name+".framework");
    fs::create_directories(device);
    const auto abi=slice(module,entry,kit,work,name,"ios-arm64",device/name);
    metadata(device,name,false,abi);
    metadata(sim,name,true,abi);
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
