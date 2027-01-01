#include "blob_storage.hpp"
#include "blob_cache.hpp"
#include "task_memory.hpp"
#include "lang/blob_runtime.h"
#include "lang/data_profile.hpp"
#include "lang/utf8.hpp"
#include "lang/decimal.hpp"
#include "lang/execution_limits.hpp"
#include "lang/sequence.hpp"
#include "lang/json_string.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <string>
#include <memory>
#include <stdexcept>

struct syntrel_blob_context {
    std::uint64_t maximum;
    syntrel_payload_account account;
    syntrel_payload_domain domain{};
    std::int32_t status{SYNTREL_OK};
    std::uint64_t denied{},charged{};
    lang::detail::LiveCharge rejection{};
    bool minimum{};
    syntrel_blob* head{};
    // Only the live chain moves to a parent when a task publishes its result.
    // Spare nodes belong to this context and never retain large buffers.
    std::array<std::unique_ptr<syntrel_blob>,16> spare{};
    unsigned available{};
    // Separate storage so an empty result never inherits a heap buffer.
    lang::detail::BlobCache buffers{};
    std::shared_ptr<lang::child_process::Registry> children{};
    lang::tcp::Context sockets{};
    std::shared_ptr<lang::files::Readers> streams{};
};
namespace {
using lang::maximum_blob_bytes;
uint64_t charge(uint64_t size) { return std::max<uint64_t>(1,size); }
using lang::detail::LiveCharge;
syntrel_blob* fail(syntrel_blob_context* c,int32_t status) {
    // Allocation failures have the same status, but no denied logical charge.
    c->rejection=LiveCharge::None;
    c->status=status;
    return nullptr;
}
int32_t deny_live(syntrel_blob_context* c,uint64_t requested,uint64_t charged,LiveCharge reason) {
    c->denied=requested;
    c->charged=charged;
    c->rejection=reason;
    return c->status=SYNTREL_BLOB_MEMORY;
}
syntrel_blob* deny_bytes(syntrel_blob_context* c,uint64_t size,bool minimum=false) {
    c->denied=size;
    c->minimum=minimum;
    return fail(c,SYNTREL_BLOB_BYTES);
}
bool fits(syntrel_blob_context* c,uint64_t size,LiveCharge reason) {
    if (size>c->maximum) { deny_bytes(c,size);return false; }
    if (charge(size)>c->account.limit-c->account.live) {
        deny_live(c,charge(size),c->account.live,reason);
        return false;
    }
    return true;
}
std::unique_ptr<syntrel_blob> take_node(syntrel_blob_context* c,uint64_t size) {
    if (auto node=c->buffers.take(size)) return node;
    return c->available?std::move(c->spare[--c->available]):std::make_unique<syntrel_blob>();
}
template<class Build>
syntrel_blob* create_node(syntrel_blob_context* c,uint64_t size,const Build& build,uint64_t scalars,
                          LiveCharge reason=LiveCharge::Value) {
    if (!fits(c,size,reason)) return nullptr;
    try {
        auto value=take_node(c,size);
        build(*value);
        value->reset(scalars);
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
template<class Build>
syntrel_blob* create(syntrel_blob_context* c,uint64_t size,const Build& build,uint64_t scalars=UINT64_MAX,
                     LiveCharge reason=LiveCharge::Value) {
    return create_node(c,size,[&](syntrel_blob& value) {
        build(value.buffer());
        value.publish();
    },scalars,reason);
}
// Compare with the original allocation, never the preceding slice. A chain
// of successively smaller views must not pin a disproportionate buffer.
syntrel_blob* range_copy(syntrel_blob_context* c,const syntrel_blob* source,std::string_view bytes,uint64_t scalars) {
    if (bytes.size()>=syntrel_blob::share_min) {
        auto* owner=source->shared();
        if (owner && (*owner)->capacity()-bytes.size()<=bytes.size()/8) {
            return create_node(c,bytes.size(),[&](syntrel_blob& value) {
                value.publish_range(*owner,bytes);
            },scalars);
        }
    }
    return create(c,bytes.size(),[&](std::string& out){out.assign(bytes);},scalars);
}
void unlink(syntrel_blob_context* c,syntrel_blob* v) {
    if (v->previous) v->previous->next=v->next;else c->head=v->next;
    if (v->next) v->next->previous=v->previous;
    if (v->shared()) { delete v; return; }
    auto capacity=v->buffer().capacity();
    const bool small=capacity<=std::string{}.capacity();
    if (capacity>lang::detail::BlobCache::limit || (small && c->available==c->spare.size())) {
        delete v;
        return;
    }
    v->recycle();
    v->previous=v->next=nullptr;
    if (small) c->spare[c->available++].reset(v);
    else c->buffers.put(std::unique_ptr<syntrel_blob>(v));
}
// Specialize the common small batches while sharing the validation and
// commit order with the general case. A null slot costs nothing.
template<int Retain=-1,int Drop=-1>
int32_t transfer_refs(syntrel_blob_context* c,syntrel_blob* const* acquire,syntrel_blob* const* release,
                      uint64_t n=0,uint64_t m=0) {
    const uint64_t retained=Retain<0?n:Retain;
    const uint64_t dropped=Drop<0?m:Drop;
    uint64_t post=c->account.live;
    for (uint64_t i=0;i<dropped;++i) if (release[i]) {
        auto bytes=syntrel_blob_payload(release[i]);
        if (bytes>post) return c->status=SYNTREL_INTERNAL;
        post-=bytes;
    }
    for (uint64_t i=0;i<retained;++i) if (acquire[i]) {
        auto bytes=syntrel_blob_payload(acquire[i]);
        if (bytes>c->account.limit-post) return deny_live(c,bytes,post,LiveCharge::Retain);
        post+=bytes;
    }
    for (uint64_t i=0;i<retained;++i) if (acquire[i]) acquire[i]->retain();
    for (uint64_t i=0;i<dropped;++i) if (release[i] && release[i]->release()) unlink(c,release[i]);
    c->account.live=post;c->account.peak=std::max(c->account.peak,post);
    return c->status=SYNTREL_OK;
}
}
syntrel_blob* lang::detail::fail_blob(syntrel_blob_context* c,int32_t status) { return fail(c,status); }
std::shared_ptr<lang::child_process::Registry>& lang::detail::children(syntrel_blob_context* c) { return c->children; }
lang::tcp::Context& lang::detail::sockets(syntrel_blob_context* c) { return c->sockets; }
std::shared_ptr<lang::files::Readers>& lang::detail::streams(syntrel_blob_context* context) {
    return context->streams;
}
syntrel_blob* lang::detail::adopt_blob(syntrel_blob_context* context,std::string&& bytes,uint64_t scalars) {
    return create(context,bytes.size(),[&](std::string& data){data=std::move(bytes);},scalars);
}
static lang::utf8::Scan scan_blob(const syntrel_blob* value) {
    auto known=value->cached_scalars();
    if (known!=UINT64_MAX) return {static_cast<std::size_t>(known),{}};
    auto result=lang::utf8::scan(value->view());
    if (!result.error) value->remember(result.scalars);
    return result;
}
extern "C" {
syntrel_blob_context* syntrel_blob_context_create_v2(uint64_t maximum,uint64_t live) {
    return syntrel_blob_context_create(maximum,live);
}
syntrel_blob_context* syntrel_blob_context_create(uint64_t maximum,uint64_t live) {
    if (maximum>maximum_blob_bytes) return nullptr;
    auto* c=new(std::nothrow) syntrel_blob_context{maximum,{live,0,0}};
    if (c) {
        static const syntrel_payload_ops ops{
            [](const void* v){return syntrel_blob_payload(static_cast<const syntrel_blob*>(v));},
            [](void* v){static_cast<syntrel_blob*>(v)->retain();},
            [](void* ctx,void* v){auto* p=static_cast<syntrel_blob*>(v);if (p->release()) unlink(static_cast<syntrel_blob_context*>(ctx),p);}
        };
        c->domain={c,&c->account,&ops,maximum};
    }
    return c;
}
void syntrel_blob_context_destroy(syntrel_blob_context* c) {
    if (!c) return;
    // Queued writes release blob references into this context, including
    // during abnormal process teardown. Drain them before freeing the arena.
    c->children.reset();
    c->sockets.reset();
    while (c->head) unlink(c,c->head);
    delete c;
}
const syntrel_payload_domain* syntrel_blob_domain(syntrel_blob_context* c) {return &c->domain;}
int32_t syntrel_blob_status(const syntrel_blob_context* c) {return c->status;}
void syntrel_blob_byte_error(const syntrel_blob_context* c,uint64_t* needed,uint64_t* minimum,uint64_t* limit) {
    *needed=c->denied;
    *minimum=c->minimum;
    *limit=c->maximum;
}
uint32_t syntrel_blob_live_error(const syntrel_blob_context* c,uint64_t* requested,uint64_t* charged,uint64_t* limit) {
    if (c->status!=SYNTREL_BLOB_MEMORY || c->rejection==LiveCharge::None) return 0;
    *requested=c->denied;
    *charged=c->charged;
    *limit=c->account.limit;
    return static_cast<uint32_t>(c->rejection);
}
uint64_t syntrel_blob_live(const syntrel_blob_context* c) {return c->account.live;}
uint64_t syntrel_blob_peak(const syntrel_blob_context* c) {return c->account.peak;}
uint64_t syntrel_blob_payload(const syntrel_blob* v) {return v?charge(v->view().size()):0;}
uint64_t syntrel_blob_encoded_size(const syntrel_blob* v) {return 8+v->view().size();}
syntrel_blob* syntrel_blob_from_bytes(syntrel_blob_context* c,const uint8_t* bytes,uint64_t size,int32_t text) {
    if (size && !bytes) return fail(c,SYNTREL_BAD_ARGUMENT);
    if (size>maximum_blob_bytes) return deny_bytes(c,size);
    auto view=size?std::string_view(reinterpret_cast<const char*>(bytes),static_cast<std::size_t>(size)):std::string_view{};
    uint64_t scalars=UINT64_MAX;
    if (text) {
        auto checked=lang::utf8::scan(view);
        if (checked.error) return fail(c,SYNTREL_BAD_ARGUMENT);
        scalars=checked.scalars;
    }
    return create(c,size,[&](std::string& data){data.assign(view);},scalars);
}
syntrel_blob* syntrel_blob_decode(syntrel_blob_context* c,const uint8_t* bytes,uint64_t size,uint64_t* offset,int32_t text) {
    if (!bytes || !offset || size>SIZE_MAX || *offset>size || size-*offset<8) return fail(c,SYNTREL_BAD_ARGUMENT);
    auto start=*offset;
    uint64_t count=0;
    for (unsigned i=0;i<8;++i) count|=static_cast<uint64_t>(bytes[start+i])<<(8*i);
    if (count>size-start-8) return fail(c,SYNTREL_BAD_ARGUMENT);
    auto* value=syntrel_blob_from_bytes(c,bytes+start+8,count,text);
    if (value) *offset=start+8+count;
    return value;
}
int32_t syntrel_blob_encode(const syntrel_blob* v,uint8_t* bytes,uint64_t capacity) {
    auto size=static_cast<uint64_t>(v->view().size());
    if (!bytes || capacity<8+size) return SYNTREL_OUTPUT_SIZE;
    for (unsigned i=0;i<8;++i) bytes[i]=static_cast<uint8_t>(size>>(8*i));
    if (size) std::memcpy(bytes+8,v->view().data(),static_cast<std::size_t>(size));
    return SYNTREL_OK;
}
syntrel_blob* syntrel_blob_join_list(syntrel_blob_context* c,const syntrel_blob* separator,
                                       const uint8_t* slots,uint64_t count) {
    if (!separator || (count && !slots) || count>SIZE_MAX/sizeof(syntrel_blob*)) return fail(c,SYNTREL_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {
        syntrel_blob* value;
        std::memcpy(&value,slots+index*sizeof(value),sizeof(value));
        return value->view();
    };
    auto size=lang::sequence::join_size(count,separator->view(),c->maximum,part,&c->denied,&c->minimum);
    if (!size) return fail(c,SYNTREL_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,separator->view(),part);
    },UINT64_MAX,LiveCharge::Join);
}
syntrel_blob* syntrel_blob_join(syntrel_blob_context* c,syntrel_blob* const* parts,uint64_t count) {
    if (!parts || count<2 || count>lang::maximum_text_join_parts) return fail(c,SYNTREL_INTERNAL);
    auto part=[&](std::size_t index)->std::string_view {return parts[index]->view();};
    auto size=lang::sequence::join_size(count,{},c->maximum,part,&c->denied,&c->minimum);
    if (!size) return fail(c,SYNTREL_BLOB_BYTES);
    return create(c,*size,[&](std::string& data) {
        lang::sequence::append_join(data,*size,count,{},part);
    },UINT64_MAX,LiveCharge::Join);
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
    // Both inputs are individually bounded by PTRDIFF_MAX-1.
    auto size=a->view().size()+b->view().size();
    return create(c,size,[&](std::string& data) {
        data.reserve(size);data.append(a->view());data.append(b->view());
    },UINT64_MAX,LiveCharge::Concat);
}
// Published ranges stay immutable. Extend only into unused bytes of a
// fixed allocation. Each result gets its own length and scalar-count cache.
syntrel_blob* syntrel_blob_concat_reserved(syntrel_blob_context* c,const syntrel_blob* a,const syntrel_blob* b,
                                           uint64_t seed,uint64_t capacity,uint32_t prepend) {
    auto fallback=[&]{return syntrel_blob_concat(c,a,b);};
    auto* old=prepend?b:a;
    auto part=(prepend?a:b)->view();
    auto n=old->data.length;
    if (a==b || part.empty() || capacity>SYNTREL_BLOB_RESERVE_BYTES || capacity>c->maximum ||
        n>capacity || part.size()>capacity-n) return fallback();
    // The capacity check above bounds both the sum and the view on 32-bit hosts.
    static_assert(SYNTREL_BLOB_RESERVE_BYTES<=SIZE_MAX);
    const auto size=static_cast<std::size_t>(n+part.size());
    if (n==seed && capacity>size && capacity<=c->account.limit-c->account.live) {
        auto result=create_node(c,size,[&](syntrel_blob& value) {
            auto storage=std::make_shared<std::string>(capacity,'\0');
            auto base=storage->data();
            auto out=base+(prepend?capacity-size:0);
            if (a->data.length) std::memcpy(out,a->data.bytes,a->data.length);
            if (b->data.length) std::memcpy(out+a->data.length,b->data.bytes,b->data.length);
            value.publish_range(std::move(storage),{out,size},base);
        },UINT64_MAX,LiveCharge::Concat);
        return result?result:fallback();
    }
    auto base=old->reservation;
    if (!base || old->low!=1) return fallback();
    auto high=old->high.load(std::memory_order_relaxed);
    if ((high && !(old->cacheable() && (high&syntrel_blob::cached))) ||
        old->owner.use_count()!=1 || old->owner->size()!=capacity ||
        old->data.bytes!=base+(prepend?capacity-n:0)) return fallback();
    return create_node(c,size,[&](syntrel_blob& value) {
        auto out=base+(prepend?capacity-size:0);
        std::memcpy(prepend?out:base+n,part.data(),part.size());
        value.publish_range(old->owner,{out,size},base);
    },UINT64_MAX,LiveCharge::Concat);
}
int32_t syntrel_blob_compare(const syntrel_blob* a,const syntrel_blob* b) {
    int order=a->view().compare(b->view());return order<0?-1:order>0?1:0;
}
uint32_t syntrel_blob_index(const syntrel_blob* v,int64_t index,int32_t text) {
    return lang::sequence::index(v->view(),text!=0,index).value_or(UINT32_MAX);
}
// Only inspect short slices whose count fits the inline cache. Overlapping
// loads stay within the selected range. A high bit leaves UTF-8 unchecked.
static uint64_t short_ascii_count(const char* bytes,uint64_t size) {
    if (size<3 || size>16) return UINT64_MAX;
    if (size>=8) {
        uint64_t first,last;
        std::memcpy(&first,bytes,8);
        std::memcpy(&last,bytes+size-8,8);
        return (first|last)&0x8080808080808080ULL?UINT64_MAX:size;
    }
    if (size>=4) {
        uint32_t first,last;
        std::memcpy(&first,bytes,4);
        std::memcpy(&last,bytes+size-4,4);
        return (first|last)&0x80808080u?UINT64_MAX:size;
    }
    return (bytes[0]|bytes[1]|bytes[2])&0x80?UINT64_MAX:size;
}
static syntrel_blob* byte_segment(syntrel_blob_context* c,syntrel_blob* v,uint64_t start,uint64_t size) {
    if (!start && size==v->view().size())
        return syntrel_blob_retain_one(c,v)==SYNTREL_OK?v:nullptr;
    auto* bytes=v->view().data()+start;
    return range_copy(c,v,{bytes,static_cast<std::size_t>(size)},short_ascii_count(bytes,size));
}
syntrel_blob* syntrel_blob_slice(syntrel_blob_context* c,syntrel_blob* v,uint32_t mask,
                                   int64_t start,int64_t stop,int64_t step,int32_t text) {
    if (mask>7) return fail(c,SYNTREL_INTERNAL);
    // A unit-stride Bytes slice is already in byte coordinates. Keep the
    // shared bounds rules, but skip scalar planning and the piece visitor.
    if (!text && (!(mask&4) || step==1)) {
        auto p=lang::sequence::plan(v->view().size(),mask,start,stop,1);
        if (p.error!=lang::sequence::Error::None) return fail(c,SYNTREL_SLICE_BOUNDS);
        return byte_segment(c,v,p.first,p.count);
    }
    auto units=v->view().size();
    if (text) {
        auto checked=scan_blob(v);
        if (checked.error) return fail(c,SYNTREL_BAD_ARGUMENT);
        units=checked.scalars;
    }
    auto [p,unicode]=lang::sequence::blob_plan(v->view(),units,mask,start,stop,step);
    if (p.error!=lang::sequence::Error::None)
        return fail(c,p.error==lang::sequence::Error::Bounds?SYNTREL_SLICE_BOUNDS:SYNTREL_SLICE_STEP);
    if (p.stride==1) return byte_segment(c,v,p.first,p.count);
    auto size=lang::sequence::output_size(v->view(),unicode,p);
    return create(c,size,[&](std::string& data) {
        data.reserve(size);
        lang::sequence::walk(v->view(),unicode,p,[&](auto piece){data.append(piece);});
    });
}
syntrel_blob* syntrel_blob_from_scalar(syntrel_blob_context* c,uint32_t value) {
    if (!lang::utf8::scalar(value)) return fail(c,SYNTREL_INTERNAL);
    auto size=value<0x80?1u:value<0x800?2u:value<0x10000?3u:4u;
    return create(c,size,[&](std::string& text){lang::utf8::append_scalar(text,value);});
}
uint64_t syntrel_blob_capacity(const syntrel_blob* v) {
    auto* owner=v->shared();
    return owner?(*owner)->capacity():v->bytes.capacity();
}
uint32_t syntrel_blob_shares_storage(const syntrel_blob* a,const syntrel_blob* b) {
    if (a==b) return 1; // Full slices also reuse short, inline strings.
    auto* left=a->shared();
    auto* right=b->shared();
    return left && right && *left==*right;
}
const uint8_t* syntrel_blob_data(const syntrel_blob* v) {return reinterpret_cast<const uint8_t*>(v->view().data());}
uint64_t syntrel_blob_find_text_offset(const syntrel_blob* v,const syntrel_blob* pattern,uint64_t bound,int32_t reverse) {
    return lang::sequence::find_text_offset(v->view(),pattern->view(),bound,reverse!=0).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_rfind(const syntrel_blob* v,const syntrel_blob* pattern,uint64_t stop) {
    return lang::sequence::rfind_bytes(v->view(),pattern->view(),stop).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_find(const syntrel_blob* v,const syntrel_blob* pattern,uint64_t start) {
    return lang::sequence::find_bytes(v->view(),pattern->view(),start).value_or(UINT64_MAX);
}
int32_t syntrel_blob_parse_int(const syntrel_blob* v,uint32_t width,uint32_t is_signed,uint8_t* out) {
    if (!v || !width || !out) return -1;
    try {return lang::decimal::parse_fixed(v->view(),width,is_signed!=0,out);}
    catch (const std::bad_alloc&) {return -1;}
    catch (const std::length_error&) {return -1;}
}
int32_t syntrel_blob_matches_edge(const syntrel_blob* text,const syntrel_blob* part,int32_t suffix) {
    return lang::sequence::matches_edge(text->view(),part->view(),suffix!=0);
}
static std::string_view literal_view(const uint8_t* bytes,uint64_t size) {
    return size?std::string_view(reinterpret_cast<const char*>(bytes),size):std::string_view{};
}
uint64_t syntrel_blob_find_range(const syntrel_blob* v,const syntrel_blob* part,uint64_t start,uint64_t stop,int32_t reverse) {
    return lang::sequence::find_range(v->view(),part->view(),start,stop,reverse!=0).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_find_byte_range(const syntrel_blob* v,uint32_t byte,uint64_t start,uint64_t stop,int32_t reverse) {
    auto data=v->view();
    if (start>=stop || stop>data.size() || byte>255) return UINT64_MAX;
    const char needle=static_cast<char>(byte);
    if (reverse)
        return lang::sequence::find_word<std::uint8_t,true>(data,{&needle,1},start,stop).value_or(UINT64_MAX);
    auto hit=data.substr(start,stop-start).find(needle);
    return hit==std::string_view::npos?UINT64_MAX:start+hit;
}
uint64_t syntrel_blob_find_range_literal(const syntrel_blob* v,const uint8_t* bytes,uint64_t size,
                                         uint64_t start,uint64_t stop,int32_t reverse) {
    return lang::sequence::find_range(v->view(),literal_view(bytes,size),start,stop,reverse!=0).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_find_literal(const syntrel_blob* v,const uint8_t* bytes,uint64_t size,
                                   uint64_t bound,int32_t reverse,int32_t text) {
    auto part=literal_view(bytes,size);
    auto hit=text?lang::sequence::find_text_offset(v->view(),part,bound,reverse!=0):
             reverse?lang::sequence::rfind_bytes(v->view(),part,bound):lang::sequence::find_bytes(v->view(),part,bound);
    return hit.value_or(UINT64_MAX);
}
int32_t syntrel_blob_matches_literal(const syntrel_blob* v,const uint8_t* bytes,uint64_t size,int32_t suffix) {
    return lang::sequence::matches_edge(v->view(),literal_view(bytes,size),suffix!=0);
}
static int32_t strip_pattern(syntrel_blob_context* c,syntrel_blob* text,std::string_view part,
                           int32_t suffix,syntrel_blob** rest) {
    *rest=nullptr;
    if (!lang::sequence::matches_edge(text->view(),part,suffix!=0)) return c->status=SYNTREL_OK;
    if (part.empty()) {
        auto status=syntrel_blob_transfer(c,&text,1,nullptr,0);
        if (status==SYNTREL_OK) *rest=text;
        return status;
    }
    const auto length=text->view().size()-part.size();
    *rest=create(c,length,[&](std::string& out){out.assign(text->view(),suffix?0:part.size(),length);});
    return c->status;
}
int32_t syntrel_blob_strip(syntrel_blob_context* c,syntrel_blob* text,const syntrel_blob* part,
                           int32_t suffix,syntrel_blob** rest) {
    return strip_pattern(c,text,part->view(),suffix,rest);
}
int32_t syntrel_blob_strip_literal(syntrel_blob_context* c,syntrel_blob* text,const uint8_t* bytes,
                                   uint64_t size,int32_t suffix,syntrel_blob** rest) {
    return strip_pattern(c,text,literal_view(bytes,size),suffix,rest);
}
static int32_t split_pattern(syntrel_blob_context* c,const syntrel_blob* text,std::string_view sep,
                                int32_t last,syntrel_blob** left,syntrel_blob** right) {
    *left=*right=nullptr;
    auto hit=lang::sequence::split_once(text->view(),sep,last!=0);
    if (!hit) return c->status=SYNTREL_OK;
    const auto after=*hit+sep.size();
    auto* a=create(c,*hit,[&](std::string& out){out.assign(text->view(),0,*hit);});
    if (!a) return c->status;
    auto* b=create(c,text->view().size()-after,[&](std::string& out){out.assign(text->view(),after);});
    if (!b) {
        c->account.live-=charge(a->view().size());
        unlink(c,a);
        return c->status;
    }
    *left=a;
    *right=b;
    return SYNTREL_OK;
}
int32_t syntrel_blob_split_once(syntrel_blob_context* c,const syntrel_blob* text,const syntrel_blob* sep,
                                int32_t last,syntrel_blob** left,syntrel_blob** right) {
    return split_pattern(c,text,sep->view(),last,left,right);
}
int32_t syntrel_blob_split_literal(syntrel_blob_context* c,const syntrel_blob* text,const uint8_t* bytes,
                                   uint64_t size,int32_t last,syntrel_blob** left,syntrel_blob** right) {
    return split_pattern(c,text,literal_view(bytes,size),last,left,right);
}
int32_t syntrel_blob_text_slice(syntrel_blob_context* c,syntrel_blob* text,uint64_t start,uint64_t stop,syntrel_blob** out) {
    *out=nullptr;
    if (!lang::sequence::text_byte_range(text->view(),start,stop)) return c->status=SYNTREL_OK;
    *out=byte_segment(c,text,start,stop-start);
    return c->status;
}
syntrel_blob* syntrel_blob_trim(syntrel_blob_context* c,syntrel_blob* text) {
    auto [start,stop]=lang::sequence::text_bounds(text->view(),0,true);
    return byte_segment(c,text,start,stop-start);
}
static uint64_t uppercase_mask(const char* data) {
    uint64_t word;
    std::memcpy(&word,data,sizeof(word));
    // Clear high bits before adding so carries cannot cross byte boundaries.
    constexpr uint64_t high=0x8080808080808080ULL;
    const auto low=word & ~high;
    const auto ge_a=low+0x3f3f3f3f3f3f3f3fULL;
    const auto gt_z=low+0x2525252525252525ULL;
    return high & ~word & ge_a & ~gt_z;
}
static bool already_lower(std::string_view bytes) {
    if (bytes.size()<8)
        return std::none_of(bytes.begin(),bytes.end(),[](char ch){return ch>='A' && ch<='Z';});
    // Two in-bounds loads cover 8..16 bytes, including any overlap.
    return !(uppercase_mask(bytes.data()) | uppercase_mask(bytes.data()+bytes.size()-8));
}
syntrel_blob* syntrel_blob_ascii_lower(syntrel_blob_context* c,syntrel_blob* text) {
    const auto bytes=text->view();
    if (bytes.size()<=16 && already_lower(bytes))
        return syntrel_blob_retain_one(c,text)==SYNTREL_OK?text:nullptr;
    return create(c,bytes.size(),[&](std::string& out) {
        out=bytes;
        for (auto& ch:out) ch=lang::sequence::ascii_lower(ch);
    });
}
int32_t syntrel_blob_eq_ascii_range(const syntrel_blob* a,const syntrel_blob* b,uint64_t start,uint64_t stop) {
    return lang::sequence::eq_ignore_ascii_case(a->view(),b->view(),start,stop);
}
int32_t syntrel_blob_eq_ascii_range_literal(const syntrel_blob* a,const uint8_t* bytes,uint64_t size,
                                          uint64_t start,uint64_t stop) {
    return lang::sequence::eq_ignore_ascii_case(a->view(),literal_view(bytes,size),start,stop);
}
int32_t syntrel_blob_eq_literal(const syntrel_blob* a,const uint8_t* bytes,uint64_t size) {
    return a->view()==literal_view(bytes,size);
}
int32_t syntrel_blob_eq_ascii_literal(const syntrel_blob* a,const uint8_t* bytes,uint64_t size) {
    return lang::sequence::eq_ignore_ascii_case(a->view(),literal_view(bytes,size));
}
int32_t syntrel_blob_eq_ignore_ascii_case(const syntrel_blob* a,const syntrel_blob* b) {
    return lang::sequence::eq_ignore_ascii_case(a->view(),b->view());
}
syntrel_blob* syntrel_blob_json_quote(syntrel_blob_context* c,const syntrel_blob* text) {
    auto size=lang::json_string::quote(text->view());
    return create(c,size,[&](std::string& out) {
        out.reserve(size);
        lang::json_string::quote(text->view(),&out);
    });
}
syntrel_blob* syntrel_blob_json_read(syntrel_blob_context* c,const syntrel_blob* data,uint64_t start,uint64_t* next) {
    *next=0;
    auto token=lang::json_string::read(data->view(),start);
    if (!token) return fail(c,SYNTREL_OK);
    if (token->verbatim(start)) {
        auto* value=range_copy(c,data,data->view().substr(start+1,token->bytes),UINT64_MAX);
        if (value) *next=token->next;
        return value;
    }
    auto* value=create(c,token->bytes,[&](std::string& out) {
        out.reserve(token->bytes);
        lang::json_string::read(data->view(),start,&out);
    });
    if (value) *next=token->next;
    return value;
}
uint64_t syntrel_blob_skip_any_range(const syntrel_blob* v,const syntrel_blob* set,uint64_t start,uint64_t stop) {
    return lang::sequence::skip_any_range(v->view(),set->view(),start,stop);
}
uint64_t syntrel_blob_skip_any(const syntrel_blob* v,const syntrel_blob* values,uint64_t start) {
    return lang::sequence::skip_any_byte(v->view(),values->view(),start);
}
uint64_t syntrel_blob_find_any_range(const syntrel_blob* v,const syntrel_blob* set,uint64_t start,uint64_t stop) {
    return lang::sequence::find_any_range(v->view(),set->view(),start,stop).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_find_any(const syntrel_blob* v,const syntrel_blob* needles,uint64_t start) {
    return lang::sequence::find_any_byte(v->view(),needles->view(),start).value_or(UINT64_MAX);
}
uint64_t syntrel_blob_count_byte(const syntrel_blob* v,uint32_t byte) {
    return std::count_if(v->view().begin(),v->view().end(),[byte](unsigned char c){return c==byte;});
}
uint64_t syntrel_blob_byte_length(const syntrel_blob* v) {return v->view().size();}
uint64_t syntrel_blob_text_next(const syntrel_blob* v,uint64_t offset) {
    auto next=lang::sequence::text_next(v->view(),offset);
    return next && next->next<=(UINT64_MAX>>21)?(next->next<<21)|next->scalar:UINT64_MAX;
}
uint32_t syntrel_blob_text_next_wide(const syntrel_blob* v,uint64_t offset,uint64_t* end) {
    auto next=lang::sequence::text_next(v->view(),offset);
    if (!next) return UINT32_MAX;
    *end=next->next;
    return next->scalar;
}
uint64_t syntrel_blob_previous_field(const syntrel_blob* v,uint64_t end,uint64_t* stop) {
    const auto range=lang::sequence::previous_field(v->view(),end);
    *stop=range.second;
    return range.first;
}
uint64_t syntrel_blob_text_bounds_wide(const syntrel_blob* v,uint64_t offset,uint32_t trim,uint64_t* end) {
    const auto [start,stop]=lang::sequence::text_bounds(v->view(),offset,trim!=0);
    *end=stop;
    return start;
}
uint64_t syntrel_blob_text_bounds(const syntrel_blob* v,uint64_t offset,uint32_t trim) {
    const auto [start,stop]=lang::sequence::text_bounds(v->view(),offset,trim!=0);
    if (stop>UINT32_MAX) return UINT64_MAX;
    return (static_cast<uint64_t>(start)<<32)|stop;
}
uint64_t syntrel_blob_scalar_length(const syntrel_blob* v) {
    auto result=scan_blob(v);
    return result.error?0:result.scalars;
}
syntrel_blob* syntrel_blob_decode_range(syntrel_blob_context* c,syntrel_blob* v,uint64_t start,uint64_t size,uint64_t* error) {
    if (!error) return fail(c,SYNTREL_BAD_ARGUMENT);
    *error=UINT64_MAX;
    if (!v || start>v->view().size() || size>v->view().size()-start) return fail(c,SYNTREL_BAD_ARGUMENT);
    const auto bytes=v->view().substr(start,size);
    const bool whole=size==v->view().size();
    auto scan=whole?scan_blob(v):lang::utf8::scan(bytes);
    if (scan.error) {
        *error=*scan.error;
        return nullptr;
    }
    if (whole) return syntrel_blob_retain_one(c,v)==SYNTREL_OK?v:nullptr;
    return range_copy(c,v,bytes,scan.scalars);
}
uint64_t syntrel_blob_utf8_error_offset(const syntrel_blob* v) {
    auto result=scan_blob(v);
    return result.error?static_cast<uint64_t>(*result.error):UINT64_MAX;
}
int32_t syntrel_blob_is_utf8(const syntrel_blob* v) {return syntrel_blob_utf8_error_offset(v)==UINT64_MAX?1:0;}
int32_t syntrel_blob_retain_one(syntrel_blob_context* c,syntrel_blob* value) {
    return transfer_refs<1,0>(c,&value,nullptr);
}
int32_t syntrel_blob_release_one(syntrel_blob_context* c,syntrel_blob* value) {
    return transfer_refs<0,1>(c,nullptr,&value);
}
int32_t syntrel_blob_retain_pair(syntrel_blob_context* c,syntrel_blob* a,syntrel_blob* b) {
    syntrel_blob* values[]={a,b};
    return transfer_refs<2,0>(c,values,nullptr);
}
int32_t syntrel_blob_release_pair(syntrel_blob_context* c,syntrel_blob* a,syntrel_blob* b) {
    syntrel_blob* values[]={a,b};
    return transfer_refs<0,2>(c,nullptr,values);
}
int32_t syntrel_blob_acquire_four(syntrel_blob_context* c,syntrel_blob* a,syntrel_blob* b,
                                   syntrel_blob* d,syntrel_blob* e,syntrel_blob* release) {
    syntrel_blob* values[]={a,b,d,e};
    return transfer_refs<4,1>(c,values,&release);
}
int32_t syntrel_blob_release_four(syntrel_blob_context* c,syntrel_blob* a,syntrel_blob* b,
                                   syntrel_blob* d,syntrel_blob* e) {
    syntrel_blob* values[]={a,b,d,e};
    return transfer_refs<0,4>(c,nullptr,values);
}
int32_t syntrel_blob_transfer(syntrel_blob_context* c,syntrel_blob* const* acquire,uint64_t n,syntrel_blob* const* release,uint64_t m) {
    if (n==1 && m==0) return transfer_refs<1,0>(c,acquire,release);
    if (n==0 && m==1) return transfer_refs<0,1>(c,acquire,release);
    if (n==1 && m==1) return transfer_refs<1,1>(c,acquire,release);
    return transfer_refs(c,acquire,release,n,m);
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
            auto* v=syntrel_blob_from_bytes(c,syntrel_blob_data(source),source->view().size(),0);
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
