#include "blob_storage.hpp"
#include "task_memory.hpp"
#include "lang/blob_runtime.h"
#include "lang/utf8.hpp"
#include "lang/decimal.hpp"
#include "lang/execution_limits.hpp"
#include "lang/sequence.hpp"
#include "lang/json_string.hpp"
#include <algorithm>
#include <cstring>
#include <new>
#include <string>
#include <memory>
#include <stdexcept>

struct new_lang_blob {
    std::string data;
    std::uint64_t refs{1};
    new_lang_blob *previous{},*next{};
};
struct new_lang_blob_context {
    std::uint64_t maximum;
    new_lang_payload_account account;
    new_lang_payload_domain domain{};
    std::int32_t status{NEW_LANG_OK};
    new_lang_blob* head{};
    std::shared_ptr<lang::files::Readers> streams{};
};
namespace {
using lang::maximum_blob_bytes;
uint64_t charge(uint64_t size) { return std::max<uint64_t>(1,size); }
new_lang_blob* fail(new_lang_blob_context* c,int32_t status) { c->status=status;return nullptr; }
bool fits(new_lang_blob_context* c,uint64_t size) {
    if (size>c->maximum) { fail(c,NEW_LANG_BLOB_BYTES);return false; }
    if (charge(size)>c->account.limit-c->account.live) { fail(c,NEW_LANG_BLOB_MEMORY);return false; }
    return true;
}
template<class Build>
new_lang_blob* create(new_lang_blob_context* c,uint64_t size,const Build& build) {
    if (!fits(c,size)) return nullptr;
    try {
        auto value=std::make_unique<new_lang_blob>();
        build(value->data);
        value->next=c->head;
        if (c->head) c->head->previous=value.get();
        c->head=value.get();
        c->account.live+=charge(size);
        c->account.peak=std::max(c->account.peak,c->account.live);
        c->status=NEW_LANG_OK;
        return value.release();
    } catch (const std::bad_alloc&) {return fail(c,NEW_LANG_BLOB_MEMORY);}
      catch (const std::length_error&) {return fail(c,NEW_LANG_BLOB_MEMORY);}
}
void unlink(new_lang_blob_context* c,new_lang_blob* v) {
    if (v->previous) v->previous->next=v->next;else c->head=v->next;
    if (v->next) v->next->previous=v->previous;
    delete v;
}
}
std::shared_ptr<lang::files::Readers>& lang::detail::streams(new_lang_blob_context* context) {
    return context->streams;
}
new_lang_blob* lang::detail::adopt_blob(new_lang_blob_context* context,std::string&& bytes) {
    return create(context,bytes.size(),[&](std::string& data){data=std::move(bytes);});
}
extern "C" {
new_lang_blob_context* new_lang_blob_context_create(uint64_t maximum,uint64_t live) {
    if (maximum>maximum_blob_bytes) return nullptr;
    auto* c=new(std::nothrow) new_lang_blob_context{maximum,{live,0,0}};
    if (c) {
        static const new_lang_payload_ops ops{
            [](const void* v){return new_lang_blob_payload(static_cast<const new_lang_blob*>(v));},
            [](void* v){++static_cast<new_lang_blob*>(v)->refs;},
            [](void* ctx,void* v){auto* p=static_cast<new_lang_blob*>(v);if (--p->refs==0) unlink(static_cast<new_lang_blob_context*>(ctx),p);}
        };
        c->domain={c,&c->account,&ops,maximum};
    }
    return c;
}
void new_lang_blob_context_destroy(new_lang_blob_context* c) {
    if (!c) return;
    while (c->head) unlink(c,c->head);
    delete c;
}
const new_lang_payload_domain* new_lang_blob_domain(new_lang_blob_context* c) {return &c->domain;}
int32_t new_lang_blob_status(const new_lang_blob_context* c) {return c->status;}
uint64_t new_lang_blob_live(const new_lang_blob_context* c) {return c->account.live;}
uint64_t new_lang_blob_peak(const new_lang_blob_context* c) {return c->account.peak;}
uint64_t new_lang_blob_payload(const new_lang_blob* v) {return v?charge(v->data.size()):0;}
uint64_t new_lang_blob_encoded_size(const new_lang_blob* v) {return 8+v->data.size();}
new_lang_blob* new_lang_blob_from_bytes(new_lang_blob_context* c,const uint8_t* bytes,uint64_t size,int32_t text) {
    if (size && !bytes) return fail(c,NEW_LANG_BAD_ARGUMENT);
    if (size>maximum_blob_bytes) return fail(c,NEW_LANG_BLOB_BYTES);
    auto view=size?std::string_view(reinterpret_cast<const char*>(bytes),static_cast<std::size_t>(size)):std::string_view{};
    if (text && !lang::utf8::valid(view)) return fail(c,NEW_LANG_BAD_ARGUMENT);
    return create(c,size,[&](std::string& data){data.assign(view);});
}
new_lang_blob* new_lang_blob_decode(new_lang_blob_context* c,const uint8_t* bytes,uint64_t size,uint64_t* offset,int32_t text) {
    if (!bytes || !offset || *offset>size || size-*offset<8) return fail(c,NEW_LANG_BAD_ARGUMENT);
    auto start=*offset;
    uint64_t count=0;
    for (unsigned i=0;i<8;++i) count|=static_cast<uint64_t>(bytes[start+i])<<(8*i);
    if (count>size-start-8) return fail(c,NEW_LANG_BAD_ARGUMENT);
    auto* value=new_lang_blob_from_bytes(c,bytes+start+8,count,text);
    if (value) *offset=start+8+count;
    return value;
}
int32_t new_lang_blob_encode(const new_lang_blob* v,uint8_t* bytes,uint64_t capacity) {
    auto size=static_cast<uint64_t>(v->data.size());
    if (!bytes || capacity<8+size) return NEW_LANG_OUTPUT_SIZE;
    for (unsigned i=0;i<8;++i) bytes[i]=static_cast<uint8_t>(size>>(8*i));
    if (size) std::memcpy(bytes+8,v->data.data(),static_cast<std::size_t>(size));
    return NEW_LANG_OK;
}
new_lang_blob* new_lang_blob_join_list(new_lang_blob_context* c,const new_lang_blob* separator,
                                       const uint8_t* slots,uint64_t count) {
    if (!separator || (count && !slots) || count>SIZE_MAX/sizeof(new_lang_blob*)) return fail(c,NEW_LANG_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {
        new_lang_blob* value;
        std::memcpy(&value,slots+index*sizeof(value),sizeof(value));
        return value->data;
    };
    auto size=lang::sequence::join_size(count,separator->data,c->maximum,part);
    if (!size) return fail(c,NEW_LANG_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,separator->data,part);
    });
}
new_lang_blob* new_lang_blob_join(new_lang_blob_context* c,new_lang_blob* const* parts,uint64_t count) {
    if (!parts || count<2 || count>lang::maximum_text_join_parts) return fail(c,NEW_LANG_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {return parts[index]->data;};
    auto size=lang::sequence::join_size(count,{},c->maximum,part);
    if (!size) return fail(c,NEW_LANG_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,{},part);
    });
}
new_lang_blob* new_lang_blob_from_integer(new_lang_blob_context* c,const uint8_t* bytes,uint32_t width,int32_t is_signed) {
    if (!width || !bytes) return fail(c,NEW_LANG_INTERNAL);
    if (width>lang::maximum_bigint_bits) return fail(c,NEW_LANG_DECIMAL_LIMIT);
    try {
        auto text=lang::decimal::bits(bytes,width,is_signed!=0);
        return create(c,text.size(),[&](std::string& data){data=std::move(text);});
    } catch (const std::bad_alloc&) {
        return fail(c,NEW_LANG_BLOB_MEMORY);
    }
}
new_lang_blob* new_lang_blob_concat(new_lang_blob_context* c,const new_lang_blob* a,const new_lang_blob* b) {
    if (a->data.size()>c->maximum || b->data.size()>c->maximum-a->data.size()) return fail(c,NEW_LANG_BLOB_BYTES);
    auto size=a->data.size()+b->data.size();
    return create(c,size,[&](std::string& data){data.reserve(size);data.append(a->data);data.append(b->data);});
}
int32_t new_lang_blob_compare(const new_lang_blob* a,const new_lang_blob* b) {
    int order=a->data.compare(b->data);return order<0?-1:order>0?1:0;
}
uint32_t new_lang_blob_index(const new_lang_blob* v,int64_t index,int32_t text) {
    return lang::sequence::index(v->data,text!=0,index).value_or(UINT32_MAX);
}
new_lang_blob* new_lang_blob_slice(new_lang_blob_context* c,const new_lang_blob* v,uint32_t mask,
                                   int64_t start,int64_t stop,int64_t step,int32_t text) {
    if (mask>7) return fail(c,NEW_LANG_INTERNAL);
    auto units=v->data.size();
    if (text) {
        auto count=lang::utf8::scalar_count(v->data);
        if (!count) return fail(c,NEW_LANG_BAD_ARGUMENT);
        units=*count;
    }
    auto [p,unicode]=lang::sequence::blob_plan(v->data,units,mask,start,stop,step);
    if (p.error!=lang::sequence::Error::None)
        return fail(c,p.error==lang::sequence::Error::Bounds?NEW_LANG_SLICE_BOUNDS:NEW_LANG_SLICE_STEP);
    auto size=lang::sequence::output_size(v->data,unicode,p);
    return create(c,size,[&](std::string& data) {
        data.reserve(size);
        lang::sequence::walk(v->data,unicode,p,[&](auto piece){data.append(piece);});
    });
}
new_lang_blob* new_lang_blob_from_scalar(new_lang_blob_context* c,uint32_t value) {
    if (!lang::utf8::scalar(value)) return fail(c,NEW_LANG_INTERNAL);
    auto size=value<0x80?1u:value<0x800?2u:value<0x10000?3u:4u;
    return create(c,size,[&](std::string& text){lang::utf8::append_scalar(text,value);});
}
const uint8_t* new_lang_blob_data(const new_lang_blob* v) {return reinterpret_cast<const uint8_t*>(v->data.data());}
uint64_t new_lang_blob_find(const new_lang_blob* v,const new_lang_blob* pattern,uint64_t start) {
    return lang::sequence::find_bytes(v->data,pattern->data,start).value_or(UINT64_MAX);
}
new_lang_blob* new_lang_blob_json_quote(new_lang_blob_context* c,const new_lang_blob* text) {
    auto size=lang::json_string::quote(text->data);
    return create(c,size,[&](std::string& out) {
        out.reserve(size);
        lang::json_string::quote(text->data,&out);
    });
}
new_lang_blob* new_lang_blob_json_read(new_lang_blob_context* c,const new_lang_blob* data,uint64_t start,uint64_t* next) {
    *next=0;
    auto token=lang::json_string::read(data->data,start);
    if (!token) return fail(c,NEW_LANG_OK);
    auto* value=create(c,token->bytes,[&](std::string& out) {
        out.reserve(token->bytes);
        lang::json_string::read(data->data,start,&out);
    });
    if (value) *next=token->next;
    return value;
}
uint64_t new_lang_blob_skip_any(const new_lang_blob* v,const new_lang_blob* values,uint64_t start) {
    return lang::sequence::skip_any_byte(v->data,values->data,start);
}
uint64_t new_lang_blob_find_any(const new_lang_blob* v,const new_lang_blob* needles,uint64_t start) {
    return lang::sequence::find_any_byte(v->data,needles->data,start).value_or(UINT64_MAX);
}
uint64_t new_lang_blob_count_byte(const new_lang_blob* v,uint32_t byte) {
    return std::count_if(v->data.begin(),v->data.end(),[byte](unsigned char c){return c==byte;});
}
uint64_t new_lang_blob_byte_length(const new_lang_blob* v) {return v->data.size();}
uint64_t new_lang_blob_text_next(const new_lang_blob* v,uint64_t offset) {
    auto next=lang::sequence::text_next(v->data,offset);
    return next && next->next<=(UINT64_MAX>>21)?(next->next<<21)|next->scalar:UINT64_MAX;
}
uint32_t new_lang_blob_text_next_wide(const new_lang_blob* v,uint64_t offset,uint64_t* end) {
    auto next=lang::sequence::text_next(v->data,offset);
    if (!next) return UINT32_MAX;
    *end=next->next;
    return next->scalar;
}
uint64_t new_lang_blob_text_bounds_wide(const new_lang_blob* v,uint64_t offset,uint32_t trim,uint64_t* end) {
    const auto [start,stop]=lang::sequence::text_bounds(v->data,offset,trim!=0);
    *end=stop;
    return start;
}
uint64_t new_lang_blob_text_bounds(const new_lang_blob* v,uint64_t offset,uint32_t trim) {
    const auto [start,stop]=lang::sequence::text_bounds(v->data,offset,trim!=0);
    if (stop>UINT32_MAX) return UINT64_MAX;
    return (static_cast<uint64_t>(start)<<32)|stop;
}
uint64_t new_lang_blob_scalar_length(const new_lang_blob* v) {return lang::utf8::scalar_count(v->data).value_or(0);}
uint64_t new_lang_blob_utf8_error_offset(const new_lang_blob* v) {
    auto result=lang::utf8::scan(v->data);
    return result.error?static_cast<uint64_t>(*result.error):UINT64_MAX;
}
int32_t new_lang_blob_is_utf8(const new_lang_blob* v) {return new_lang_blob_utf8_error_offset(v)==UINT64_MAX?1:0;}
int32_t new_lang_blob_transfer(new_lang_blob_context* c,new_lang_blob* const* acquire,uint64_t n,new_lang_blob* const* release,uint64_t m) {
    uint64_t post=c->account.live;
    for (uint64_t i=0;i<m;++i) if (release[i]) {
        auto bytes=new_lang_blob_payload(release[i]);
        if (bytes>post) return c->status=NEW_LANG_INTERNAL;
        post-=bytes;
    }
    for (uint64_t i=0;i<n;++i) if (acquire[i]) {
        auto bytes=new_lang_blob_payload(acquire[i]);
        if (bytes>c->account.limit-post) return c->status=NEW_LANG_BLOB_MEMORY;
        post+=bytes;
    }
    for (uint64_t i=0;i<n;++i) if (acquire[i]) ++acquire[i]->refs;
    for (uint64_t i=0;i<m;++i) if (release[i] && --release[i]->refs==0) unlink(c,release[i]);
    c->account.live=post;c->account.peak=std::max(c->account.peak,post);
    return c->status=NEW_LANG_OK;
}
}

extern "C" const void* new_lang_blob_task_ops() {
    using namespace lang::tasks;
    static const Domain ops{
        [](void* p,Memory& m,unsigned i,unsigned n)->void* {
            auto* parent=static_cast<new_lang_blob_context*>(p);
            auto* c=new_lang_blob_context_create(parent->maximum,credit(parent->account,i,n));
            if (c) m.leaves[1]=&c->domain;
            if (c) {m.parents[1]=&parent->account;m.accounts[1]=&c->account;}
            return c;
        },
        [](void* ctx,Memory& m,const void* input)->void* {
            auto* c=static_cast<new_lang_blob_context*>(ctx);
            auto* source=static_cast<const new_lang_blob*>(input);
            auto* v=new_lang_blob_from_bytes(c,new_lang_blob_data(source),source->data.size(),0);
            if (!v) m.status=c->status;
            return v;
        },
        [](void* ctx,void* value) {
            auto* v=static_cast<new_lang_blob*>(value);
            new_lang_blob_transfer(static_cast<new_lang_blob_context*>(ctx),nullptr,0,&v,1);
        },
        [](void* p,void* ctx,bool publish,bool) {
            auto* c=static_cast<new_lang_blob_context*>(ctx);
            if (publish) adopt(static_cast<new_lang_blob_context*>(p),c,&new_lang_blob::previous);
            new_lang_blob_context_destroy(c);
        }
    };
    return &ops;
}
