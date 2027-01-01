#pragma once
#include "lang/mir.hpp"
#include "lang/execution_limits.hpp"
#include <set>

namespace lang {
// Only store successful check identities. No code, values or diagnostic
// strings are ever deserialized from the user's cache.
class CheckCache {
    int directory_=-1;
    std::string file_,context_;
    std::set<std::string> previous_,next_;
public:
    CheckCache(const ExecutionLimits&,unsigned mode);
    ~CheckCache();
    CheckCache(const CheckCache&)=delete;
    CheckCache& operator=(const CheckCache&)=delete;
    std::string key(const VerifiedModule&,const std::vector<std::string>& roots,bool proof) const;
    bool hit(const std::string& id) const {return previous_.contains(id);}
    void passed(const std::string& id);
    void save() const;
};
}
