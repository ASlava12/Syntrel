#pragma once
#include "lang/mir.hpp"
#include "lang/execution_limits.hpp"
#include <set>
#include <map>
#include "link_snapshot.hpp"

namespace lang {
// Store successful check identities and AOT link inputs. No code, values or diagnostic
// strings are ever deserialized from the user's cache.
class CheckCache {
    int directory_=-1;
    std::string file_,context_;
    std::set<std::string> previous_,next_;
    bool native_;
    std::map<std::string,LinkSnapshot> links_;
    std::string saved_links_;
    void load(std::string_view body);
public:
    CheckCache(const ExecutionLimits&,unsigned mode,bool native);
    std::string suite_key(const LinkSnapshot::Digest&) const;
    bool reuse_suite(const std::string& id);
    void passed_suite(const std::string& id,const LinkSnapshot& inputs);
    ~CheckCache();
    CheckCache(const CheckCache&)=delete;
    CheckCache& operator=(const CheckCache&)=delete;
    std::string key(const VerifiedModule&,const std::vector<std::string>& roots,bool proof) const;
    bool hit(const std::string& id) const {return previous_.contains(id);}
    void passed(const std::string& id);
    void save() const;
};
}
