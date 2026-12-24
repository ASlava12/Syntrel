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
struct Slot { new_lang_big* number; new_lang_blob* text; };
struct Work {
    new_lang_list* input;
    unsigned failed;
    new_lang_list* results[16]{};
    unsigned first_outcome=1,second_outcome=0;
    std::atomic<bool> second_ready{};
    bool both_failed{};
};
uint32_t run(void* data,uint32_t index,void* job) {
    auto& w=*static_cast<Work*>(data);
    auto* list=static_cast<new_lang_list*>(new_lang_task_copy(job,NEW_LANG_PAYLOAD_LIST,w.input,0));
    // A second copy backs a loan and must disappear before publication.
    new_lang_task_copy(job,NEW_LANG_PAYLOAD_LIST,w.input,1);
    if (new_lang_task_copy_status(job)) return 2;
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
    new_lang_list* input{};
    new_lang_blob* text{};
    std::atomic<bool> started{};
    unsigned visited{};
    bool cancelled{},aborted{},skipped{};
    std::chrono::steady_clock::time_point deadline;
};
thread_local Interrupted* copying=nullptr;
uint64_t measured(const uint8_t*) {
    if (copying && ++copying->visited==1) {
        copying->started=true;
        while (!new_lang_task_cancelled() && std::chrono::steady_clock::now()<copying->deadline)
            std::this_thread::yield();
        copying->cancelled=new_lang_task_cancelled();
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
        while (!new_lang_task_cancelled() && std::chrono::steady_clock::now()<w.deadline)
            std::this_thread::yield();
        auto* blob=new_lang_task_copy(job,NEW_LANG_PAYLOAD_BLOB,w.text,1);
        w.skipped=!blob && new_lang_task_copy_status(job)==NEW_LANG_TASK_LIMIT;
        return 2;
    }
    copying=&w;
    auto* out=new_lang_task_copy(job,NEW_LANG_PAYLOAD_LIST,w.input,0);
    copying=nullptr;
    w.aborted=!out && new_lang_task_copy_status(job)==NEW_LANG_TASK_LIMIT;
    return 2;
}
void test() {
    std::unique_ptr<new_lang_big_context,decltype(&new_lang_big_context_destroy)>
        numbers(new_lang_big_context_create(256,1<<20),new_lang_big_context_destroy);
    std::unique_ptr<new_lang_blob_context,decltype(&new_lang_blob_context_destroy)>
        texts(new_lang_blob_context_create(64,1<<20),new_lang_blob_context_destroy);
    std::unique_ptr<new_lang_list_context,decltype(&new_lang_list_context_destroy)>
        lists(new_lang_list_context_create(16,4096,4096,new_lang_big_domain(numbers.get()),
              new_lang_blob_domain(texts.get())),new_lang_list_context_destroy);
    const new_lang_list_leaf leaves[]={{offsetof(Slot,number),NEW_LANG_PAYLOAD_BIG},
                                       {offsetof(Slot,text),NEW_LANG_PAYLOAD_BLOB}};
    const new_lang_list_descriptor descriptor{sizeof(Slot),64,2,leaves,[](const uint8_t*)->uint64_t{return 14;}};
    uint8_t value=42;
    Slot item{new_lang_big_from_bits(numbers.get(),8,0,&value),
              new_lang_blob_from_bytes(texts.get(),&value,1,0)};
    auto* input=new_lang_list_create(lists.get(),&descriptor,reinterpret_cast<uint8_t*>(&item),1,0);
    require(input);
    auto release=[&](new_lang_list* list){
        new_lang_payload_ref ref{list,NEW_LANG_PAYLOAD_LIST};
        require(!new_lang_list_transfer(lists.get(),nullptr,0,&ref,1));
    };
    new_lang_payload_ref refs[]={{item.number,NEW_LANG_PAYLOAD_BIG},{item.text,NEW_LANG_PAYLOAD_BLOB}};
    require(!new_lang_list_transfer(lists.get(),nullptr,0,refs,2));
    auto initial=new_lang_list_live(lists.get());
    auto exercise=[&](unsigned width,unsigned failed,unsigned first,unsigned second) {
        Work work{input,failed};
        work.first_outcome=first;
        work.second_outcome=second;
        require(!new_lang_tasks_managed(run,&work,width,numbers.get(),new_lang_big_task_ops(),
            texts.get(),new_lang_blob_task_ops(),lists.get(),new_lang_list_task_ops()));
        require(!second || work.both_failed);
        auto count=failed==width?width:unsigned(first==1);
        require(new_lang_list_live(lists.get())==initial*(1+count));
        require(new_lang_list_physical(lists.get())==sizeof(Slot)*(1+count));
        for (unsigned k=0;k<width;++k) if (failed==width || (first==1 && failed==k)) {
            Slot copy;
            std::memcpy(&copy,new_lang_list_at(work.results[k],0),sizeof copy);
            require(copy.number!=item.number && copy.text!=item.text && new_lang_blob_data(copy.text)[0]==42);
            release(work.results[k]);
        }
        require(new_lang_list_live(lists.get())==initial && new_lang_blob_live(texts.get())==1);
        require(new_lang_big_live(numbers.get())==new_lang_big_payload(item.number));
    };
    for (unsigned width=2;width<=16;++width) {
        for (unsigned failed=0;failed<=width;++failed) exercise(width,failed,1,0);
        // Err/Err, Err/runtime, runtime/Err, runtime/runtime after a successful prefix.
        for (unsigned first:{1u,2u}) for (unsigned second:{1u,2u})
            exercise(width,(width-2)/2,first,second);
    }
    // Give each worker enough space to complete the copy without cancellation.
    constexpr unsigned size=1024;
    std::unique_ptr<new_lang_list_context,decltype(&new_lang_list_context_destroy)>
        large(new_lang_list_context_create(size,1<<20,0,new_lang_big_domain(numbers.get()),
              new_lang_blob_domain(texts.get())),new_lang_list_context_destroy);
    const new_lang_list_descriptor many{sizeof(Slot),64,2,leaves,measured};
    std::vector<Slot> slots(size,item);
    Interrupted w;
    w.text=item.text;
    w.input=new_lang_list_create(large.get(),&many,reinterpret_cast<uint8_t*>(slots.data()),size,0);
    require(w.input);
    auto big_live=new_lang_big_live(numbers.get()),blob_live=new_lang_blob_live(texts.get());
    auto live=new_lang_list_live(large.get());
    w.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    require(!new_lang_tasks_managed(interrupt,&w,3,numbers.get(),new_lang_big_task_ops(),
        texts.get(),new_lang_blob_task_ops(),large.get(),new_lang_list_task_ops()));
    require(w.cancelled && w.skipped && w.aborted && w.visited>0 && w.visited<=256);
    require(new_lang_big_live(numbers.get())==big_live && new_lang_blob_live(texts.get())==blob_live);
    require(new_lang_list_live(large.get())==live && new_lang_list_physical(large.get())==size*sizeof(Slot));
    new_lang_payload_ref original{w.input,NEW_LANG_PAYLOAD_LIST};
    require(!new_lang_list_transfer(large.get(),nullptr,0,&original,1));
    require(!new_lang_list_live(large.get()) && !new_lang_list_physical(large.get()));
    release(input);
    require(!new_lang_big_live(numbers.get()) && !new_lang_blob_live(texts.get()) &&
            !new_lang_list_live(lists.get()) && !new_lang_list_physical(lists.get()));
}
}
int main() {
    try {test();}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
