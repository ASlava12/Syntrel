#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
struct Suggestions {
    std::string prefix;
    std::vector<std::string> matches;
};
class ReplEditor {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    using Complete=std::function<Suggestions(std::string_view)>;
    explicit ReplEditor(bool interactive,Complete complete);
    ~ReplEditor();
    bool enabled() const;
    std::string read(const char* prompt);
};
}
