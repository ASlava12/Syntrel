#include "aot_build.hpp"
#include <iostream>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <libproc.h>
#elif defined(__linux__)
#include <dirent.h>
#include <fstream>
#endif

namespace lang {
namespace {
using Counter=std::optional<std::uint64_t>;
struct Usage {
    Counter peak,outputs;
};
#if defined(__APPLE__) || defined(__linux__)
Usage usage(int who) {
    struct rusage u{};
    if (getrusage(who,&u)!=0) return {};
    Usage result;
    if (u.ru_maxrss>0) {
        result.peak=static_cast<std::uint64_t>(u.ru_maxrss);
#ifdef __linux__
        *result.peak*=1024;
#endif
    }
    if (u.ru_oublock>=0) result.outputs=u.ru_oublock;
    return result;
}
#endif
struct Process {
    Counter rss,fds,writes;
    const char* scope="unavailable";
};
Process current_process() {
    Process result;
#ifdef __APPLE__
    struct rusage_info_v4 info{};
    if (::proc_pid_rusage(getpid(),RUSAGE_INFO_V4,reinterpret_cast<rusage_info_t*>(&info))==0) {
        result.rss=info.ri_resident_size;
        result.writes=info.ri_diskio_byteswritten;
        result.scope="self";
    }
    // Ask for actual entries. A size probe alone includes spare capacity.
    struct proc_fdinfo entries[1024];
    const int size=proc_pidinfo(getpid(),PROC_PIDLISTFDS,0,entries,sizeof entries);
    if (size>0 && static_cast<std::size_t>(size)<sizeof entries) result.fds=size/sizeof(entries[0]);
#elif defined(__linux__)
    if (auto* dir=opendir("/proc/self/fd")) {
        std::size_t count=0;
        errno=0;
        while (auto* entry=readdir(dir)) if (entry->d_name[0]!='.') ++count;
        if (!errno && count) result.fds=count-1; // omit the directory itself
        closedir(dir);
    }
    std::ifstream status("/proc/self/statm");
    std::uint64_t pages,resident;
    const long page=sysconf(_SC_PAGESIZE);
    if (page>0 && status>>pages>>resident) result.rss=resident*static_cast<std::uint64_t>(page);
    std::ifstream io("/proc/self/io");
    std::string name;
    std::uint64_t value;
    while (io>>name>>value) if (name=="write_bytes:") {
        result.writes=value;
        result.scope="self_and_waited_children";
        break;
    }
#endif
    return result;
}
}

void print_session_resources(std::size_t requests,bool ok,std::size_t semantic,std::size_t objects,
                             const LinkMetrics& link) {
    Usage self,children;
#if defined(__APPLE__) || defined(__linux__)
    self=usage(RUSAGE_SELF);
    children=usage(RUSAGE_CHILDREN);
#endif
    auto process=current_process();
    std::cout<<"{\"requests\":"<<requests<<",\"ok\":"<<(ok?"true":"false")
             <<",\"semantic_bytes\":"<<semantic<<",\"object_bytes\":"<<objects
             <<",\"transport\":\""<<link.transport<<"\",\"report_transport\":\""<<link.report_transport<<"\",\"write_scope\":\""<<process.scope<<'"';
    auto field=[](const char* name,Counter value) {
        std::cout<<",\""<<name<<"\":";
        if (value) std::cout<<*value;
        else std::cout<<"null";
    };
    field("archive_bytes",link.archive_bytes);
    field("report_bytes",link.report_bytes);
    field("published_bytes",link.published_bytes);
    field("rss_bytes",process.rss);
    field("peak_rss_bytes",self.peak);
    field("children_peak_rss_bytes",children.peak);
    field("open_fds",process.fds);
    field("os_write_bytes",process.writes);
    field("output_blocks",self.outputs);
    field("children_output_blocks",children.outputs);
    std::cout<<"}\n"<<std::flush;
}
}
