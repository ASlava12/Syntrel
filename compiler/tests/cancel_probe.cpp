// Test-only adapter for the first group in task_resource_cleanup.lsyn.
// Keep the real scheduler, worker ABI, cancellation loads and domain cleanup.
#include "lang/blob_runtime.h"
#include "lang/task_runtime.h"
#include "../runtime/task_memory.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#endif

namespace {
using lang::tasks::Domain;
using lang::tasks::Memory;
void require(bool ok,int line) {
    if (!ok) {
        std::fprintf(stderr,"cancellation probe failed at line %d\n",line);
        std::abort();
    }
}
#define CHECK(expr) require((expr),__LINE__)

struct Probe {
    syntrel_managed_callback worker;
    void* frame;
    const Domain* original;
    unsigned threshold;
    std::atomic<bool> ready{};
    unsigned polls{};
    bool observed{},returned{},finished{},first_released{};
    void* child{};
    syntrel_blob* copy{};
};
thread_local Probe* active=nullptr;
thread_local bool tail_worker=false;

void* copy_blob(void* ctx,Memory& memory,const void* source) {
    auto* value=active->original->copy(ctx,memory,source);
    if (tail_worker) {
        CHECK(value && value!=source && !active->copy);
        active->copy=static_cast<syntrel_blob*>(value);
    }
    return value;
}

void finish_blob(void* parent,void* ctx,bool publish,bool observed) {
    const bool tail=ctx==active->child;
    if (tail) {
        CHECK(active->returned && !active->finished && !publish && !observed);
        CHECK(syntrel_blob_live(static_cast<syntrel_blob_context*>(ctx))>0);
#if __has_feature(address_sanitizer)
        CHECK(!__asan_address_is_poisoned(active->copy));
#endif
    } else {
        // The first task propagated Err and returned its loan normally.
        CHECK(publish && observed && !active->first_released);
        CHECK(!syntrel_blob_live(static_cast<syntrel_blob_context*>(ctx)));
        active->first_released=true;
    }
    active->original->finish(parent,ctx,publish,observed);
    if (tail) {
#if __has_feature(address_sanitizer)
        CHECK(__asan_address_is_poisoned(active->copy));
        CHECK(__asan_address_is_poisoned(ctx));
#endif
        active->finished=true;
    }
}

uint32_t dispatch(void* data,uint32_t index,void* job) {
    auto& p=*static_cast<Probe*>(data);
    active=&p;
    tail_worker=index==1;
    if (tail_worker) p.child=syntrel_task_context(job,SYNTREL_PAYLOAD_BLOB);
    auto result=p.worker(p.frame,index,job);
    if (!index) {
        CHECK(result==1);
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        while (!p.ready.load()) {
            CHECK(std::chrono::steady_clock::now()<deadline);
            std::this_thread::yield();
        }
    } else {
        CHECK(result==2 && p.observed && syntrel_task_cancelled());
        p.returned=true;
    }
    active=nullptr;
    tail_worker=false;
    return result;
}
}

extern "C" void syntrel_probe_poll(uint32_t flag) {
    auto* p=active;
    if (!p || !tail_worker) return;
    if (flag) {
        CHECK(p->ready.load());
        p->observed=true;
    } else if (++p->polls==p->threshold) {
        CHECK(p->copy && syntrel_blob_live(static_cast<syntrel_blob_context*>(p->child))>0);
        CHECK(syntrel_blob_payload(p->copy)==6 && !std::memcmp(syntrel_blob_data(p->copy),"failed",6));
        p->ready=true;
    }
}

extern "C" uint32_t syntrel_probe_managed(syntrel_managed_callback fn,void* frame,uint32_t count,
        void* big,const void* big_ops,void* blob,const void* blob_ops,void* list,const void* list_ops) {
    static bool first=true;
    if (!first) return syntrel_tasks_managed(fn,frame,count,big,big_ops,blob,blob_ops,list,list_ops);
    first=false;
    CHECK(count==2 && blob && blob_ops);
    const auto* arg=std::getenv("SYNTREL_PROBE_POLLS");
    CHECK(arg);
    Probe p{fn,frame,static_cast<const Domain*>(blob_ops),unsigned(std::atoi(arg))};
    CHECK(p.threshold>0);
    Domain tracked=*p.original;
    tracked.copy=copy_blob;
    tracked.finish=finish_blob;
    auto* parent=static_cast<syntrel_blob_context*>(blob);
    const auto before=syntrel_blob_live(parent);
    active=&p;
    auto status=syntrel_tasks_managed(dispatch,&p,count,big,big_ops,blob,&tracked,list,list_ops);
    active=nullptr;
    CHECK(!status && p.first_released && p.finished && before && syntrel_blob_live(parent)==before);
    std::fprintf(stderr,"poll threshold %u reached, cancelled and released\n",p.threshold);
    return status;
}
