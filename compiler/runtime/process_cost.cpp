#include "lang/data_profile.hpp"
#include "lang/native_status.hpp"
#include "lang/process_abi.h"
#include <algorithm>
#include <array>
#include <iostream>
#include <cstdlib>
#include <map>
#include <string_view>
#include <tuple>

namespace {
using Site=syntrel_process_site;
using Kind=lang::detail::CostKind;
using View=std::string_view;
using Position=std::pair<View,uint64_t>;
using Key=std::tuple<Position,View,View,Position>;
struct Row {
    const Site *at{},*inside{};
    uint64_t bytes{},calls{},largest{};
    lang::detail::BufferCosts buffers;
    View notes;
};
struct Profile {
    std::map<Key,Row> rows;
    lang::CostCallers callers;
    bool failed{};
};
// Only the invoking thread owns the report. Worker charges reach the
// parent at the group join and must not also appear as individual rows.
thread_local Profile* active{};
const Site* position(uint32_t id) {
    return id && id<=syntrel_process_info.site_count?syntrel_process_info.sites+id-1:nullptr;
}
View file(const Site& site) {
    return site.file.size?View(site.file.data,static_cast<size_t>(site.file.size)):View{};
}
void location(const char* label,const Site& site) {
    std::cerr<<"  "<<label<<": "<<file(site)<<":";
    if (site.line) std::cerr<<site.line<<":"<<site.column;
    else std::cerr<<site.begin;
    std::cerr<<'\n';
}
void report(const Profile& profile,int32_t status,uint64_t big,uint64_t blob,uint64_t list,uint64_t work) {
    // Private wire format for compare-data-cost.py. Hex keeps arbitrary
    // source paths out of the record framing. No paths are opened here.
    const auto* format=std::getenv("SYNTREL_DATA_COST_FORMAT");
    if (format && View(format)=="sites-v1") {
        auto hex=[](View text) {
            constexpr char digits[]="0123456789abcdef";
            char chunk[512];
            size_t used=0;
            for (unsigned char c:text) {
                chunk[used++]=digits[c>>4];
                chunk[used++]=digits[c&15];
                if (used==sizeof(chunk)) {
                    std::cerr.write(chunk,used);
                    used=0;
                }
            }
            if (used) std::cerr.write(chunk,used);
        };
        std::cerr<<"sites-v1 "<<work<<' '<<list<<' '<<blob<<' '<<big<<'\n';
        for (const auto& [key,row]:profile.rows) {
            const auto& b=row.buffers;
            if (std::get<2>(key)!="output") work-=std::min(work,row.bytes);
            hex(file(*row.at));
            std::cerr<<' '<<row.at->line<<' '<<(row.at->line?row.at->column:row.at->begin)<<' ';
            hex(std::get<1>(key));
            std::cerr<<' ';
            hex(std::get<2>(key));
            std::cerr<<' '<<row.calls<<' '<<row.bytes<<' '<<b.buffers<<' '<<b.reserved
                     <<' '<<(b.blob?0:b.copied)<<' '<<(b.blob?b.copied:0)<<' '<<b.shared<<'\n';
        }
        std::cerr<<(status || profile.failed || work?"partial ":"complete ")<<profile.rows.size()<<'\n';
        return;
    }
    std::cerr<<"Data cost"<<(status?" (partial)":"")<<" | AOT totals | logical bytes, buffers shown separately\n"
             <<"  list work: "<<work<<" | peak live: List "<<list<<", Text/Bytes "<<blob<<", Int "<<big<<"\n";
    if (profile.failed) std::cerr<<"  incomplete data cost report\n";
    // Insertion into a fixed-size top ten preserves source order for ties.
    std::array<const std::pair<const Key,Row>*,10> top{};
    lang::detail::BufferTotals totals;
    for (const auto& entry:profile.rows) {
        totals.add(entry.second.buffers);
        if (std::get<2>(entry.first)!="output") work-=std::min(work,entry.second.bytes);
        for (auto it=top.begin();it!=top.end();++it) {
            if (*it && (*it)->second.bytes>=entry.second.bytes) continue;
            std::move_backward(it,top.end()-1,top.end());
            *it=&entry;
            break;
        }
    }
    totals.print(std::cerr);
    if (work) std::cerr<<"  list work without a completed site: "<<work<<" bytes\n";
    if (profile.rows.size()>top.size()) std::cerr<<"  showing 10 of "<<profile.rows.size()<<" sites\n";
    for (auto* entry:top) {
        if (!entry) break;
        const auto& row=entry->second;
        std::cerr<<"  "<<std::get<1>(entry->first)<<" ("<<std::get<2>(entry->first)<<") | "
                 <<row.bytes<<" bytes | calls "<<row.calls<<" | max "<<row.largest<<"\n";
        row.buffers.print(std::cerr);
        location("at",*row.at);
        if (row.inside) location("inside",*row.inside);
        if (!row.notes.empty()) std::cerr<<row.notes;
    }
}
using Body=int32_t (*)(const uint8_t*,uint64_t,syntrel_process_outcome*,uint32_t*,const syntrel_console_sink*,
                       uint64_t*,uint64_t*,uint64_t*,uint64_t*,uint64_t*);
}

extern "C" uint64_t syntrel_profile_push(uint32_t id) noexcept {
    return active?active->callers.push(id):0;
}
extern "C" void syntrel_profile_pop(uint64_t old) noexcept {
    if (active) active->callers.pop(old);
}
extern "C" void syntrel_profile_cost(uint32_t id,const char* operation,uint32_t kind,uint64_t bytes,
                                     uint64_t capacity,uint64_t copied) noexcept {
    if (!active || active->failed) return;
    auto category=static_cast<Kind>(kind);
    if (!bytes && category!=Kind::Text && category!=Kind::Bytes) return;
    const auto* site=position(id);
    if (!site) {active->failed=true;return;}
    const auto name=file(*site);
    const auto& text=site->diagnostic;
    View raw=text.size?View(text.data,static_cast<size_t>(text.size)):View{};
    bool parameter=category==Kind::DetachNonlocal && raw.starts_with(lang::list_parameter_tag);
    auto caller=parameter?active->callers.origin(raw,[](uint32_t id) {
        auto* entry=position(id);
        if (!entry || !entry->diagnostic.size) return View{};
        return View(entry->diagnostic.data,static_cast<size_t>(entry->diagnostic.size));
    }):active->callers.nearest;
    auto* origin=position(caller);
    bool internal=origin && (parameter || name.starts_with("<std.") || name=="<core:iteration>");
    auto* at=internal?origin:site;
    try {
        auto& row=active->rows[Key{{file(*at),at->begin},operation,lang::detail::cost_mode(category),
                                  internal?Position{name,site->begin}:Position{}}];
        row.buffers.add(category,bytes,capacity,copied);
        if (category==Kind::DetachShared || category==Kind::DetachNonlocal || category==Kind::Materialize) {
            auto notes=lang::list_hints(raw,category);
            if (!row.calls) row.notes=notes;
            else if (row.notes.data()!=notes.data() && row.notes!=notes) row.notes={};
        }
        row.at=at;
        row.inside=internal?site:nullptr;
        row.bytes+=std::min(bytes,UINT64_MAX-row.bytes);
        if (row.calls!=UINT64_MAX) ++row.calls;
        row.largest=std::max(row.largest,bytes);
    } catch (...) {active->failed=true;}
}
extern "C" int32_t syntrel_profile_run(Body body,const uint8_t* input,uint64_t size,syntrel_process_outcome* out,
                                       uint32_t* site,const syntrel_console_sink* sink) {
    Profile profile;
    auto* previous=active;
    active=&profile;
    uint64_t big=0,blob=0,list=0,work=0;
    auto status=body(input,size,out,site,sink,&big,&blob,&list,&work,nullptr);
    active=previous;
    report(profile,status,big,blob,list,work);
    return status;
}
