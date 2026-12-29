#include "process_runner.hpp"
#ifdef LANG_LINUX_STANDALONE_CAPTURE
#include "lang/child_process.hpp"
#endif
#ifdef __OpenBSD__
#include "lang/stack_bounds.hpp"
#include <thread>
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <new>
#include <string>
#include <vector>

// The narrow CRT argv depends on the active ANSI code page. Convert the
// original UTF-16 arguments strictly before applying the common UTF-8 limits.
int wmain(int argc,wchar_t** argv) {
    using namespace lang::process_host;
    try {
        std::vector<std::string> storage;
        std::vector<char*> args;
        storage.reserve(argc);
        for (int i=1;i<argc;++i) {
            int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,argv[i],-1,nullptr,0,nullptr,nullptr);
            if (!n) return process_error("E_ARGUMENT","invalid UTF-16 command-line argument");
            auto& text=storage.emplace_back(n,'\0');
            if (WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,argv[i],-1,text.data(),n,nullptr,nullptr)!=n)
                return process_error("E_ARGUMENT","cannot convert command-line argument to UTF-8");
            args.push_back(text.data());
        }
        args.push_back(nullptr);
        return run_process(syntrel_process_info,syntrel_process_entry,argc-1,args.data());
    } catch (const std::bad_alloc&) {
        return process_error("E_LIMIT","cannot allocate command-line arguments");
    }
}
#else
int main(int argc,char** argv) {
#ifdef LANG_LINUX_STANDALONE_CAPTURE
    lang::child_process::prepare_inherited_descriptors();
#endif
#ifdef __OpenBSD__
    // RAMDISK_CD lacks the main-stack query used by pthread_stackseg_np.
    // Use a pthread with known bounds instead of guessing from RLIMIT_STACK.
    if (lang::detail::stack_floor(0)==UINT64_MAX) {
        int status=1;
        try {
            std::thread worker([&] {
                status=lang::process_host::run_process(syntrel_process_info,syntrel_process_entry,argc-1,argv+1);
            });
            worker.join();
        } catch (const std::system_error&) {
            return lang::process_host::process_error("E_LIMIT","cannot start thread with known stack bounds");
        } catch (const std::bad_alloc&) {
            return lang::process_host::process_error("E_LIMIT","cannot allocate application thread");
        }
        return status;
    }
#endif
    return lang::process_host::run_process(syntrel_process_info,syntrel_process_entry,argc-1,argv+1);
}
#endif
