#include "lang/blob_runtime.h"
#include "lang/utf8.hpp"
#include <llvm/Support/ConvertUTF.h>
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <vector>

namespace {
void require(bool ok) {
    if (!ok) std::abort();
}

// Independent scalar decoder. Never assume the byte string is valid Text.
bool unicode(const uint8_t* bytes, size_t size) {
    const auto* cursor=bytes;
    size_t count=0;
    while (cursor!=bytes+size && llvm::isLegalUTF8Sequence(cursor,bytes+size)) {
        auto width=llvm::getUTF8SequenceSize(cursor,bytes+size);
        require(width && width<=size_t(bytes+size-cursor));
        cursor+=width;
        ++count;
    }
    auto scan=lang::utf8::scan({reinterpret_cast<const char*>(bytes),size});
    require(scan.scalars==count);
    if (cursor==bytes+size) {
        require(!scan.error && !scan.missing);
        return true;
    }
    require(scan.error==size_t(cursor-bytes));
    // A stream decoder may buffer the tail only if more bytes could repair it.
    // Ask LLVM whether a minimal legal completion exists for this prefix.
    unsigned missing=0;
    const auto left=size_t(bytes+size-cursor);
    if (left<4) {
        uint8_t completed[4]={*cursor,0x80,0x80,0x80};
        if (*cursor==0xe0) completed[1]=0xa0;
        if (*cursor==0xf0) completed[1]=0x90;
        std::copy_n(cursor,left,completed);
        if (llvm::isLegalUTF8Sequence(completed,completed+4)) {
            auto width=llvm::getUTF8SequenceSize(completed,completed+4);
            require(width>left);
            missing=unsigned(width-left);
        }
    }
    require(scan.missing==missing);
    return false;
}

void json(const uint8_t* data,size_t size,bool valid) {
    // At most six output bytes per input byte (control escapes), plus quotes.
    const auto maximum=6*size+2;
    std::unique_ptr<syntrel_blob_context,decltype(&syntrel_blob_context_destroy)>
        context(syntrel_blob_context_create(maximum,4*maximum),syntrel_blob_context_destroy);
    auto* ctx=context.get();
    require(ctx!=nullptr);
    auto release=[&](syntrel_blob* value) {
        require(syntrel_blob_transfer(ctx,nullptr,0,&value,1)==SYNTREL_OK);
    };
    auto roundtrip=[&](syntrel_blob* value) {
        auto* quoted=syntrel_blob_json_quote(ctx,value);
        require(quoted && syntrel_blob_byte_length(quoted)<=maximum);
        uint64_t next=0;
        auto* decoded=syntrel_blob_json_read(ctx,quoted,0,&next);
        require(decoded && next==syntrel_blob_byte_length(quoted));
        require(syntrel_blob_compare(value,decoded)==0);
        release(decoded);
        release(quoted);
        release(value);
    };
    if (valid) {
        auto* value=syntrel_blob_from_bytes(ctx,data,size,1);
        require(value!=nullptr);
        roundtrip(value);
    }
    // Force the parser past the opening quote, also with invalid raw UTF-8.
    std::vector<uint8_t> input(size+3);
    input[1]=input.back()='"';
    std::copy_n(data,size,input.begin()+2);
    auto* raw=syntrel_blob_from_bytes(ctx,input.data(),input.size(),0);
    require(raw!=nullptr);
    uint64_t next=UINT64_MAX;
    auto* token=syntrel_blob_json_read(ctx,raw,1,&next);
    require(syntrel_blob_status(ctx)==SYNTREL_OK);
    release(raw);
    if (token) {
        require(next>=3 && next<=input.size() && input[next-1]=='"');
        require(syntrel_blob_byte_length(token)<=next-3);
        require(unicode(syntrel_blob_data(token),syntrel_blob_byte_length(token)));
        roundtrip(token);
    } else require(!next);
    require(!syntrel_blob_live(ctx));
}

// A failed read must preserve the offset and payload account. A successful
// one consumes exactly one length-prefixed value and must round-trip.
void frame(const uint8_t* data, size_t size, uint64_t start, uint64_t limit, bool text) {
    std::unique_ptr<syntrel_blob_context,decltype(&syntrel_blob_context_destroy)>
        context(syntrel_blob_context_create(65536,limit),syntrel_blob_context_destroy);
    auto* ctx=context.get();
    require(ctx!=nullptr);
    uint64_t length=0;
    bool complete=start<=size && size-start>=8;
    if (complete) {
        for (int i=7;i>=0;--i) length=length*256+data[start+i];
        complete=length<=size-start-8;
    }
    bool valid=complete && (!text || unicode(data+start+8,length));
    auto offset=start;
    auto* value=syntrel_blob_decode(ctx,data,size,&offset,text);
    const auto charge=std::max<uint64_t>(1,length);
    if (!valid || charge>limit) {
        require(!value && offset==start && !syntrel_blob_live(ctx) && !syntrel_blob_peak(ctx));
        require(syntrel_blob_status(ctx)==(valid ? SYNTREL_BLOB_MEMORY : SYNTREL_BAD_ARGUMENT));
        return;
    }
    require(value && offset==start+8+length && syntrel_blob_live(ctx)==charge);
    require(syntrel_blob_encoded_size(value)==length+8);
    std::vector<uint8_t> output(length+8,0xa5);
    require(syntrel_blob_encode(value,output.data(),output.size()-1)==SYNTREL_OUTPUT_SIZE);
    require(std::all_of(output.begin(),output.end(),[](auto b){return b==0xa5;}));
    require(syntrel_blob_encode(value,output.data(),output.size())==SYNTREL_OK);
    require(std::equal(output.begin(),output.end(),data+start));
    require(syntrel_blob_transfer(ctx,nullptr,0,&value,1)==SYNTREL_OK && !syntrel_blob_live(ctx));
}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data,size_t size) {
    if (!size || size>65536) return 0;
    json(data,size,unicode(data,size));
    frame(data,size,0,65536,false);
    frame(data,size,data[0],65536,true);
    // Construct an unaligned valid header as well. Random headers usually
    // fail before the UTF-8 and allocation checks can run.
    std::vector<uint8_t> buffer(9+size);
    for (unsigned i=0;i<8;++i) buffer[1+i]=uint8_t(uint64_t(size)>>(8*i));
    std::copy_n(data,size,buffer.begin()+9);
    frame(buffer.data(),buffer.size(),1,size,true);
    frame(buffer.data(),buffer.size(),1,size,false);
    frame(buffer.data(),buffer.size(),1,size-1,false);
    return 0;
}
