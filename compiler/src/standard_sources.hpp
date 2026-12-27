#pragma once
#include <string_view>
#include <utility>

namespace lang {
inline constexpr std::pair<std::string_view,std::string_view> standard_sources[]={
#include "std_sources.inc"
};

inline std::string_view standard_source(std::string_view name) {
    for (auto [module,source]:standard_sources) if (module==name) return source;
    return {};
}
} // namespace lang
