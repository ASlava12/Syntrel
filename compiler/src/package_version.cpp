#include "package_version.hpp"
#include <algorithm>

namespace lang {
namespace {
bool digit(char c) { return c>='0' && c<='9'; }
bool numeric(std::string_view s) { return !s.empty() && std::all_of(s.begin(),s.end(),digit); }
bool leading_zero(std::string_view s) { return s.size()>1 && s.front()=='0'; }

bool identifiers(std::string_view text,bool prerelease) {
    for (;;) {
        auto dot=text.find('.');
        auto id=text.substr(0,dot);
        if (id.empty() || (prerelease && leading_zero(id) && numeric(id))) return false;
        for (char c:id)
            if (!digit(c) && !(c>='a' && c<='z') && !(c>='A' && c<='Z') && c!='-') return false;
        if (dot==text.npos) return true;
        text.remove_prefix(dot+1);
    }
}

int decimal_compare(std::string_view left,std::string_view right) {
    if (left.size()!=right.size()) return left.size()<right.size()?-1:1;
    return left.compare(right);
}

std::string_view next_identifier(std::string_view& text) {
    auto id=text.substr(0,text.find('.'));
    text.remove_prefix(id.size());
    if (!text.empty()) text.remove_prefix(1);
    return id;
}
}

std::optional<Version> Version::parse(std::string_view text) {
    Version version;
    version.text=text;
    if (auto plus=text.find('+');plus!=text.npos) {
        if (!identifiers(text.substr(plus+1),false)) return {};
        text=text.substr(0,plus);
    }
    if (auto dash=text.find('-');dash!=text.npos) {
        auto suffix=text.substr(dash+1);
        if (!identifiers(suffix,true)) return {};
        version.prerelease=suffix;
        text=text.substr(0,dash);
    }
    for (std::size_t i=0;i<version.parts.size();++i) {
        auto dot=text.find('.');
        if ((dot==text.npos)!=(i==2)) return {};
        auto number=text.substr(0,dot);
        if (!numeric(number) || leading_zero(number)) return {};
        version.parts[i]=number;
        if (dot!=text.npos) text.remove_prefix(dot+1);
    }
    return version;
}

int Version::compare(const Version& other) const {
    for (std::size_t i=0;i<parts.size();++i)
        if (int order=decimal_compare(parts[i],other.parts[i])) return order;
    std::string_view left=prerelease,right=other.prerelease;
    if (left.empty()!=right.empty()) return left.empty()?1:-1;
    while (!left.empty() && !right.empty()) {
        auto a=next_identifier(left),b=next_identifier(right);
        if (a==b) continue;
        bool x=numeric(a),y=numeric(b);
        if (x!=y) return x?-1:1;
        return x?decimal_compare(a,b):a.compare(b);
    }
    if (left.empty()!=right.empty()) return left.empty()?-1:1;
    return 0;
}

std::optional<VersionRequirement> VersionRequirement::parse(std::string_view text) {
    VersionRequirement result;
    result.text_=text;
    for (;;) {
        auto comma=text.find(',');
        auto clause=text.substr(0,comma);
        Op op;
        if (clause.starts_with(">=")) op=Op::AtLeast;
        else if (clause.starts_with("<=")) op=Op::AtMost;
        else if (clause.starts_with(">")) op=Op::Greater;
        else if (clause.starts_with("<")) op=Op::Less;
        else {
            if (comma!=text.npos || !result.bounds_.empty()) return {};
            op=clause.starts_with("^")?Op::Caret:clause.starts_with("~")?Op::Tilde:Op::Exact;
        }
        if (op!=Op::Exact) {
            if (clause.find('+')!=clause.npos) return {};
            clause.remove_prefix(op==Op::AtLeast || op==Op::AtMost?2:1);
        }
        auto version=Version::parse(clause);
        if (!version) return {};
        result.bounds_.push_back({op,std::move(*version)});
        if (comma==text.npos) return result;
        text.remove_prefix(comma+1);
    }
}

bool VersionRequirement::accepts(const Version& actual) const {
    // Previews require an explicit bound with the very same numeric core.
    bool eligible=actual.prerelease.empty();
    for (const auto& [op,bound]:bounds_) {
        if (!bound.prerelease.empty() && bound.parts==actual.parts) eligible=true;
        const int order=actual.compare(bound);
        switch (op) {
        case Op::Exact: return bound.text==actual.text;
        case Op::Greater: if (order<=0) return false; break;
        case Op::AtLeast: if (order<0) return false; break;
        case Op::Less: if (order>=0) return false; break;
        case Op::AtMost: if (order>0) return false; break;
        case Op::Caret:
        case Op::Tilde: {
            std::size_t fixed=2;
            if (op==Op::Caret) fixed=bound.parts[0]!="0"?1:bound.parts[1]!="0"?2:3;
            if (order<0 || !std::equal(bound.parts.begin(),bound.parts.begin()+fixed,actual.parts.begin())) return false;
            break;
        }
        }
    }
    return eligible && !bounds_.empty();
}
}
