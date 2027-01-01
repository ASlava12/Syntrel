#pragma once
#include "lang/mir.hpp"
#include <algorithm>

namespace lang {
// Delete contiguous chunks, revisiting earlier offsets after a successful
// pass. The last unsuccessful pass checks every single-byte deletion.
template<class Reproduces>
bool shrink_bytes(std::string& bytes,std::uint64_t& remaining,Reproduces reproduces) {
    for (auto width=bytes.size();width;) {
        bool changed=false;
        for (std::size_t at=0;at<bytes.size();) {
            if (!remaining) return false;
            --remaining;
            auto size=std::min(width,bytes.size()-at);
            auto candidate=bytes.substr(0,at);
            candidate.append(bytes,at+size);
            if (reproduces(candidate)) {
                bytes=std::move(candidate);
                changed=true;
            } else at+=size;
        }
        if (changed) width=std::min(width,bytes.size());
        else if (width==1) break;
        else width=(width+1)/2;
    }
    return true;
}

// Runtime details include the current sequence length, which normally
// changes during reduction. Keep the diagnostic and source trace stable.
inline bool same_failure(const Diagnostic& a,const Diagnostic& b) {
    if (a.code!=b.code || a.span!=b.span || std::string_view(a.what())!=b.what()) return false;
    return std::equal(a.related.begin(),a.related.end(),b.related.begin(),b.related.end(),
        [](const RelatedSpan& x,const RelatedSpan& y) {
            return x.kind==y.kind && x.span==y.span &&
                   (x.kind==RelatedSpan::Kind::RuntimeDetail || x.label==y.label);
        });
}

inline bool same_reference(const std::optional<Diagnostic>& original,const std::optional<Diagnostic>& candidate) {
    return original ? candidate && same_failure(*original,*candidate) : !candidate;
}

template<class Run>
bool reproduces_failure(const std::string& input,const Diagnostic& original,bool compiled,
                        const std::optional<Diagnostic>& reference,std::uint64_t& limited,Run& run) {
    auto error=run(input);
    if (error && error->code=="E_LIMIT") ++limited;
    if (!error || !same_failure(original,*error)) return false;
    if (!compiled) return true;
    auto check=run(input,true);
    if (check && check->code=="E_LIMIT") ++limited;
    return same_reference(reference,check);
}
}
