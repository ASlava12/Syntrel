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

struct syntrel_blob {
    std::string data;
    std::uint64_t refs{1};
    syntrel_blob *previous{},*next{};
};
struct syntrel_blob_context {
    std::uint64_t maximum;
    syntrel_payload_account account;
    syntrel_payload_domain domain{};
    std::int32_t status{SYNTREL_OK};
    syntrel_blob* head{};
    std::shared_ptr<lang::files::Readers> streams{};
};
namespace {
using lang::maximum_blob_bytes;
uint64_t charge(uint64_t size) { return std::max<uint64_t>(1,size); }
syntrel_blob* fail(syntrel_blob_context* c,int32_t status) { c->status=status;return nullptr; }
bool fits(syntrel_blob_context* c,uint64_t size) {
    if (size>c->maximum) { fail(c,SYNTREL_BLOB_BYTES);return false; }
    if (charge(size)>c->account.limit-c->account.live) { fail(c,SYNTREL_BLOB_MEMORY);return false; }
    return true;
}
template<class Build>
syntrel_blob* create(syntrel_blob_context* c,uint64_t size,const Build& build) {
    if (!fits(c,size)) return nullptr;
    try {
        auto value=std::make_unique<syntrel_blob>();
        build(value->data);
        value->next=c->head;
        if (c->head) c->head->previous=value.get();
        c->head=value.get();
        c->account.live+=charge(size);
        c->account.peak=std::max(c->account.peak,c->account.live);
        c->status=SYNTREL_OK;
        return value.release();
    } catch (const std::bad_alloc&) {return fail(c,SYNTREL_BLOB_MEMORY);}
      catch (const std::length_error&) {return fail(c,SYNTREL_BLOB_MEMORY);}
}
void unlink(syntrel_blob_context* c,syntrel_blob* v) {
    if (v->previous) v->previous->next=v->next;else c->head=v->next;
    if (v->next) v->next->previous=v->previous;
    delete v;
}
}
std::shared_ptr<lang::files::Readers>& lang::detail::streams(syntrel_blob_context* context) {
    return context->streams;
}
syntrel_blob* lang::detail::adopt_blob(syntrel_blob_context* context,std::string&& bytes) {
    return create(context,bytes.size(),[&](std::string& data){data=std::move(bytes);});
}
extern "C" {
syntrel_blob_context* syntrel_blob_context_create(uint64_t maximum,uint64_t live) {
    if (maximum>maximum_blob_bytes) return nullptr;
    auto* c=new(std::nothrow) syntrel_blob_context{maximum,{live,0,0}};
    if (c) {
        static const syntrel_payload_ops ops{
            [](const void* v){return syntrel_blob_payload(static_cast<const syntrel_blob*>(v));},
            [](void* v){++static_cast<syntrel_blob*>(v)->refs;},
            [](void* ctx,void* v){auto* p=static_cast<syntrel_blob*>(v);if (--p->refs==0) unlink(static_cast<syntrel_blob_context*>(ctx),p);}
        };
        c->domain={c,&c->account,&ops,maximum};
    }
    return c;
}
void syntrel_blob_context_destroy(syntrel_blob_context* c) {
    if (!c) return;
    while (c->head) unlink(c,c->head);
    delete c;
}
const syntrel_payload_domain* syntrel_blob_domain(syntrel_blob_context* c) {return &c->domain;}
int32_t syntrel_blob_status(const syntrel_blob_context* c) {return c->status;}
uint64_t syntrel_blob_live(const syntrel_blob_context* c) {return c->account.live;}
uint64_t syntrel_blob_peak(const syntrel_blob_context* c) {return c->account.peak;}
uint64_t syntrel_blob_payload(const syntrel_blob* v) {return v?charge(v->data.size()):0;}
uint64_t syntrel_blob_encoded_size(const syntrel_blob* v) {return 8+v->data.size();}
syntrel_blob* syntrel_blob_from_bytes(syntrel_blob_context* c,const uint8_t* bytes,uint64_t size,int32_t text) {
    if (size && !bytes) return fail(c,SYNTREL_BAD_ARGUMENT);
    if (size>maximum_blob_bytes) return fail(c,SYNTREL_BLOB_BYTES);
    auto view=size?std::string_view(reinterpret_cast<const char*>(bytes),static_cast<std::size_t>(size)):std::string_view{};
    if (text && !lang::utf8::valid(view)) return fail(c,SYNTREL_BAD_ARGUMENT);
    return create(c,size,[&](std::string& data){data.assign(view);});
}
syntrel_blob* syntrel_blob_decode(syntrel_blob_context* c,const uint8_t* bytes,uint64_t size,uint64_t* offset,int32_t text) {
    if (!bytes || !offset || *offset>size || size-*offset<8) return fail(c,SYNTREL_BAD_ARGUMENT);
    auto start=*offset;
    uint64_t count=0;
    for (unsigned i=0;i<8;++i) count|=static_cast<uint64_t>(bytes[start+i])<<(8*i);
    if (count>size-start-8) return fail(c,SYNTREL_BAD_ARGUMENT);
    auto* value=syntrel_blob_from_bytes(c,bytes+start+8,count,text);
    if (value) *offset=start+8+count;
    return value;
}
int32_t syntrel_blob_encode(const syntrel_blob* v,uint8_t* bytes,uint64_t capacity) {
    auto size=static_cast<uint64_t>(v->data.size());
    if (!bytes || capacity<8+size) return SYNTREL_OUTPUT_SIZE;
    for (unsigned i=0;i<8;++i) bytes[i]=static_cast<uint8_t>(size>>(8*i));
    if (size) std::memcpy(bytes+8,v->data.data(),static_cast<std::size_t>(size));
    return SYNTREL_OK;
}
syntrel_blob* syntrel_blob_join_list(syntrel_blob_context* c,const syntrel_blob* separator,
                                       const uint8_t* slots,uint64_t count) {
    if (!separator || (count && !slots) || count>SIZE_MAX/sizeof(syntrel_blob*)) return fail(c,SYNTREL_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {
        syntrel_blob* value;
        std::memcpy(&value,slots+index*sizeof(value),sizeof(value));
        return value->data;
    };
    auto size=lang::sequence::join_size(count,separator->data,c->maximum,part);
    if (!size) return fail(c,SYNTREL_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,separator->data,part);
    });
}
syntrel_blob* syntrel_blob_join(syntrel_blob_context* c,syntrel_blob* const* parts,uint64_t count) {
    if (!parts || count<2 || count>lang::maximum_text_join_parts) return fail(c,SYNTREL_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {return parts[index]->data;};
    auto size=lang::sequence::join_size(count,{},c->maximum,part);
    if (!size) return fail(c,SYNTREL_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,{},part);
    });
}
syntrel_blob* syntrel_blob_from_integer(syntrel_blob_context* c,const uint8_t* bytes,uint32_t width,int32_t is_signed) {
    if (!width || !bytes) return fail(c,SYNTREL_INTERNAL);
    if (width>lang::maximum_bigint_bits) return fail(c,SYNTREL_DECIMAL_LIMIT);
    try {
        auto text=lang::decimal::bits(bytes,width,is_signed!=0);
        return create(c,text.size(),[&](std::string& data){data=std::move(text);});
    } catch (const std::bad_alloc&) {
        return fail(c,SYNTREL_BLOB_MEMORY);
    }
}
syntrel_blob* syntrel_blob_concat(syntrel_blob_context* c,const syntrel_blob* a,const syntrel_blob* b) {
    if (a->data.size()>c->maximum || b->data.size()>c->maximum-a->data.size()) return fail(c,SYNTREL_BLOB_BYTES);
    auto size=a->data.size()+b->data.size();
    return create(c,size,[&](std::string& data){data.reserve(size);data.append(a->data);data.append(b->data);});
}
int32_t syntrel_blob_compare(const syntrel_blob* a,const syntrel_blob* b) {
    int order=a->data.compare(b->data);return order<0?-1:order>0?1:0;
}
uint32_t syntrel_blob_index(const syntrel_blob* v,int64_t index,int32_t text) {
    return lang::sequence::index(v->data,text!=0,index).value_or(UINT32_MAX);
}
syntrel_blob* syntrel_blob_slice(syntrel_blob_context* c,const syntrel_blob* v,uint32_t mask,
                                   int64_t start,int64_t stop,int64_t step,int32_t text) {
    if (mask>7) return fail(c,SYNTREL_INTERNAL);
    auto units=v->data.size();
    if (text) {
        auto count=lang::utf8::scalar_count(v->data);
        if (!count) return fail(c,SYNTREL_BAD_ARGUMENT);
        units=*count;
    }
    auto [p,unicode]=lang::sequence::blob_plan(v->data,units,mask,start,stop,step);
    if (p.error!=lang::sequence::Error::None)
        return fail(c,p.error==lang::sequence::Error::Bounds?SYNTREL_SLICE_BOUNDS:SYNTREL_SLICE_STEP);
    auto size=lang::sequence::output_size(v->data,unicode,p);
    return create(c,size,[&](std::string& data) {
        data.reserve(size);
        lang::sequence::walk(v->data,unicode,p,[&](auto piece){data.append(piece);});
    });
}
syntrel_blob* syntrel_blob_from_scalar(syntrel_blob_context* c,uint32_t value) {
    if (!lang::utf8::scalar(value)) return fail(c,SYNTREL_INTERNAL);
    auto size=value<0x80?1u:value<0x800?2u:value<0x10000?3u:4u;
    return create(c,size,[&](std::string& text){lang::utf8::append_scalar(text,value);});
}
const uint8_t* syntrel_blob_data(const syntrel_blob* v) {return reinterpret_cast<const uint8_t*>(v->data.data());}
uint64_t syntrel_blob_find(const syntrel_blob* v,const syntrel_blob* pattern,uint64_t start) {
    return lang::sequence::find_bytes(v->data,pattern->data,start).value_or(UINT64_MAX);
}
syntrel_blob* syntrel_blob_json_quote(syntrel_blob_context* c,const syntrel_blob* text) {
    auto size=lang::json_string::quote(text->data);
    return create(c,size,[&](std::string& out) {
        out.reserve(size);
        lang::json_string::quote(text->data,&out);
    });
}
syntrel_blob* syntrel_blob_json_read(syntrel_blob_context* c,const syntrel_blob* data,uint64_t start,uint64_t* next) {
    *next=0;
    auto token=lang::json_string::read(data->data,start);
    if (!token) return fail(c,SYNTREL_OK);
    auto* value=create(c,token->bytes,[&](std::string& out) {
        out.reserve(token->bytes);
        lang::json_string::read(data->data,start,&out);
    });
    if (value) *next=token->next;
    return value;
}
uint64_t syntrel_blob_skip_any(const syntrel_blob* v,const syntrel_blob* values,uint64_t start) {
    return lang::sequence::skip_any_byte(v->data,values->data,start);
}
uint64_t syntrel_blob_find_any(const syntrel_blob* v,const syntrel_blob* needles,uint64_t start) {
    return lang::sequence::find_any_byte(v->data,needles->data,start).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_count_byte(const syntrel_blob* v,uint32_t byte) {
    return std::count_if(v->data.begin(),v->data.end(),[byte](unsigned char c){return c==byte;});
}
uint64_t syntrel_blob_byte_length(const syntrel_blob* v) {return v->data.size();}
uint64_t syntrel_blob_text_next(const syntrel_blob* v,uint64_t offset) {
    auto next=lang::sequence::text_next(v->data,offset);
    return next && next->next<=(UINT64_MAX>>21)?(next->next<<21)|next->scalar:UINT64_MAX;
}
uint32_t syntrel_blob_text_next_wide(const syntrel_blob* v,uint64_t offset,uint64_t* end) {
    auto next=lang::sequence::text_next(v->data,offset);
    if (!next) return UINT32_MAX;
    *end=next->next;
    return next->scalar;
}
uint64_t syntrel_blob_text_bounds_wide(const syntrel_blob* v,uint64_t offset,uint32_t trim,uint64_t* end) {
    const auto [start,stop]=lang::sequence::text_bounds(v->data,offset,trim!=0);
    *end=stop;
    return start;
}
uint64_t syntrel_blob_text_bounds(const syntrel_blob* v,uint64_t offset,uint32_t trim) {
    const auto [start,stop]=lang::sequence::text_bounds(v->data,offset,trim!=0);
    if (stop>UINT32_MAX) return UINT64_MAX;
    return (static_cast<uint64_t>(start)<<32)|stop;
}
uint64_t syntrel_blob_scalar_length(const syntrel_blob* v) {return lang::utf8::scalar_count(v->data).value_or(0);}
uint64_t syntrel_blob_utf8_error_offset(const syntrel_blob* v) {
    auto result=lang::utf8::scan(v->data);
    return result.error?static_cast<uint64_t>(*result.error):UINT64_MAX;
}
int32_t syntrel_blob_is_utf8(const syntrel_blob* v) {return syntrel_blob_utf8_error_offset(v)==UINT64_MAX?1:0;}
int32_t syntrel_blob_transfer(syntrel_blob_context* c,syntrel_blob* const* acquire,uint64_t n,syntrel_blob* const* release,uint64_t m) {
    uint64_t post=c->account.live;
    for (uint64_t i=0;i<m;++i) if (release[i]) {
        auto bytes=syntrel_blob_payload(release[i]);
        if (bytes>post) return c->status=SYNTREL_INTERNAL;
        post-=bytes;
    }
    for (uint64_t i=0;i<n;++i) if (acquire[i]) {
        auto bytes=syntrel_blob_payload(acquire[i]);
        if (bytes>c->account.limit-post) return c->status=SYNTREL_BLOB_MEMORY;
        post+=bytes;
    }
    for (uint64_t i=0;i<n;++i) if (acquire[i]) ++acquire[i]->refs;
    for (uint64_t i=0;i<m;++i) if (release[i] && --release[i]->refs==0) unlink(c,release[i]);
    c->account.live=post;c->account.peak=std::max(c->account.peak,post);
    return c->status=SYNTREL_OK;
}
}

extern "C" const void* syntrel_blob_task_ops() {
    using namespace lang::tasks;
    static const Domain ops{
        [](void* p,Memory& m,unsigned i,unsigned n)->void* {
            auto* parent=static_cast<syntrel_blob_context*>(p);
            auto* c=syntrel_blob_context_create(parent->maximum,credit(parent->account,i,n));
            if (c) m.leaves[1]=&c->domain;
            if (c) {m.parents[1]=&parent->account;m.accounts[1]=&c->account;}
            return c;
        },
        [](void* ctx,Memory& m,const void* input)->void* {
            auto* c=static_cast<syntrel_blob_context*>(ctx);
            auto* source=static_cast<const syntrel_blob*>(input);
            auto* v=syntrel_blob_from_bytes(c,syntrel_blob_data(source),source->data.size(),0);
            if (!v) m.status=c->status;
            return v;
        },
        [](void* ctx,void* value) {
            auto* v=static_cast<syntrel_blob*>(value);
            syntrel_blob_transfer(static_cast<syntrel_blob_context*>(ctx),nullptr,0,&v,1);
        },
        [](void* p,void* ctx,bool publish,bool) {
            auto* c=static_cast<syntrel_blob_context*>(ctx);
            if (publish) adopt(static_cast<syntrel_blob_context*>(p),c,&syntrel_blob::previous);
            syntrel_blob_context_destroy(c);
        }
    };
    return &ops;
}
