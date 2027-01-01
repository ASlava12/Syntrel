#pragma once
#include <array>
#include <set>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
// A receipt for one build-session publication. Dependencies are stored as
// prefix-compressed tagged paths. Test caches retain only the input receipt.
struct LinkSnapshot {
    using Digest=std::array<std::uint8_t,32>;
    std::string paths;
    Digest inputs{},output{};
    static constexpr std::size_t limit=256*1024;
    std::size_t charge() const {return paths.capacity()+1;}
    static std::optional<Digest> tool_stamp(const std::vector<std::string>& tools);
    static std::optional<LinkSnapshot> capture(const std::filesystem::path& report,
        const std::filesystem::path& object,const std::filesystem::path& executable,
        const std::vector<std::string>& tools,const std::set<std::string>& members={});
    static std::optional<LinkSnapshot> capture_data(std::string_view data,
        const std::filesystem::path& object,const std::filesystem::path& executable,
        const std::vector<std::string>& tools,const std::set<std::string>& members={});
    bool inputs_match() const;
    bool matches(const std::filesystem::path& executable) const;
};
}
