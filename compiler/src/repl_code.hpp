#pragma once
#include "value_walk.hpp"
#include "lang/interpreter.hpp"
#include "source_project.hpp"
#include <set>
#include <unordered_set>

namespace lang {
// Module slots are recycled. Use the unique defining cell name for diagnostic
// paths so different versions of the same imported file can coexist.
struct ReplCode {
    CellModules modules;
    struct Source {
        std::uint32_t slot;
        std::shared_ptr<const std::string> bytes;
    };
    std::map<std::string,Source> sources;
};

// Build the next set of live code snapshots before committing any bindings.
// The capture tuple is hidden from the function type, so follow the actual
// value, including Shared environments and shared list backings.
class CellCodeRoots {
    std::set<std::uint32_t> slots_;
    std::unordered_set<const ListStorage*> seen_;
public:
    void retain(const Value& value) {
        if (!value.type.contains_callable()) return;
        detail::ValueWalk walk(value);
        while (auto* item=walk.next()) {
            if (item->type.is_callable())
                slots_.insert(static_cast<std::uint32_t>(item->bits.getZExtValue()>>32));
            if (item->list_storage && (!item->type.contains_callable() ||
                !seen_.insert(item->list_storage.get()).second)) continue;
            if (item->type.is_shared()) walk.push({&item->shared_value(),1});
            else walk.push(item->items());
        }
    }
    void prune(ReplCode& code) const {
        std::erase_if(code.modules,[&](const auto& entry){return !slots_.contains(entry.first);});
        std::erase_if(code.sources,[&](const auto& entry){return !slots_.contains(entry.second.slot);});
    }
    ReplCode snapshot(const ReplCode& previous,std::uint32_t slot,VerifiedModule&& current,
                      const SourceProject& project,const std::string& cell,
                      const std::string* transient) const {
        ReplCode next;
        for (const auto& [path,source]:previous.sources)
            if (slots_.contains(source.slot)) next.sources.emplace(path,source);
        auto qualify=[&](const std::string& path) {
            const bool assignment=path==cell && transient;
            auto found=project.sources().find(path);
            if (!assignment && found==project.sources().end()) return path;
            const auto& text=assignment?*transient:found->second;
            auto key=assignment?cell:path+" ["+cell+"]";
            if (!next.sources.contains(key)) {
                std::shared_ptr<const std::string> bytes;
                for (const auto& [_,old]:previous.sources) {
                    if (*old.bytes==text) { bytes=old.bytes; break; }
                }
                if (!bytes) bytes=std::make_shared<const std::string>(text);
                next.sources.emplace(key,ReplCode::Source{slot,std::move(bytes)});
            }
            return key;
        };
        for (auto id:slots_) {
            auto owner=id==slot?std::make_shared<const VerifiedModule>(
                std::move(current).with_source_names(qualify)):previous.modules.at(id);
            next.modules.emplace(id,std::move(owner));
        }
        return next;
    }
};
}
