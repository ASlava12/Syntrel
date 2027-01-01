#pragma once
#include <string_view>
#include <utility>

namespace lang {
// Avoid a constexpr strlen over the combined standard library. The array
// bound includes the terminating NUL, even for multiline UTF-8 literals.
template<std::size_t N>
constexpr std::string_view embedded_source(const char (&source)[N]) {
    return {source,N-1};
}

inline constexpr std::pair<std::string_view,std::string_view> standard_sources[]={
#include "std_sources.inc"
};

inline std::string_view standard_source(std::string_view name) {
    for (auto [module,source]:standard_sources) if (module==name) return source;
    return {};
}
} // namespace lang
