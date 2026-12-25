#include "lang/console_runtime.h"
#include <cstring>

void syntrel_console_init(syntrel_console_context* ctx,const syntrel_console_sink* sink,
                           uint64_t limit,void* written) {
    *ctx={sink,limit,0,written};
    if (written) std::memcpy(written,&ctx->accepted,sizeof ctx->accepted);
}
int32_t syntrel_console_write(syntrel_console_context* ctx,const uint8_t* bytes,uint64_t size,
                              int32_t line,uint64_t* progress) {
    return syntrel_console_write_to(ctx,SYNTREL_CONSOLE_STDOUT,bytes,size,line,progress);
}
int32_t syntrel_console_write_to(syntrel_console_context* ctx,uint32_t stream,const uint8_t* bytes,
                                 uint64_t size,int32_t line,uint64_t* progress) {
    *progress=0;
    if (stream!=SYNTREL_CONSOLE_STDOUT && stream!=SYNTREL_CONSOLE_STDERR) return SYNTREL_CONSOLE_BAD_SINK;
    if (size && !bytes) return SYNTREL_CONSOLE_BAD_SINK;
    if (!size && !line) return SYNTREL_CONSOLE_OK;
    if (!ctx->sink || !ctx->sink->write) return SYNTREL_CONSOLE_UNAVAILABLE;
    const uint64_t extra=line?1:0;
    if (size>ctx->remaining || extra>ctx->remaining-size) return SYNTREL_CONSOLE_BUDGET;
    ctx->remaining-=size+extra;
    auto chunk=[&](const uint8_t* data,uint64_t length)->int32_t {
        if (!length) return SYNTREL_CONSOLE_OK;
        uint64_t count=UINT64_MAX;
        int32_t status;
        try { status=ctx->sink->write(ctx->sink->user,stream,data,length,&count); }
        catch (...) { return SYNTREL_CONSOLE_BAD_SINK; }
        if (count>length || (status!=0 && status!=1) || (status==0 && count!=length))
            return SYNTREL_CONSOLE_BAD_SINK;
        *progress+=count;
        ctx->accepted+=count;
        if (ctx->written) std::memcpy(ctx->written,&ctx->accepted,sizeof ctx->accepted);
        return status==0?SYNTREL_CONSOLE_OK:SYNTREL_CONSOLE_FAILED;
    };
    auto result=chunk(bytes,size);
    if (result==SYNTREL_CONSOLE_OK && line) {
        const uint8_t lf=10;
        result=chunk(&lf,1);
    }
    return result;
}
