#pragma once
#include "lang/native.hpp"
#include <filesystem>
#include <llvm/TargetParser/Triple.h>

namespace lang::detail {
std::string java_binding(const NativeEntry&,const std::string&);
struct ObjcBinding { std::string name,header,body; std::vector<std::string> items; };
ObjcBinding objc_binding(const NativeEntry&,const std::string&);
std::string ios_scalars(const NativeEntry&,const std::string&);
std::string android_driver(const llvm::Triple&);
void package_mobile(bool android,const VerifiedModule&,std::string_view,const std::filesystem::path& kit,
                 const std::filesystem::path& work,const std::filesystem::path& output);
}
