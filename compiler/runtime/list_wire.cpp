#include "list_context.hpp"
#include "lang/execution_limits.hpp"
#include "lang/utf8.hpp"
#include <algorithm>
#include <limits>
#include <array>
#include <vector>
#include <stdexcept>
#include <string_view>

namespace {
constexpr auto maximum=std::numeric_limits<uint64_t>::max();
// Bounded implementation width for primitive native fixed scalars.
constexpr uint32_t maximum_fixed_bits=4096;
uint64_t sat_add(uint64_t a,uint64_t b) {return b>maximum-a?maximum:a+b;}
uint64_t sat_mul(uint64_t a,uint64_t b) {return a && b>maximum/a?maximum:a*b;}
struct Scan {
    const uint8_t* bytes;
    uint64_t size,offset;
    new_lang_list_value_summary summary{};
    bool take(uint64_t n,const uint8_t*& data) {
        if (n>size-offset) return false;
        data=bytes+offset;offset+=n;return true;
    }
    bool integer(unsigned n,uint64_t& out) {
        const uint8_t* data=nullptr;
        if (!take(n,data)) return false;
        out=0;
        for (unsigned j=0;j<n;++j) out|=static_cast<uint64_t>(data[j])<<(8*j);
        return true;
    }
    bool bit(const uint8_t* data,uint32_t i) {return (data[i/8]>>(i%8))&1u;}
    bool padding(const uint8_t* data,uint32_t width) {
        return !(width%8) || (data[width/8]>>(width%8))==0;
    }
    int32_t scalar(const new_lang_wire_type* t) {
        const uint8_t* data=nullptr;
        uint64_t n=0;
        switch (t->kind) {
        case NEW_LANG_WIRE_UNIT:
            return take(1,data) && !data[0]?NEW_LANG_OK:NEW_LANG_BAD_ARGUMENT;
        case NEW_LANG_WIRE_FIXED:
            if (!t->bits || t->bits>maximum_fixed_bits) return NEW_LANG_INTERNAL;
            return take((static_cast<uint64_t>(t->bits)+7)/8,data) && padding(data,t->bits)?
                NEW_LANG_OK:NEW_LANG_BAD_ARGUMENT;
        case NEW_LANG_WIRE_CHAR:
            return integer(3,n) && lang::utf8::scalar(static_cast<uint32_t>(n))?NEW_LANG_OK:NEW_LANG_BAD_ARGUMENT;
        case NEW_LANG_WIRE_BIG: {
            uint64_t width;
            if (!integer(4,width) || !width || !take((width+7)/8,data)) return NEW_LANG_BAD_ARGUMENT;
            auto w=static_cast<uint32_t>(width);
            if (!padding(data,w) || (w>1 && bit(data,w-1)==bit(data,w-2))) return NEW_LANG_BAD_ARGUMENT;
            summary.max_bits=std::max(summary.max_bits,width);
            summary.charge.bigint=sat_add(summary.charge.bigint,((width+63)/64)*8);
            return NEW_LANG_OK;
        }
        case NEW_LANG_WIRE_TEXT: case NEW_LANG_WIRE_BYTES:
            if (!integer(8,n) || !take(n,data)) return NEW_LANG_BAD_ARGUMENT;
            // An absolutely unrepresentable blob will fail the whole-value
            // preflight. Preserve limit priority without scanning its bytes.
            if (t->kind==NEW_LANG_WIRE_TEXT && n<=lang::maximum_blob_bytes && !lang::utf8::valid(
                std::string_view(reinterpret_cast<const char*>(data),static_cast<std::size_t>(n)))) return NEW_LANG_BAD_ARGUMENT;
            summary.max_blob=std::max(summary.max_blob,n);
            summary.charge.blob=sat_add(summary.charge.blob,std::max<uint64_t>(1,n));
            return NEW_LANG_OK;
        default:return NEW_LANG_INTERNAL;
        }
    }
    struct Frame {
        const new_lang_wire_type* type;
        uint64_t next,end;
        const new_lang_wire_type* child() {
            const auto index=next++;
            return type->children[type->kind==NEW_LANG_WIRE_ARRAY || type->kind==NEW_LANG_WIRE_LIST?0:index];
        }
    };
    int32_t value(const new_lang_wire_type* t) {
        std::array<Frame,16> local;
        std::vector<Frame> extra;
        std::size_t depth=0;
        auto frame=[&](std::size_t i)->Frame& {
            return i<local.size()?local[i]:extra[i-local.size()];
        };
        for (;;) {
            if (!t) return NEW_LANG_INTERNAL;
            Frame pending{t,0,t->extent};
            const uint8_t* data=nullptr;
            switch (t->kind) {
            case NEW_LANG_WIRE_PRODUCT: case NEW_LANG_WIRE_VARIANT:
                if (!t->extent && t->kind==NEW_LANG_WIRE_PRODUCT &&
                    (!take(1,data) || data[0])) return NEW_LANG_BAD_ARGUMENT;
                break;
            case NEW_LANG_WIRE_SUM:
                if (!t->extent || !t->children) return NEW_LANG_INTERNAL;
                if (!integer(4,pending.next) || pending.next>=t->extent) return NEW_LANG_BAD_ARGUMENT;
                pending.end=pending.next+1;
                break;
            case NEW_LANG_WIRE_LIST: case NEW_LANG_WIRE_ARRAY: {
                if (!t->children) return NEW_LANG_INTERNAL;
                if (t->kind==NEW_LANG_WIRE_ARRAY && !t->extent) {
                    if (!take(1,data) || data[0]) return NEW_LANG_BAD_ARGUMENT;
                    break;
                }
                auto& n=pending.end;
                if (t->kind==NEW_LANG_WIRE_LIST || t->logical_slot) {
                    if (t->logical_slot<32) return NEW_LANG_INTERNAL;
                    if (t->kind==NEW_LANG_WIRE_LIST && !integer(8,n)) return NEW_LANG_BAD_ARGUMENT;
                    if (n>lang::maximum_list_elements) return NEW_LANG_LIST_ELEMENTS;
                    summary.max_list=std::max(summary.max_list,n);
                    summary.charge.list=sat_add(summary.charge.list,sat_add(32,sat_mul(n,t->logical_slot)));
                }
                if (n>size-offset) return NEW_LANG_BAD_ARGUMENT;
                if (!n) break;
                const auto* child=t->children[0];
                if (!child) return NEW_LANG_INTERNAL;
                // Byte-aligned fixed scalars have no padding or dynamic charges.
                if (child->kind==NEW_LANG_WIRE_FIXED && child->bits && child->bits<=maximum_fixed_bits &&
                    child->bits%8==0) {
                    const auto stride=child->bits/8;
                    if (n>(size-offset)/stride) return NEW_LANG_BAD_ARGUMENT;
                    offset+=n*stride;
                    n=0;
                }
                break;
            }
            default:
                if (auto code=scalar(t);code!=NEW_LANG_OK) return code;
                pending.end=0;
            }
            if (pending.end) {
                if (!t->children) return NEW_LANG_INTERNAL;
                // Only ancestors matter. Siblings may reuse the same schema.
                for (std::size_t i=0;i<depth;++i)
                    if (frame(i).type==t) return NEW_LANG_INTERNAL;
                if (depth>=local.size()+extra.size()) extra.push_back(pending);
                else frame(depth)=pending;
                ++depth;
            }
            while (depth && frame(depth-1).next==frame(depth-1).end) --depth;
            if (!depth) return NEW_LANG_OK;
            t=frame(depth-1).child();
        }
    }
};
}
extern "C" int32_t new_lang_list_prescan(new_lang_list_context* c,const new_lang_wire_type* type,
    const uint8_t* bytes,uint64_t size,uint64_t* offset) {
    if (!c) return NEW_LANG_INTERNAL;
    if (!type || (type->kind!=NEW_LANG_WIRE_LIST &&
        !(type->kind==NEW_LANG_WIRE_ARRAY && type->logical_slot))) return c->status=NEW_LANG_INTERNAL;
    if (!bytes || !offset || *offset>size || size>std::numeric_limits<std::size_t>::max())
        return c->status=NEW_LANG_BAD_ARGUMENT;
    Scan scan{bytes,size,*offset};
    int32_t code;
    try { code=scan.value(type); }
    catch (const std::bad_alloc&) { return c->status=NEW_LANG_LIST_MEMORY; }
    catch (const std::length_error&) { return c->status=NEW_LANG_LIST_MEMORY; }
    if (code!=NEW_LANG_OK) return c->status=code;
    code=new_lang_list_preflight_value(c,&scan.summary);
    if (code==NEW_LANG_OK) *offset=scan.offset;
    return code;
}
