#pragma once
#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#ifdef __linux__
#include <link.h>
#endif
#include <cstdint>
#include <stdexcept>
#include <string>

namespace lang::detail {
struct DynamicLoadError : std::runtime_error {
    const char* code;
    DynamicLoadError(const char* code,std::string message):std::runtime_error(std::move(message)),code(code) {}
};
class DynamicLibrary {
    void* handle_;
public:
    explicit DynamicLibrary(const std::string& path):handle_(dlopen(path.c_str(),RTLD_NOW|RTLD_LOCAL
#ifdef __APPLE__
        |RTLD_FIRST
#endif
    )) {
        if (!handle_) {
            const char* message=dlerror();
            throw DynamicLoadError("E_COMPONENT_LOAD","cannot load '"+path+"'"+(message?": "+std::string(message):""));
        }
    }
    DynamicLibrary(const DynamicLibrary&)=delete;
    ~DynamicLibrary() {dlclose(handle_);}

    void* symbol(const char* name) const {
        dlerror();
        auto* address=dlsym(handle_,name);
        const auto* error=dlerror();
        if (error || !address)
            throw DynamicLoadError("E_COMPONENT_ABI","missing component export '"+std::string(name)+"'");
#ifdef __linux__
        link_map* image=nullptr;
        Dl_info owner{};
        if (dlinfo(handle_,RTLD_DI_LINKMAP,&image)!=0 || !image || !dladdr(address,&owner)
            || reinterpret_cast<std::uintptr_t>(owner.dli_fbase)!=image->l_addr)
            throw DynamicLoadError("E_COMPONENT_ABI","component export '"+std::string(name)+"' belongs to another library");
#endif
        return address;
    }
};
}
#endif
