#include "lang/bundle_abi.h"
#include "lang/dynamic_library.hpp"
#include "process_runner.hpp"
#include "bundle_cpu.hpp"

#include <filesystem>
#include <new>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace {
namespace fs=std::filesystem;
using lang::detail::DynamicLoadError;
using lang::process_host::process_error;

std::string_view view(new_lang_process_text text) {
    return text.size?std::string_view(text.data,static_cast<std::size_t>(text.size)):std::string_view{};
}
bool valid_text(new_lang_process_text text,std::uint64_t maximum) {
    return text.size<=maximum && (!text.size || text.data);
}
bool valid_process(const new_lang_process_metadata& info) {
    constexpr uint32_t flags=NEW_LANG_PROCESS_ARGV|NEW_LANG_PROCESS_CONSOLE|NEW_LANG_PROCESS_CONSOLE_ERROR|NEW_LANG_PROCESS_TRACE;
    return !(info.flags&~flags) && info.output_timeout_ms==new_lang_bundle_timeouts_v1[1] && (!info.site_count || info.sites)
        && (!info.variant_count || (info.variants && info.error_type.size))
        && valid_text(info.error_type,NEW_LANG_BUNDLE_MAX_CONTRACT)
        && (!(info.flags&NEW_LANG_PROCESS_CONSOLE_ERROR) || info.variant_count>=2);
}

fs::path location() {
    std::error_code error;
#ifdef __APPLE__
    uint32_t size=0;
    (void)_NSGetExecutablePath(nullptr,&size);
    std::string path(size,'\0');
    if (!size || _NSGetExecutablePath(path.data(),&size)!=0)
        throw DynamicLoadError("E_COMPONENT_LOAD","cannot locate bundle launcher");
    auto executable=fs::canonical(path.c_str(),error);
#else
    auto executable=fs::canonical("/proc/self/exe",error);
#endif
    if (error) throw DynamicLoadError("E_COMPONENT_LOAD","cannot locate bundle launcher: "+error.message());
    return executable.parent_path();
}

std::string profile_names(const new_lang_bundle_index& index) {
    std::string names;
    for (uint32_t i=0;i<index.count;++i) {
        if (i) names+=", ";
        names+=view(index.profiles[i].name);
    }
    return names;
}
}
int main(int argc,char** argv) {
    try {
        const auto& index=new_lang_bundle_profiles_v2;
        if (!lang::bundle_cpu_suffix(index.cpu) || !index.count || index.count>NEW_LANG_BUNDLE_MAX_PROFILES || !index.profiles)
            return process_error("E_COMPONENT_ABI","invalid bundle profile table");
        const bool portable=argc>1 && std::string_view(argv[1])=="--portable";
        const int profile_arg=portable?2:1;
        std::string_view selector=argc>profile_arg?argv[profile_arg]:"";
        const new_lang_bundle_profile* selected=nullptr;
        for (uint32_t i=0;i<index.count;++i) {
            const auto& profile=index.profiles[i];
            if (!profile.name.size || !valid_text(profile.name,NEW_LANG_BUNDLE_MAX_NAME)
                || !profile.contract.size || !valid_text(profile.contract,NEW_LANG_BUNDLE_MAX_CONTRACT))
                return process_error("E_COMPONENT_ABI","invalid bundled profile");
            if (view(profile.name)==selector) selected=&profile;
        }
        if (!selected) {
            process_error("E_PROFILE","use run [--portable] <profile> [arguments...]; available profiles: "+profile_names(index));
            return 2;
        }
#ifdef __APPLE__
        constexpr auto suffix=".dylib";
#else
        constexpr auto suffix=".so";
#endif
        const auto cpu=!portable && lang::supports_bundle_cpu(index.cpu)
            ?index.cpu:static_cast<uint32_t>(NEW_LANG_BUNDLE_GENERIC);
        auto path=location()/"components"/(std::to_string(selected-index.profiles)+lang::bundle_cpu_suffix(cpu)+suffix);
        const lang::detail::DynamicLibrary library(path.string());
        const auto& info=*static_cast<const new_lang_bundle_info*>(library.symbol(NEW_LANG_BUNDLE_INFO_SYMBOL));
        if (info.size!=sizeof(new_lang_bundle_info) || !lang::bundle_cpu_suffix(info.cpu)
            || !valid_text(info.profile.name,NEW_LANG_BUNDLE_MAX_NAME)
            || !valid_text(info.profile.contract,NEW_LANG_BUNDLE_MAX_CONTRACT)
            || !valid_process(info.process))
            return process_error("E_COMPONENT_ABI","invalid process component descriptor");
        if (info.cpu!=cpu) return process_error("E_COMPONENT_ABI","process component has the wrong CPU variant");
        if (view(info.profile.name)!=view(selected->name) || view(info.profile.contract)!=view(selected->contract))
            return process_error("E_COMPONENT_ABI","process component does not match profile '"+std::string(selector)+"'");
        auto entry=reinterpret_cast<new_lang_process_entry_fn>(library.symbol(NEW_LANG_BUNDLE_ENTRY_SYMBOL));
        if (auto wall=new_lang_bundle_timeouts_v1[0]) {
            // The watchdog must see the component's private cleanup registry.
            auto run=reinterpret_cast<new_lang_bundle_timed_fn>(library.symbol(NEW_LANG_BUNDLE_TIMED_SYMBOL));
            return run(&info.process,entry,argc-profile_arg-1,argv+profile_arg+1,wall);
        }
        auto exchange=(info.process.flags&NEW_LANG_PROCESS_TRACE)
            ?reinterpret_cast<lang::detail::TraceExchange>(library.symbol(lang::detail::trace_exchange_symbol)):nullptr;
        return lang::process_host::run_process(info.process,entry,argc-profile_arg-1,argv+profile_arg+1,exchange);
    } catch (const DynamicLoadError& e) {
        return process_error(e.code,e.what());
    } catch (const std::bad_alloc&) {
        return process_error("E_LIMIT","cannot allocate bundle startup data");
    } catch (const std::exception& e) {
        return process_error("E_INTERNAL",e.what());
    }
}
