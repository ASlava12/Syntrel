#pragma once
#include "lang/native.hpp"
#include <filesystem>

namespace lang::detail {
void package_ios(const VerifiedModule&,std::string_view,const std::filesystem::path& kit,
                 const std::filesystem::path& work,const std::filesystem::path& output);
}
