#include "lang/call_trace.hpp"
#include "lang/stack_bounds.hpp"
#include "lang/process_output.hpp"
#ifdef LANG_TIMED_LAUNCHER
#include "lang/process_deadline.hpp"
extern "C" const uint32_t syntrel_process_wall_ms;
#endif
#include "process_runner.hpp"
#include "lang/native_status.hpp"
#include <charconv>
#include <cstring>
#include <iostream>
#include <new>

extern "C" uint64_t syntrel_stack_floor(uint64_t frame) noexcept {
    return lang::detail::stack_floor(frame);
}

namespace {
std::string_view view(syntrel_process_text t) {
    return t.size?std::string_view(t.data,static_cast<std::size_t>(t.size)):std::string_view{};
}
void location(const syntrel_process_site& site,const char* label="here") {
    if (!site.file.size) return;
    std::cerr<<"  "<<label<<": "<<view(site.file)<<":";
    if (site.line) std::cerr<<site.line<<":"<<site.column;
    else std::cerr<<site.begin;
    std::cerr<<'\n';
}
int critical(const syntrel_process_metadata& info,int32_t status,uint32_t site) {
    using lang::process_host::process_error;
    if (site>info.site_count) return process_error("E_INTERNAL","invalid native diagnostic site");
    const auto* detail=site?&info.sites[site-1]:nullptr;
    auto text=lang::native_status_text(status,detail?view(detail->arithmetic):std::string_view{},
        detail?view(detail->diagnostic):std::string_view{});
    if (status==SYNTREL_INDEX || status==SYNTREL_LIST_WORK ||
        status==SYNTREL_BLOB_BYTES || status==SYNTREL_BLOB_MEMORY ||
        status==SYNTREL_LIST_MEMORY || status==SYNTREL_BIGINT_MEMORY)
        text.message+=lang::detail::ProcessFailure::describe();
    process_error(text.code,text.message);
    if (text.location==lang::NativeLocation::Entry || (text.location==lang::NativeLocation::SiteOrEntry && !detail))
        location(info.entry);
    else if (detail && text.location!=lang::NativeLocation::None) location(*detail);
    if (status==SYNTREL_INDEX && detail) {
        auto caller=lang::detail::ProcessFailure::index_origin();
        if (caller && caller<=info.site_count) {
            const auto& origin=info.sites[caller-1];
            location(origin,lang::detail::ProcessFailure::index_label());
            auto notes=view(origin.diagnostic);
            if (notes.starts_with(lang::index_calculation_tag))
                std::cerr<<notes.substr(lang::index_calculation_tag.size());
        }
    }
    if (detail && lang::detail::ProcessFailure::live_denial())
        std::cerr<<lang::list_hints(view(detail->diagnostic),lang::detail::CostKind::Materialize);
    if (status==SYNTREL_LIST_WORK && detail) {
        auto raw=view(detail->diagnostic);
        std::cerr<<lang::list_hints(raw,lang::detail::ProcessFailure::work_mode());
        auto caller=lang::detail::ProcessFailure::work_caller();
        if (raw.starts_with(lang::list_parameter_tag) && caller && caller<=info.site_count)
            location(info.sites[caller-1],"argument passed here");
    }
    lang::detail::CallTrace::visit([&](uint32_t id,const char* label) {
        if (id && id<=info.site_count) location(info.sites[id-1],label);
        else process_error("E_INTERNAL","invalid native caller site");
    });
    return 1;
}
}
namespace lang::process_host {
int process_error(std::string_view code,std::string_view message) {
    std::cerr<<"error["<<code<<"]: "<<message<<'\n';
    return 1;
}
int run_process(const syntrel_process_metadata& info,syntrel_process_entry_fn entry,int argc,char** argv,detail::TraceExchange exchange) {
#ifdef LANG_TIMED_LAUNCHER
    ProcessDeadline deadline;
#endif
    ProcessOutput output;
    output.enable(info.output_timeout_ms);
    try {
        std::vector<uint8_t> arguments;
        if (info.flags&SYNTREL_PROCESS_TEST) {
            if (argc!=1) return process_error("E_TEST","expected one test index");
            std::string_view text=argv[0];
            uint32_t index{};
            const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),index);
            if (error!=std::errc{} || end!=text.data()+text.size())
                return process_error("E_TEST","invalid test index");
            arguments.resize(sizeof(index));
            std::memcpy(arguments.data(),&index,sizeof(index));
        } else if (info.flags&SYNTREL_PROCESS_ARGV) {
            auto validation=validate_argv(argc,argv,lang::ExecutionLimits::application());
            if (validation.failure!=Arguments::Failure::None) {
                process_error(argument_code(validation),argument_message(validation));
                if (validation.failure==Arguments::Failure::List) location(info.entry);
                else std::cerr<<"  here: "<<argument_location(validation)<<":0\n";
                return 1;
            }
            arguments=pack_argv(argc,argv,validation);
        }
        const auto sink=output.sink();
        const bool console=bool(info.flags&SYNTREL_PROCESS_CONSOLE);
        if (console && !prepare_console()) return process_error("E_IO","cannot configure console pipe error handling");
        syntrel_process_outcome outcome{};
        uint32_t site=0;
        lang::detail::CallTrace trace(exchange);
        lang::detail::ProcessFailure failure_details(&site);
#ifdef LANG_TIMED_LAUNCHER
        deadline.start(syntrel_process_wall_ms);
#endif
        auto status=entry(arguments.data(),arguments.size(),&outcome,&site,console?&sink:nullptr);
        if (status!=SYNTREL_OK) return critical(info,status,site);
        if (site || !lang::valid_process_outcome(outcome,info.error_type.size!=0,info.variant_count,
                                   bool(info.flags&SYNTREL_PROCESS_CONSOLE_ERROR)))
            return process_error("E_INTERNAL","invalid native process outcome");
        if (outcome.kind==SYNTREL_PROCESS_SUCCESS) return static_cast<int>(outcome.detail);
        auto variant=info.variant_count?view(info.variants[outcome.detail]):std::string_view{};
        return process_error("E_ENTRY_ERR",err_message(view(info.error_type),variant,
            bool(info.flags&SYNTREL_PROCESS_CONSOLE_ERROR) && outcome.detail==1,outcome.written));
    } catch (const std::bad_alloc&) {
        return process_error("E_LIMIT","cannot allocate process startup data");
    } catch (const std::exception& e) {
        return process_error("E_INTERNAL",e.what());
    }
}
}

#ifdef LANG_TIMED_LAUNCHER
// This entry runs inside the loaded profile, alongside its file and child
// process cleanup hooks. The call trace is local to the same image as well.
extern "C" int syntrel_bundle_run_timed_v1(const syntrel_process_metadata* info,
    syntrel_process_entry_fn entry,int argc,char** argv,uint32_t expected_wall_ms) {
    if (!expected_wall_ms || expected_wall_ms!=syntrel_process_wall_ms)
        return lang::process_host::process_error("E_COMPONENT_ABI","bundle execution deadline mismatch");
    return lang::process_host::run_process(*info,entry,argc,argv);
}
#endif
