#pragma once
#include "lang/mir.hpp"
#include <algorithm>
#include <string>
#include <string_view>

namespace lang {
// Names are ASCII identifiers. One insertion, deletion,
// substitution or adjacent transposition needs only a linear scan.
inline bool similar_label(std::string_view a,std::string_view b) {
    if (a.size()>b.size()) std::swap(a,b);
    if (a.empty() || b.size()-a.size()>1) return false;
    while (!a.empty() && a.front()==b.front()) {
        a.remove_prefix(1);
        b.remove_prefix(1);
    }
    if (a.size()!=b.size()) return a==b.substr(1);
    if (a.empty()) return false;
    return a.substr(1)==b.substr(1) ||
        (a.size()>1 && a[0]==b[1] && a[1]==b[0] && a.substr(2)==b.substr(2));
}

// Hints are diagnostic only. Never pick an arbitrary winner based on
// declaration order or hash table iteration, and skip compiler-only names.
class SpellingHint {
    std::string input_;
    std::string match_;
    bool ambiguous_=false;
public:
    explicit SpellingHint(std::string_view input):input_(input) {}
    bool accepts(std::string_view candidate) const {
        return !ambiguous_ && input_.size()>=3 && candidate.size()>=3 &&
               similar_label(input_,candidate) &&
               candidate.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789")==candidate.npos;
    }
    void consider(std::string_view candidate) {
        if (!accepts(candidate)) return;
        if (match_.empty()) match_=candidate;
        else if (match_!=candidate) ambiguous_=true;
    }
    std::string_view suggestion() const {
        return ambiguous_?std::string_view{}:std::string_view(match_);
    }
    std::string suffix() const {
        if (suggestion().empty()) return {};
        return ". Did you mean '"+match_+"'?";
    }
};

// A REPL cell receives only the bindings it mentions. Keep the candidate
// set alive across unwinding so the CLI can add the other retained names.
struct UnknownCellBinding final : Diagnostic {
    SpellingHint hint;
    UnknownCellBinding(const std::string& name,const Span& at,SpellingHint candidates)
        :Diagnostic("E_NAME","unknown local binding '"+name+"'",at),hint(std::move(candidates)) {}
};

template<class Symbols>
std::string exported_hint(std::string_view name,const Symbols& symbols) {
    SpellingHint hint(name);
    for (const auto& [candidate,symbol]:symbols)
        if (symbol.exported) hint.consider(candidate);
    return hint.suffix();
}
}
