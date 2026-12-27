// Exercise the real network reactor with an explicitly stalled file backend.
// This executable links tcp.cpp and the blob runtime without files.cpp.
#include "lang/tcp.hpp"
#include "lang/files.hpp"
#include "lang/file_runtime.h"
#include "../runtime/task_cancellation.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
std::atomic<int> stage=0;
void require(bool ok,const char* message) {
    if (!ok) {
        std::fprintf(stderr,"%s\n",message);
        std::exit(1);
    }
}
void await_stage(int n) {
    while (stage.load()<n && !lang::tasks::cancelled()) std::this_thread::yield();
}
}

// The first rendezvous stands for a blocked open. The next one holds a
// reservation while the worker is in read. Neither uses timing assumptions.
lang::files::ReadResult lang::files::read(std::string_view path,uint64_t,uint64_t,
                                          uint64_t& remaining,bool text,ReadGate gate) {
    require(path=="slow" && !text,"worker received private path");
    stage=1;
    await_stage(2);
    if (!gate.allow(gate.state,5)) return {SYNTREL_FILE_UNAVAILABLE};
    require(remaining==5,"worker has bounded allowance");
    stage=3;
    await_stage(4);
    if (tasks::cancelled()) return {SYNTREL_FILE_UNAVAILABLE};
    remaining-=5;
    return {SYNTREL_FILE_OK,"bytes"};
}

lang::files::ReadResult lang::files::read_at(std::string_view path,uint64_t offset,uint64_t count,
                                             uint64_t maximum,uint64_t headroom,uint64_t& remaining,ReadGate gate) {
    require(offset==123 && count==UINT64_MAX,"worker owns the original range");
    return read(path,maximum,headroom,remaining,false,gate);
}

syntrel_file_status lang::files::commit_blocks(std::string_view path,Blocks blocks,uint64_t& remaining,
                                        uint64_t expected,std::string_view prefix,bool replace) {
    require(path=="slow" && prefix=="xy" && blocks.count==2 && blocks.at(blocks.source,0)=="a" &&
            blocks.at(blocks.source,1)=="bc","pinned commit spans");
    require(replace==(expected==8),"operation kind");
    require(remaining==5 && (expected==7 || expected==8),"append allowance and guard");
    stage=1;
    await_stage(2);
    require(path=="slow" && prefix=="xy" && blocks.at(blocks.source,0)=="a" &&
            blocks.at(blocks.source,1)=="bc","commit spans survive caller release");
    if (tasks::cancelled()) return SYNTREL_FILE_UNAVAILABLE;
    remaining-=5;
    return SYNTREL_FILE_OK;
}

// Exercise the C interface used by compiled programs, including destruction
// of the arena that owns the worker's last references.
static void owned_blocks(bool replace,bool destroy) {
    auto* ctx=syntrel_blob_context_create(100,100);
    require(ctx,"blob context");
    auto make=[&](std::string_view bytes) {
        auto* blob=syntrel_blob_from_bytes(ctx,reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size(),0);
        require(blob,"allocate input");
        return blob;
    };
    auto drop=[&](syntrel_blob* blob) {
        require(blob && syntrel_blob_release_one(ctx,blob)==0,"release caller reference");
    };
    auto* path=make("slow");
    auto* prefix=make("xy");
    syntrel_blob* blocks[]={make("a"),make("bc")};
    uint64_t status=0,server=0,value=0,remaining=5;
    drop(syntrel_tcp_io(ctx,path,6,0,&status,&server,&remaining));
    require(!status && server,"open ABI server");
    stage=0;
    drop(syntrel_tcp_blocks(ctx,path,replace?23:20,server,replace?8:7,prefix,
                            reinterpret_cast<const uint8_t*>(blocks),2,&status,&value,&remaining));
    require(!status && !remaining,"reserve ABI write");
    drop(path);
    drop(prefix);
    for (auto* block:blocks) drop(block);
    await_stage(1);
    require(syntrel_blob_live(ctx)==9,"worker holds exactly the input payload");
    if (!destroy) {
        auto* empty=make("");
        drop(syntrel_tcp_io(ctx,empty,5,server,&status,&value,&remaining));
        drop(empty);
        require(!status && remaining==5 && !syntrel_blob_live(ctx),"close refunds and releases ABI inputs");
    }
    syntrel_blob_context_destroy(ctx);
}

int main() {
    using namespace lang::tcp;
    Context ctx;
    uint64_t remaining=10,live=0;
    ReadBudget budget{100,&remaining,&live,[](void* state,uint64_t amount)->std::shared_ptr<void>{
        auto* used=static_cast<uint64_t*>(state);
        *used+=amount;
        return {used,[amount](uint64_t* value){*value-=amount;}};
    }};
    const auto id=exchange(ctx,{},6,0).value;
    require(id,"server");
    auto call=[&](uint64_t op,std::string_view data={}) {
        return exchange(ctx,data,op,id,{}, {},budget);
    };
    int client=::socket(AF_INET,SOCK_STREAM,0);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(call(1).value);
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    require(client>=0 && ::connect(client,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0,"connect");
    auto roundtrip=[&](uint64_t wait=16) {
        require(::write(client,"?",1)==1,"client request");
        auto data=call(wait);
        require(data.status==10 && data.bytes=="?","request while file blocked");
        require(exchange(ctx,"!",8,data.value).status==0,"send");
        require(call(wait).status==11,"send completion while file blocked");
        char response;
        require(::read(client,&response,1)==1 && response=='!',"response before file");
    };
    auto submit=[&](uint64_t server,bool replace,std::string_view second) {
        Commit commit{replace?8u:7u,"xy",{"a",second}};
        auto pin=[](void*) -> std::shared_ptr<const char> {
            return {"slow",[](const char*){}};
        };
        return exchange(ctx,"slow",replace?23:20,server,{nullptr,pin},{},budget,&commit);
    };
    require(call(20,"bad").status==2,"reject malformed append");
    require(submit(id,false,"123456789").status==17,"reject before launch");
    for (bool replace:{false,true}) {
        stage=0;
        require(submit(id,replace,"bc").status==0,"start background commit");
        await_stage(1);
        require(remaining==5 && call(16).status==5 && call(15,"slow").status==5,"exclusive file slot");
        require(call(replace?21:24).status==5,"wrong completion type");
        roundtrip(replace?24:21);
        stage=2;
        auto done=call(replace?24:21);
        require(done.status==19 && done.value==1 && remaining==5,"deliver commit");
        remaining=10;
    }
    // Each denied handshake must wake and join the waiting worker without
    // debiting the caller. The same reactor must still accept the next job.
    for (int failure=0;failure<4;++failure) {
        stage=0;
        auto limited=budget;
        remaining=failure==1?4:10;
        if (failure==0) limited.maximum=4;
        if (failure==2) limited.reserve=[](void*,uint64_t)->std::shared_ptr<void>{return {};};
        if (failure==3) limited.reserve=[](void*,uint64_t)->std::shared_ptr<void>{throw std::bad_alloc();};
        require(call(15,"slow").status==0,"start denied read");
        await_stage(1);
        stage=2;
        auto denied=exchange(ctx,{},16,id,{},{},limited);
        require(denied.status==(failure==0?16u:failure==1?17u:18u),"reservation rejection");
        require(!live && remaining==(failure==1?4u:10u),"denied read preserves budgets");
        require(call(16).status==2,"no pending operation after rejection");
    }
    remaining=10;
    for (bool cancel:{false,true}) {
        stage=0;
        if (cancel) {
            require(call(15,"slow").status==0,"start background read");
        } else {
            ReadRange range{123,UINT64_MAX};
            budget.range=&range;
            require(call(25,"slow").status==0,"start background range");
            budget.range=nullptr;
        }
        await_stage(1);
        roundtrip();
        require(live==0,"no speculative reservation");
        stage=2;
        // A ready network event can win the race with the size notification.
        while (!live) roundtrip();
        await_stage(3);
        require(live==5 && remaining==(cancel?0u:5u),"accounted while in flight");
        roundtrip();
        if (cancel) {
            require(call(5).status==0 && !live && remaining==5,"join and refund unused credits on close");
        } else {
            stage=4;
            auto done=call(16);
            require(done.status==15 && done.bytes=="bytes" && !live,"deliver file and release");
        }
    }
    // Closing a server blocked on the append lock must join its worker,
    // release unused I/O credits and never report a successful commit.
    const auto another=exchange(ctx,{},6,0).value;
    require(another && remaining==5,"second server");
    stage=0;
    require(submit(another,false,"bc").status==0,"start held append");
    await_stage(1);
    require(remaining==0,"reserve before returning");
    require(exchange(ctx,{},5,another,{}, {},budget).status==0 && remaining==5,"cancel and refund append");
    // The last context reference can disappear without an explicit close.
    // Drop the caller's ownership before cancelling the worker. Its views must
    // stay valid until it exits, and must not keep the payload alive afterwards.
    for (bool replace:{false,true}) {
        Context pending;
        const auto server=exchange(pending,{},6,0).value;
        auto input=std::make_shared<const std::string>("slowxyabc");
        std::weak_ptr<const std::string> weak=input;
        auto pin=[](void* state)->std::shared_ptr<const char> {
            auto& owner=*static_cast<std::shared_ptr<const std::string>*>(state);
            return {owner,owner->data()};
        };
        std::string_view view=*input;
        Commit commit{replace?8u:7u,view.substr(4,2),{view.substr(6,1),view.substr(7)}};
        remaining=5;
        stage=0;
        require(exchange(pending,view.substr(0,4),replace?23:20,server,{&input,pin},{},budget,&commit).status==0,
                "start owned commit");
        input.reset();
        await_stage(1);
        require(!weak.expired(),"worker retains input");
        pending.reset();
        require(weak.expired(),"context teardown releases input");
    }
    ::close(client);
    for (bool replace:{false,true})
        for (bool destroy:{false,true}) owned_blocks(replace,destroy);
}
