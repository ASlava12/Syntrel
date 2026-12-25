#include "lang/task_runtime.h"
#include "lang/bigint_runtime.h"
#include "lang/blob_runtime.h"
#include "lang/list_runtime.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <iostream>

namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("task memory invariant failed");
}
struct Slot { syntrel_big* number; syntrel_blob* text; };
struct Work {
    syntrel_list* input;
    unsigned failed;
    syntrel_list* results[16]{};
    unsigned first_outcome=1,second_outcome=0;
    std::atomic<bool> second_ready{};
    bool both_failed{};
};
uint32_t run(void* data,uint32_t index,void* job) {
    auto& w=*static_cast<Work*>(data);
    auto* list=static_cast<syntrel_list*>(syntrel_task_copy(job,SYNTREL_PAYLOAD_LIST,w.input,0));
    // A second copy backs a loan and must disappear before publication.
    syntrel_task_copy(job,SYNTREL_PAYLOAD_LIST,w.input,1);
    if (syntrel_task_copy_status(job)) return 2;
    w.results[index]=list;
    // If two failures compete, force the later task to decide first.
    // Wait only in the earlier worker, with a bound in case thread creation fails.
    if (w.second_outcome && index==w.failed+1) {
        w.second_ready=true;
        return w.second_outcome;
    }
    if (index!=w.failed) return 0;
    if (w.second_outcome) {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (!w.second_ready && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
        w.both_failed=w.second_ready.load();
    }
    return w.first_outcome;
}
// Pause the second worker after it has cloned the first pair of dynamic
// leaves. The first worker then fails and the parent requests cancellation.
struct Interrupted {
    syntrel_list* input{};
    syntrel_blob* text{};
    std::atomic<bool> started{};
    unsigned visited{};
    bool cancelled{},aborted{},skipped{};
    std::chrono::steady_clock::time_point deadline;
};
thread_local Interrupted* copying=nullptr;
uint64_t measured(const uint8_t*) {
    if (copying && ++copying->visited==1) {
        copying->started=true;
        while (!syntrel_task_cancelled() && std::chrono::steady_clock::now()<copying->deadline)
            std::this_thread::yield();
        copying->cancelled=syntrel_task_cancelled();
    }
    return 14;
}
uint32_t interrupt(void* data,uint32_t index,void* job) {
    auto& w=*static_cast<Interrupted*>(data);
    if (!index) {
        while (!w.started && std::chrono::steady_clock::now()<w.deadline) std::this_thread::yield();
        return 2;
    }
    if (index==2) {
        while (!syntrel_task_cancelled() && std::chrono::steady_clock::now()<w.deadline)
            std::this_thread::yield();
        auto* blob=syntrel_task_copy(job,SYNTREL_PAYLOAD_BLOB,w.text,1);
        w.skipped=!blob && syntrel_task_copy_status(job)==SYNTREL_TASK_LIMIT;
        return 2;
    }
    copying=&w;
    auto* out=syntrel_task_copy(job,SYNTREL_PAYLOAD_LIST,w.input,0);
    copying=nullptr;
    w.aborted=!out && syntrel_task_copy_status(job)==SYNTREL_TASK_LIMIT;
    return 2;
}
void test() {
    std::unique_ptr<syntrel_big_context,decltype(&syntrel_big_context_destroy)>
        numbers(syntrel_big_context_create(256,1<<20),syntrel_big_context_destroy);
    std::unique_ptr<syntrel_blob_context,decltype(&syntrel_blob_context_destroy)>
        texts(syntrel_blob_context_create(64,1<<20),syntrel_blob_context_destroy);
    std::unique_ptr<syntrel_list_context,decltype(&syntrel_list_context_destroy)>
        lists(syntrel_list_context_create(16,4096,4096,syntrel_big_domain(numbers.get()),
              syntrel_blob_domain(texts.get())),syntrel_list_context_destroy);
    const syntrel_list_leaf leaves[]={{offsetof(Slot,number),SYNTREL_PAYLOAD_BIG},
                                       {offsetof(Slot,text),SYNTREL_PAYLOAD_BLOB}};
    const syntrel_list_descriptor descriptor{sizeof(Slot),64,2,leaves,[](const uint8_t*)->uint64_t{return 14;}};
    uint8_t value=42;
    Slot item{syntrel_big_from_bits(numbers.get(),8,0,&value),
              syntrel_blob_from_bytes(texts.get(),&value,1,0)};
    auto* input=syntrel_list_create(lists.get(),&descriptor,reinterpret_cast<uint8_t*>(&item),1,0);
    require(input);
    auto release=[&](syntrel_list* list){
        syntrel_payload_ref ref{list,SYNTREL_PAYLOAD_LIST};
        require(!syntrel_list_transfer(lists.get(),nullptr,0,&ref,1));
    };
    syntrel_payload_ref refs[]={{item.number,SYNTREL_PAYLOAD_BIG},{item.text,SYNTREL_PAYLOAD_BLOB}};
    require(!syntrel_list_transfer(lists.get(),nullptr,0,refs,2));
    auto initial=syntrel_list_live(lists.get());
    auto exercise=[&](unsigned width,unsigned failed,unsigned first,unsigned second) {
        Work work{input,failed};
        work.first_outcome=first;
        work.second_outcome=second;
        require(!syntrel_tasks_managed(run,&work,width,numbers.get(),syntrel_big_task_ops(),
            texts.get(),syntrel_blob_task_ops(),lists.get(),syntrel_list_task_ops()));
        require(!second || work.both_failed);
        auto count=failed==width?width:unsigned(first==1);
        require(syntrel_list_live(lists.get())==initial*(1+count));
        require(syntrel_list_physical(lists.get())==sizeof(Slot)*(1+count));
        for (unsigned k=0;k<width;++k) if (failed==width || (first==1 && failed==k)) {
            Slot copy;
            std::memcpy(&copy,syntrel_list_at(work.results[k],0),sizeof copy);
            require(copy.number!=item.number && copy.text!=item.text && syntrel_blob_data(copy.text)[0]==42);
            release(work.results[k]);
        }
        require(syntrel_list_live(lists.get())==initial && syntrel_blob_live(texts.get())==1);
        require(syntrel_big_live(numbers.get())==syntrel_big_payload(item.number));
    };
    for (unsigned width=2;width<=16;++width) {
        for (unsigned failed=0;failed<=width;++failed) exercise(width,failed,1,0);
        // Err/Err, Err/runtime, runtime/Err, runtime/runtime after a successful prefix.
        for (unsigned first:{1u,2u}) for (unsigned second:{1u,2u})
            exercise(width,(width-2)/2,first,second);
    }
    // Give each worker enough space to complete the copy without cancellation.
    constexpr unsigned size=1024;
    std::unique_ptr<syntrel_list_context,decltype(&syntrel_list_context_destroy)>
        large(syntrel_list_context_create(size,1<<20,0,syntrel_big_domain(numbers.get()),
              syntrel_blob_domain(texts.get())),syntrel_list_context_destroy);
    const syntrel_list_descriptor many{sizeof(Slot),64,2,leaves,measured};
    std::vector<Slot> slots(size,item);
    Interrupted w;
    w.text=item.text;
    w.input=syntrel_list_create(large.get(),&many,reinterpret_cast<uint8_t*>(slots.data()),size,0);
    require(w.input);
    auto big_live=syntrel_big_live(numbers.get()),blob_live=syntrel_blob_live(texts.get());
    auto live=syntrel_list_live(large.get());
    w.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    require(!syntrel_tasks_managed(interrupt,&w,3,numbers.get(),syntrel_big_task_ops(),
        texts.get(),syntrel_blob_task_ops(),large.get(),syntrel_list_task_ops()));
    require(w.cancelled && w.skipped && w.aborted && w.visited>0 && w.visited<=256);
    require(syntrel_big_live(numbers.get())==big_live && syntrel_blob_live(texts.get())==blob_live);
    require(syntrel_list_live(large.get())==live && syntrel_list_physical(large.get())==size*sizeof(Slot));
    syntrel_payload_ref original{w.input,SYNTREL_PAYLOAD_LIST};
    require(!syntrel_list_transfer(large.get(),nullptr,0,&original,1));
    require(!syntrel_list_live(large.get()) && !syntrel_list_physical(large.get()));
    release(input);
    require(!syntrel_big_live(numbers.get()) && !syntrel_blob_live(texts.get()) &&
            !syntrel_list_live(lists.get()) && !syntrel_list_physical(lists.get()));
}
}
int main() {
    try {test();}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
