#pragma once
#include "lang/hir.hpp"
#include <algorithm>

namespace lang::hir {
struct HeaderSize {
    unsigned bits{};
    std::string source;
    std::string other;
    std::uint64_t scale{1},other_scale{1},offset{};
    bool subtract{};
    explicit operator bool() const { return bits || !source.empty(); }
    std::string identity() const {
        if (bits) return std::to_string(bits);
        auto result="field "+source;
        if (scale!=1) result+=" * "+std::to_string(scale);
        if (offset || !other.empty())
            result+=(subtract?" - ":" + ")+(other.empty()?std::to_string(offset):other);
        if (other_scale!=1) result+=" * "+std::to_string(other_scale);
        return result;
    }
};

struct HeaderExtension {
    unsigned bits,tag,small,large;
    bool offset;
};

struct HeaderField {
    std::optional<HeaderExtension> extended;
    std::optional<unsigned> until;
    bool little{},uleb128{},rest{},prefix_int{},body_length{},frame_length{};
    std::string discriminator;
    std::map<std::uint64_t,std::string> cases;
    std::string fallback;
    HeaderSize length,count;
    std::optional<std::uint64_t> mask;
    std::optional<std::pair<std::string,std::uint64_t>> when;
};

struct HeaderLayout {
    std::vector<HeaderField> fields;
    std::uint64_t signature;
};

// A complete row of whole integer words accepts every bit pattern.
// Do not skip earlier decoder errors (magic, padding, conditional fields).
inline std::uint64_t integer_row_width(const StructureDefinition& decl,const std::vector<HeaderField>& options) {
    std::uint64_t size=0;
    for (std::size_t i=0;i<decl.fields.size();++i) {
        const auto& type=decl.fields[i].type;
        const auto& o=options.at(i);
        if (!type.is_fixed_integer() || !type.bits || type.bits%8 || o.extended || o.uleb128 ||
            o.prefix_int || o.when || o.rest || o.length || o.count || o.until || !o.discriminator.empty())
            return 0;
        size+=type.bits/8;
    }
    return size;
}

struct HeaderBound {
    std::uint64_t bytes;
    bool fixed;
};

// Only earlier, mandatory unsigned fields can supply numeric bounds. An
// unknown layout or overflow keeps the explicit decoder budgets mandatory.
inline std::optional<HeaderBound> binary_header_bound(const StructureDefinition& decl,
                                                      const std::vector<HeaderField>& options,
                                                      std::uint64_t signature,
                                                      const Type* resolved,
                                                      std::map<std::string,std::uint64_t> maxima,
                                                      const auto& nested) {
    HeaderBound bound{signature,true};
    unsigned partial=0;
    auto add=[&](std::uint64_t bytes) {
        if (bytes>UINT64_MAX-bound.bytes) return false;
        bound.bytes+=bytes;
        return true;
    };
    auto term=[&](const std::string& field,std::uint64_t scale,std::uint64_t& value) {
        auto it=maxima.find(field);
        if (it==maxima.end() || !scale || it->second>UINT64_MAX/scale) return false;
        value=it->second*scale;
        return true;
    };
    for (std::size_t i=0;i<options.size();++i) {
        const auto& f=decl.fields.at(i);
        const auto& opt=options[i];
        if (opt.rest || opt.until) return {};
        const bool optional=f.type.kind==TypeKind::Named && f.type.nominal=="Option" && f.type.type_arguments.size()==1;
        const auto& member=resolved?resolved->elements.at(i):f.type;
        const auto& type=optional?member.type_arguments.at(0):member;
        if (optional || opt.uleb128 || opt.prefix_int || opt.extended || opt.length || opt.count)
            bound.fixed=false;
        if (opt.length || opt.count) {
            const auto& size=opt.length?opt.length:opt.count;
            std::uint64_t n;
            if (size.bits) {
                if (size.bits>=64 || !add(size.bits/8)) return {};
                n=UINT64_MAX>>(64-size.bits);
            } else {
                if (!term(size.source,size.scale,n)) return {};
                if (size.subtract) {
                    // A subtracted field may be zero. Only constants lower the maximum.
                    if (size.offset>n) return {};
                    n-=size.offset;
                } else {
                    auto extra=size.offset;
                    if (!size.other.empty() && !term(size.other,size.other_scale,extra)) return {};
                    if (extra>UINT64_MAX-n) return {};
                    n+=extra;
                }
            }
            if (opt.count) {
                if (!type.is_list() || type.elements.empty()) return {};
                const auto& item=type.elements.front();
                std::uint64_t stride;
                if (item.kind==TypeKind::Struct) {
                    const auto child=nested(item);
                    if (!child) return {};
                    stride=child->bytes;
                } else {
                    if (!item.is_fixed_integer() || !item.bits || item.bits%8) return {};
                    stride=item.bits/8;
                }
                if (!stride || n>UINT64_MAX/stride) return {};
                n*=stride;
            }
            if (!add(n)) return {};
        } else if (type.kind==TypeKind::Struct) {
            const auto child=nested(type);
            if (!child || !add(child->bytes)) return {};
            bound.fixed=bound.fixed && child->fixed;
        } else if (type.is_array()) {
            if (!type.extent || !add(type.extent)) return {};
        } else {
            if (!type.is_fixed_integer() || !type.bits) return {};
            if (!optional && type.kind==TypeKind::Unsigned && type.bits<=64)
                maxima.emplace(f.name,UINT64_MAX>>(64-type.bits));
            if (opt.prefix_int || opt.uleb128) {
                if (opt.prefix_int) {
                    if (!add(1)) return {};
                    partial=0;
                }
                if (!add((std::uint64_t(type.bits)+6)/7)) return {};
            } else {
                auto bits=std::uint64_t(partial)+type.bits;
                if (opt.extended) {
                    const auto& e=*opt.extended;
                    bits=partial+e.bits;
                    if (!add(std::max(e.small,e.large)/8)) return {};
                }
                if (!add(bits/8)) return {};
                partial=bits%8;
            }
        }
    }
    if (partial) return {};
    return bound;
}

} // namespace lang::hir
