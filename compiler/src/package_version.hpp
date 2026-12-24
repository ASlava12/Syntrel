#pragma once
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
struct Version {
    std::string text;
    // Decimal strings avoid a machine-dependent limit on version numbers.
    std::array<std::string,3> parts;
    std::string prerelease;
    static std::optional<Version> parse(std::string_view text);
    int compare(const Version& other) const;
};

class VersionRequirement {
    enum class Op { Exact, Caret, Tilde, Greater, AtLeast, Less, AtMost };
    struct Bound {
        Op op;
        Version version;
    };
    std::string text_;
    std::vector<Bound> bounds_;
public:
    static std::optional<VersionRequirement> parse(std::string_view text);
    const std::string& text() const { return text_; }
    bool accepts(const Version& actual) const;
};
}
