#include "lang/task_runtime.h"
#include "lang/native_abi.h"
#include "task_scope.hpp"
#include "task_start.hpp"

#include "task_memory.hpp"
#include <vector>
#include <atomic>

#include "task_cancellation.hpp"
extern "C" uint32_t syntrel_task_cancelled() {
    return lang::tasks::cancelled();
}

extern "C" const uint32_t* syntrel_task_cancel_flag() {
    // Functions reachable from a worker can also run on the main thread.
    static const lang::tasks::Cancellation inactive;
    auto* active=lang::tasks::cancellation;
    return active?active->address():inactive.address();
}

extern "C" uint32_t syntrel_tasks_run(syntrel_task_callback worker,void* context,uint32_t count) {
    if (!worker || !context || count<2 || count>16) return SYNTREL_BAD_ARGUMENT;
    try {
        lang::tasks::Cancellation stop;
        bool failed[16]{};
        lang::tasks::Start start(count);
        lang::tasks::run_group(count,[&](unsigned i){
            lang::tasks::cancellation=&stop;
            lang::tasks::start=&start;
            failed[i]=worker(context,i)!=0;
            lang::tasks::start=nullptr;
            start.leave();
            lang::tasks::cancellation=nullptr;
        },[&](unsigned i){return failed[i];},[&]{stop.request();start.cancel();});
        return SYNTREL_OK;
    } catch (...) {
        return SYNTREL_TASK_LIMIT;
    }
}


namespace {
struct Job {
    lang::tasks::Memory memory;
    std::vector<syntrel_payload_ref> loans;
    uint32_t outcome{2}; // 0 success, 1 propagated Err, 2 runtime failure
};
struct Group {
    syntrel_managed_callback worker;
    void* frame;
    Job jobs[16]{};
};
}
extern "C" void* syntrel_task_context(void* job,uint32_t kind) {
    return static_cast<Job*>(job)->memory.contexts[kind];
}
extern "C" void* syntrel_task_copy(void* job,uint32_t kind,void* source,uint32_t borrow) {
    auto& j=*static_cast<Job*>(job);
    if (!j.memory.status && lang::tasks::cancelled()) {
        j.memory.status=SYNTREL_TASK_LIMIT;
        return nullptr;
    }
    try {
        auto* v=j.memory.copy(kind,source);
        if (v && borrow) j.loans.push_back({v,kind});
        return v;
    } catch (...) {
        j.memory.status=SYNTREL_TASK_LIMIT;
        return nullptr;
    }
}
extern "C" uint32_t syntrel_task_copy_status(void* job) {
    return static_cast<Job*>(job)->memory.status;
}
extern "C" uint32_t syntrel_tasks_managed(syntrel_managed_callback worker,void* frame,uint32_t count,
                                           void* big,const void* big_ops,void* blob,const void* blob_ops,
                                           void* list,const void* list_ops) {
    if (!worker || !frame || count<2 || count>16) return SYNTREL_BAD_ARGUMENT;
    void* parents[]={big,blob,list};
    const void* ops[]={big_ops,blob_ops,list_ops};
    Group group{worker,frame};
    uint32_t status=SYNTREL_OK;
    for (unsigned i=0;i<count && !status;++i) {
        auto& m=group.jobs[i].memory;
        for (unsigned k=0;k<3;++k) if (parents[k]) {
            m.ops[k]=static_cast<const lang::tasks::Domain*>(ops[k]);
            m.contexts[k]=m.ops[k]->fork(parents[k],m,i,count);
            if (!m.contexts[k]) {status=SYNTREL_TASK_LIMIT;break;}
        }
    }
    if (!status) status=syntrel_tasks_run([](void* context,uint32_t i) {
        auto& g=*static_cast<Group*>(context);
        auto& job=g.jobs[i];
        job.outcome=g.worker(g.frame,i,&job);
        if (job.outcome<2) for (auto r:job.loans)
            job.memory.ops[r.kind]->drop(job.memory.contexts[r.kind],r.value);
        return job.outcome;
    },&group,count);
    // A conservative bound independent of overlap between the peaks.
    // The shares were carved out of the same parent headroom.
    if (!status) for (unsigned k=0;k<3;++k) if (auto* a=group.jobs[0].memory.parents[k]) {
        auto peak=a->live;
        for (unsigned i=0;i<count;++i) peak+=group.jobs[i].memory.accounts[k]->peak;
        a->peak=std::max(a->peak,peak);
    }
    unsigned first=0;
    while (first<count && !group.jobs[first].outcome) ++first;
    // Do not publish successful prefixes on a propagating exit. Their
    // values and all unobserved results are reclaimed with their regions.
    for (unsigned i=0;i<count;++i) {
        auto& job=group.jobs[i];
        bool publish=!status && (first==count || (first==i && job.outcome==1));
        for (int k=2;k>=0;--k) if (auto* c=job.memory.contexts[k])
            job.memory.ops[k]->finish(parents[k],c,publish,i<=first);
    }
    return status;
}
