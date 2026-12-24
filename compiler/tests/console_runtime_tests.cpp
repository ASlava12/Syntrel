#include "lang/console_runtime.h"
#include <array>
#include <iostream>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {
unsigned checks{};
void check(bool ok) { ++checks;if (!ok) throw std::runtime_error("console runtime contract failed"); }
struct Host {
    std::array<uint8_t,8> bytes{};
    uint64_t used{},calls{};
    int mode{};
    uint32_t expected_stream{NEW_LANG_CONSOLE_STDOUT};
    static int32_t write(void* user,uint32_t stream,const uint8_t* p,uint64_t n,uint64_t* done) {
        auto& host=*static_cast<Host*>(user);
        if (stream!=host.expected_stream) throw std::runtime_error("incorrect stream");
        ++host.calls;
        if (host.mode==2) return 1;
        if (host.mode==3) {*done=n+1;return 1;}
        if (host.mode==4) {*done=n-1;return 0;}
        if (host.mode==5) throw 7;
        if (host.mode==6) {*done=0;return 4;}
        *done=host.mode==1?1:n;
        if (*done>host.bytes.size()-host.used) throw std::runtime_error("trace overflow");
        for (uint64_t i=0;i<*done;++i) host.bytes[host.used++]=p[i];
        return host.mode==1?1:0;
    }
};
}
int main() {
    try {
        const uint8_t bytes[]={0,0xc3,0xa9};
        Host host;
        new_lang_console_sink sink{&host,Host::write};
        new_lang_console_context ctx;
        uint64_t total=99,progress=99;
        new_lang_console_init(&ctx,&sink,4,&total);
        check(total==0);
        check(new_lang_console_write(&ctx,bytes,3,1,&progress)==NEW_LANG_CONSOLE_OK);
        check(total==4 && progress==4 && host.used==4 && host.calls==2 && host.bytes[0]==0 && host.bytes[3]==10);
        check(new_lang_console_write(&ctx,bytes,1,0,&progress)==NEW_LANG_CONSOLE_BUDGET);
        check(total==4 && progress==0 && host.calls==2);
        host={};
        new_lang_console_init(&ctx,&sink,5,&total);
        check(new_lang_console_write_to(&ctx,99,bytes,1,0,&progress)==NEW_LANG_CONSOLE_BAD_SINK);
        check(progress==0 && !host.calls && ctx.remaining==5);
        check(new_lang_console_write(&ctx,bytes,1,0,&progress)==NEW_LANG_CONSOLE_OK);
        host.expected_stream=NEW_LANG_CONSOLE_STDERR;
        check(new_lang_console_write_to(&ctx,NEW_LANG_CONSOLE_STDERR,bytes,3,1,&progress)==NEW_LANG_CONSOLE_OK);
        check(total==5 && progress==4 && host.calls==3 && host.bytes[4]==10 && !ctx.remaining);
        check(new_lang_console_write(&ctx,bytes,1,0,&progress)==NEW_LANG_CONSOLE_BUDGET);
        host.mode=1;
        new_lang_console_init(&ctx,&sink,4,&total);
        check(new_lang_console_write_to(&ctx,NEW_LANG_CONSOLE_STDERR,bytes,3,1,&progress)==NEW_LANG_CONSOLE_FAILED);
        check(total==1 && progress==1 && host.calls==4 && !ctx.remaining);
        new_lang_console_init(&ctx,nullptr,0,&total);
        check(new_lang_console_write(&ctx,nullptr,0,0,&progress)==NEW_LANG_CONSOLE_OK);
        check(new_lang_console_write(&ctx,nullptr,0,1,&progress)==NEW_LANG_CONSOLE_UNAVAILABLE);
        check(total==0 && progress==0);
        host={};host.mode=1;
        new_lang_console_init(&ctx,&sink,4,&total);
        check(new_lang_console_write(&ctx,bytes,3,1,&progress)==NEW_LANG_CONSOLE_FAILED);
        check(total==1 && progress==1 && host.calls==1 && ctx.remaining==0);
        for (int mode=2;mode<=6;++mode) {
            host={};host.mode=mode;
            new_lang_console_init(&ctx,&sink,5,&total);
            check(new_lang_console_write(&ctx,bytes,3,1,&progress)==NEW_LANG_CONSOLE_BAD_SINK);
            check(total==0 && progress==0 && host.calls==1 && ctx.remaining==1);
        }
        host={};
        // Packed host counters, like older native ABI counters, need no
        // natural alignment; memcpy must not incur a typed unaligned load.
        alignas(8) std::array<uint8_t,9> counter{};
        void* raw=counter.data()+1;
        new_lang_console_init(&ctx,&sink,3,raw);
        check(new_lang_console_write(&ctx,bytes,3,0,&progress)==NEW_LANG_CONSOLE_OK);
        std::memcpy(&total,counter.data()+1,sizeof total);
        check(total==3 && progress==3);
        host={};
        new_lang_console_init(&ctx,&sink,UINT64_MAX,&total);
        check(new_lang_console_write(&ctx,bytes,UINT64_MAX,1,&progress)==NEW_LANG_CONSOLE_BUDGET);
        check(total==0 && progress==0 && host.calls==0 && ctx.remaining==UINT64_MAX);
        std::cout<<"Console runtime: "<<checks<<" checks, 0 failures\n";
    } catch (const std::exception& ex) {
        std::cerr<<ex.what()<<'\n';return 1;
    }
}
