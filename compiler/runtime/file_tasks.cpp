#include "blob_storage.hpp"
#include "lang/files.hpp"
#include "lang/task_budget.hpp"
#include "task_cancellation.hpp"
#include "task_scope.hpp"

namespace lang::files {
#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
void read_group_masked(const std::string_view* paths,uint32_t count,uint32_t text_mask,uint32_t checked,
                uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadResult* results) {
    tasks::Cancellation stop;
    uint64_t credits[16]{};
    const auto initial=remaining;
    if (initial!=UINT64_MAX) remaining=0;
    try {
        tasks::run_group(count,[&](unsigned i) {
            tasks::cancellation=&stop;
            credits[i]=tasks::share(initial,i,count);
            results[i]=read(paths[i],maximum,tasks::share(headroom,i,count),credits[i],text_mask&(1u<<i));
            tasks::cancellation=nullptr;
        },[&](unsigned i) {
            // Only observed jobs refund unused credit, even when a later
            // worker finished before the first propagated error.
            if (initial!=UINT64_MAX) remaining+=credits[i];
            return ((checked & (1u<<i)) && results[i].status!=SYNTREL_FILE_OK) || results[i].status>=SYNTREL_FILE_BUDGET;
        },[&]{stop.request();});
    } catch (...) {
        for (uint32_t i=0;i<count;++i) results[i]={SYNTREL_FILE_MEMORY};
    }
}
#else
void read_group_masked(const std::string_view*,uint32_t count,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t&,ReadResult* results) {
    for (uint32_t i=0;i<count;++i) results[i]={SYNTREL_FILE_UNAVAILABLE};
}
#endif
void read_group(const std::string_view* paths,uint32_t count,uint32_t text_mask,bool propagate,
                uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadResult* results) {
    read_group_masked(paths,count,text_mask,propagate?0xffffu:0u,maximum,headroom,remaining,results);
}
}
namespace {
std::string_view view(const uint8_t* data,uint64_t size) {
    return size?std::string_view(reinterpret_cast<const char*>(data),static_cast<std::size_t>(size)):std::string_view{};
}
}
extern "C" uint32_t syntrel_files_group_masked(syntrel_blob_context* context,syntrel_blob* const* paths,uint32_t count,
                                         uint32_t mask,uint32_t checked,uint64_t* remaining,
                                         syntrel_file_result* outcomes,syntrel_blob** values) {
    if (count<2 || count>16) return SYNTREL_FILE_MEMORY;
    const auto* domain=syntrel_blob_domain(context);
    std::string_view names[16];
    lang::files::ReadResult results[16]{};
    for (uint32_t i=0;i<count;++i) {
        names[i]=view(syntrel_blob_data(paths[i]),syntrel_blob_byte_length(paths[i]));
        values[i]=nullptr;
        outcomes[i]={SYNTREL_FILE_UNAVAILABLE,0,0};
    }
    lang::files::read_group_masked(names,count,mask,checked,domain->value_limit,
                            domain->account->limit-domain->account->live,*remaining,results);
    for (uint32_t i=0;i<count;++i) {
        auto code=results[i].status;
        outcomes[i]={static_cast<uint32_t>(code),0,results[i].offset};
        if (code>=SYNTREL_FILE_BUDGET) return code;
        if ((checked & (1u<<i)) && code!=SYNTREL_FILE_OK) return SYNTREL_FILE_OK;
    }
    for (uint32_t i=0;i<count;++i) if (results[i].status==SYNTREL_FILE_OK) {
        values[i]=lang::detail::adopt_blob(context,std::move(results[i].bytes),results[i].scalars);
        if (!values[i]) return SYNTREL_FILE_MEMORY;
    }
    return SYNTREL_FILE_OK;
}

extern "C" uint32_t syntrel_files_group(syntrel_blob_context* context,syntrel_blob* const* paths,uint32_t count,
                                         uint32_t mask,int32_t propagate,uint64_t* remaining,
                                         syntrel_file_result* outcomes,syntrel_blob** values) {
    return syntrel_files_group_masked(context,paths,count,mask,propagate?0xffffu:0u,remaining,outcomes,values);
}
