#pragma once
#include "binary_bound.hpp"
#include <ostream>

namespace lang {
inline void append_sample_byte(std::string& literal,unsigned byte) {
    constexpr char hex[]="0123456789abcdef";
    literal+="\\x";
    literal+=hex[byte>>4];
    literal+=hex[byte&15];
}

// Limit generated literals, not the codec. Invert the expression before
// multiplying, including when offset + 256 would overflow a UInt[64].
struct SampleRange {
    std::uint64_t low=0,high=UINT64_MAX;
    void constrain(const hir::HeaderSize& length) {
        constexpr std::uint64_t limit=256;
        const auto scale=length.scale,offset=length.offset;
        if (length.subtract) {
            low=std::max(low,offset/scale+(offset%scale!=0));
            high=std::min(high,(offset+std::min(limit,UINT64_MAX-offset))/scale);
        } else if (offset>limit) {
            low=1;
            high=0;
        } else high=std::min(high,(limit-offset)/scale);
    }
};

enum class SampleKind { Normal,Frame,Declared,Underflow,ShortFrame };

inline void emit_payload_test(std::ostream& out,const std::string& name,const std::string& head,
                              const std::string& wire,std::size_t prefix_size,
                              const std::vector<std::size_t>& sizes,SampleKind kind,bool total) {
    const bool declared_only=kind==SampleKind::Declared;
    const auto scan="codec.scan_"+name;
    const auto encode="codec.encode_"+name;
    const auto large="Err(codec."+name+"ReadError.TooLarge)";
    out<<"    val prefix = b\""<<wire<<"\"\n";
    auto variable=[&](std::size_t i) {
        return sizes.size()==1?std::string("data"):"data"+std::to_string(i);
    };
    auto record=[&](std::size_t changed=SIZE_MAX,const std::string& suffix="") {
        std::string result="codec."+name+"("+head;
        for (std::size_t i=0;i<sizes.size();++i) {
            result+=", "+(declared_only?std::string("b\"\""):variable(i));
            if (i==changed) result+=suffix;
        }
        return result+")";
    };
    if (declared_only) {
        // Check the announced size without ever allocating that many bytes.
        out<<"    assert "<<encode<<"("<<record()<<") == None\n"
           <<"    assert "<<scan<<"(prefix, 0, "<<prefix_size<<") == "<<large<<"\n";
        return;
    }
    auto end=prefix_size;
    std::string raw="prefix";
    for (std::size_t i=0;i<sizes.size();++i) {
        std::string literal;
        // Distinguish same-sized fields, including those sharing a length.
        for (std::size_t j=0;j<sizes[i];++j) {
            constexpr unsigned binary[]={0,255,33};
            auto byte=sizes[i]==1?65:sizes[i]==3?binary[j]:j;
            append_sample_byte(literal,(byte+37*i)&255);
        }
        out<<"    val "<<variable(i)<<" = b\""<<literal<<"\"\n";
        raw+=" + "+variable(i);
        end+=sizes[i];
    }
    out<<"    val expected = "<<record()<<"\n"
       <<"    val raw = "<<raw<<"\n";
    if (kind==SampleKind::Underflow) {
        out<<"    assert "<<encode<<"(expected) == None\n"
           <<"    assert "<<scan<<"(raw) == Err(codec."<<name<<"ReadError.InvalidSize)\n";
        return;
    }
    out<<"    assert "<<encode<<"(expected) == Some(raw)\n";
    if (kind==SampleKind::ShortFrame) {
        out<<"    assert codec.parse_frame_"<<name<<"(raw) == Err(codec."<<name<<"ReadError.InvalidSize)\n";
        return;
    }
    if (total)
        out<<"    assert codec.parse_frame_"<<name<<"(raw) == Ok(Some((expected, "<<end<<", 0)))\n";
    for (std::size_t i=0;i<sizes.size();++i) {
        out<<"    assert "<<encode<<"("<<record(i," + b\"!\"")<<") == None\n";
        if (sizes[i])
            out<<"    assert "<<encode<<"("<<record(i,"[:"+std::to_string(sizes[i]-1)+"]")<<") == None\n";
    }
    out<<"    assert "<<scan<<"(raw) == Ok(Some((expected, "<<end<<")))\n"
       <<"    assert "<<scan<<"(b\"!\" + raw + b\"!\", 1, "<<end<<") == Ok(Some((expected, "<<end+1<<")))\n"
       <<"    assert "<<scan<<"(raw, 0, "<<end-1<<") == "<<large<<"\n"
       <<"    for cut in range(0 as UInt[64], "<<end<<" as UInt[64]):\n"
       <<"        assert "<<scan<<"(raw[:cut]) == Ok(None)\n";
}

// Emit ordinary tests. Pack bits independently of the generated codec so a
// symmetric error in encode and scan cannot turn into a passing round trip.
inline void header_samples(std::ostream& out,const hir::Program& program,std::string_view module,
                           const std::string& name,std::optional<std::string_view> selected) {
    if (module.empty() || !program.namespaces || module.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.")!=std::string_view::npos)
        throw Diagnostic("E_ARGUMENT","samples needs an importable module");
    const auto& symbols=program.namespaces->modules.at(std::string(module));
    const auto symbol=symbols.find(name);
    if (symbol==symbols.end() || !symbol->second.exported)
        throw Diagnostic("E_ARGUMENT","samples expects a public BinaryHeader type");
    const auto decl=std::find_if(program.structures.begin(),program.structures.end(),
        [&](const auto& item){return item.name==symbol->second.identity;});
    if (decl==program.structures.end() || !decl->header_layout)
        throw Diagnostic("E_ARGUMENT","samples expects a public BinaryHeader type",symbol->second.span);
    auto unsupported=[](const Span& span) {
        return Diagnostic("E_ARGUMENT","samples expects fixed big-endian UInt fields up to 64 bits, optionally followed by Bytes with a length from one field and constant factors or offsets",span);
    };
    auto plain=[](const hir::HeaderField& o) {
        return !o.little && !o.extended && !o.until && !o.uleb128 && !o.rest && !o.prefix_int &&
               !o.count && !o.mask && !o.when && o.discriminator.empty();
    };
    if (decl->header_layout->signature || !decl->invariants.empty() || decl->fields.empty())
        throw unsupported(decl->span);

    // Resolve each trailing byte string to its length word. Several strings
    // may share a word, and their wire order need not match the word order.
    auto prefix=decl;
    std::size_t count=decl->fields.size();
    while (count && decl->fields[count-1].type.kind==TypeKind::Bytes) --count;
    const auto first_payload=count;
    const bool payload=count!=decl->fields.size();
    std::string path,constructor;
    if (payload) {
        const auto& first=decl->fields.front();
        if (count==1 && first.type.kind==TypeKind::Named) {
            const auto& option=decl->header_layout->fields.front();
            const auto root=symbols.find(first.type.nominal);
            if (!plain(option) || option.frame_length || option.length || option.body_length || first.module_only ||
                root==symbols.end() || !root->second.exported) throw unsupported(first.span);
            prefix=std::find_if(program.structures.begin(),program.structures.end(),
                [&](const auto& item){return item.name==root->second.identity;});
            if (prefix==program.structures.end() || !prefix->header_layout || prefix->header_layout->signature ||
                !prefix->invariants.empty()) throw unsupported(first.span);
            path=first.name+".";
            constructor="codec."+first.type.nominal;
            count=prefix->fields.size();
        }
    }
    const auto& fields=prefix->fields;
    std::size_t bits=0;
    std::optional<std::size_t> body,total;
    for (std::size_t i=0;i<count;++i) {
        const auto& f=fields[i];
        const auto& o=prefix->header_layout->fields.at(i);
        if (f.type.kind!=TypeKind::Unsigned || !f.type.bits || f.type.bits>64 || f.module_only ||
            !plain(o) || o.length) throw unsupported(f.span);
        if (o.frame_length) {
            if (!payload || prefix!=decl) throw unsupported(f.span);
            total=i;
        }
        bits+=f.type.bits;
        if (!payload && o.body_length) body=i;
    }
    if (!bits || bits%8) throw unsupported(decl->span);
    auto maximum=[&](std::size_t i){return UINT64_MAX>>(64-fields[i].type.bits);};
    std::vector<std::size_t> sources,groups;
    std::vector<SampleRange> ranges(count);
    bool formulas=total.has_value();
    for (auto i=first_payload;i<decl->fields.size();++i) {
        const auto& field=decl->fields[i];
        const auto& option=decl->header_layout->fields.at(i);
        const auto& len=option.length;
        if (!plain(option) || field.module_only || len.source.empty() || len.bits || !len.scale ||
            !len.other.empty() || option.frame_length || option.body_length) throw unsupported(field.span);
        std::size_t index=0;
        while (index<count && path+fields[index].name!=len.source) ++index;
        if (index==count) throw unsupported(field.span);
        if (len.offset || len.scale!=1) formulas=true;
        auto& range=ranges[index];
        range.high=std::min(range.high,maximum(index));
        range.constrain(len);
        if (range.low>range.high)
            throw Diagnostic("E_ARGUMENT","samples needs a common length assignment with at most 256 bytes per field",field.span);
        sources.push_back(index);
        if (std::find(groups.begin(),groups.end(),index)==groups.end()) groups.push_back(index);
    }
    bool found=false;
    using Values=std::vector<std::uint64_t>;
    auto lengths=[&](const Values& values,SampleKind kind) {
        std::vector<std::size_t> sizes(sources.size());
        if (kind==SampleKind::Declared) return sizes;
        for (std::size_t i=0;i<sources.size();++i) {
            const auto& len=decl->header_layout->fields[first_payload+i].length;
            const auto product=values[sources[i]]*len.scale;
            // Keep earlier fields intact so scanning reaches the invalid one.
            if (len.subtract && product<len.offset) break;
            sizes[i]=len.subtract?product-len.offset:product+len.offset;
        }
        return sizes;
    };
    auto extent=[&](const std::vector<std::size_t>& sizes) {
        std::uint64_t size=bits/8;
        for (auto n:sizes) size+=n;
        return size;
    };
    auto emit=[&](const std::string& id,Values values,SampleKind kind=SampleKind::Normal) {
        if (selected && *selected!=id) return;
        const bool frame=kind==SampleKind::Frame;
        auto sizes=lengths(values,kind);
        if (total) values[*total]=extent(sizes)-(kind==SampleKind::ShortFrame?1:0);
        if (!found) out<<"import "<<module<<" as codec\n";
        found=true;
        std::string args,other,wire;
        unsigned byte=0,used=0;
        for (std::size_t i=0;i<count;++i) {
            const auto v=std::to_string(values[i]);
            if (i) args+=", ";
            args+=v;
            if (frame && i!=body) other+=", "+v;
            for (unsigned b=fields[i].type.bits;b;--b) {
                byte=byte*2+((values[i]>>(b-1))&1);
                if (++used==8) {
                    append_sample_byte(wire,byte);
                    byte=used=0;
                }
            }
        }
        out<<"\n@test\nfunction "<<id<<"():\n";
        if (payload) {
            const auto head=constructor.empty()?args:constructor+"("+args+")";
            emit_payload_test(out,name,head,wire,bits/8,sizes,kind,total.has_value());
            return;
        }
        out<<"    val expected = codec."<<name<<"("<<args<<")\n"
           <<"    val raw = b\""<<wire<<"\"\n"
           <<"    assert codec.encode_"<<name<<"(expected) == Some(raw)\n"
           <<"    assert codec.scan_"<<name<<"(raw + b\"!\") == Ok(Some((expected, "<<bits/8<<")))\n"
           <<"    assert codec.scan_"<<name<<"(raw[:"<<bits/8-1<<"]) == Ok(None)\n";
        if (frame) {
            auto n=values[*body];
            out<<"    val payload = b\""<<(n?"A":"")<<"\"\n"
               <<"    val packet = raw + payload\n"
               <<"    assert codec.frame_"<<name<<"(payload"<<other<<") == Some(packet)\n"
               <<"    assert codec.scan_frame_"<<name<<"(packet + b\"!\") == Ok(Some((expected, payload, "<<bits/8+n<<")))\n"
               <<"    assert codec.scan_frame_"<<name<<"(packet[:"<<bits/8+n-1<<"]) == Ok(None)\n";
        }
    };
    Values values(count);
    if (formulas) {
        for (auto group:groups) values[group]=ranges[group].low;
        if (extent(lengths(values,SampleKind::Normal))>(total?maximum(*total):UINT64_MAX))
            throw Diagnostic("E_ARGUMENT","minimum sample does not fit @frame_length",decl->span);
        emit("length_min",values);
        if (total) emit("length_short_frame",values,SampleKind::ShortFrame);
        for (auto group:groups) {
            const auto suffix="_"+fields[group].name;
            const auto low=ranges[group].low;
            auto high=ranges[group].high;
            if (low) {
                values[group]=low-1;
                emit("length_below"+suffix,values,SampleKind::Underflow);
            }
            // Every range spans at most 257 candidates. A narrow total can
            // further restrict the sum of several dependent byte strings.
            values[group]=high;
            while (total && high>low && extent(lengths(values,SampleKind::Normal))>maximum(*total))
                values[group]=--high;
            if (high>low) {
                if (high-low>1) {
                    values[group]=low+1;
                    emit("length_next"+suffix,values);
                }
                values[group]=high;
                emit("length_max"+suffix,values);
            }
            if (maximum(group)>ranges[group].high) {
                values[group]=maximum(group);
                emit("length_declared_max"+suffix,values,SampleKind::Declared);
            }
            values[group]=low;
        }
    } else if (payload) {
        emit("payload_empty",values);
        auto suffix=[&](std::size_t group) {
            return sources.size()==1?std::string{}:"_"+fields[group].name;
        };
        // Vary one source at a time instead of taking a Cartesian product.
        for (auto group:groups) {
            values[group]=maximum(group);
            emit("payload_declared_max"+suffix(group),values,SampleKind::Declared);
            if (groups.size()>1) {
                values[group]=1;
                emit("payload_only"+suffix(group),values);
            }
            values[group]=0;
        }
        for (std::size_t i=0;i<count;++i)
            values[i]=maximum(i) & UINT64_C(0xa5a5a5a5a5a5a5a5);
        for (auto group:groups) values[group]=1;
        emit("payload_one",values);
        bool changed=false;
        for (std::size_t i=0;i<groups.size();++i) {
            auto group=groups[i];
            if (maximum(group)>=3) {
                values[group]=i%2?2:3;
                changed=true;
            }
        }
        if (changed) emit("payload_binary",values);
        for (auto group:groups) values[group]=0;
        for (auto group:groups) {
            for (unsigned n:{255u,256u}) if (n<=maximum(group)) {
                values[group]=n;
                emit("payload_"+std::to_string(n)+suffix(group),values);
            }
            values[group]=0;
        }
    } else {
        emit("header_zero",values,body?SampleKind::Frame:SampleKind::Normal);
        for (std::size_t i=0;i<count;++i) {
            unsigned width=fields[i].type.bits;
            values[i]=std::uint64_t{1}<<(width-1);
            if (width>1) emit("header_high_"+fields[i].name,values);
            values[i]=UINT64_MAX>>(64-width);
            emit("header_max_"+fields[i].name,values);
            values[i]=0;
        }
        for (std::size_t i=0;i<count;++i) values[i]=UINT64_MAX>>(64-fields[i].type.bits);
        emit("header_full",values);
        if (body) {
            // Mix high and low bits across adjacent fields, even in a shared byte.
            for (auto& v:values) v&=UINT64_C(0xa5a5a5a5a5a5a5a5);
            values[*body]=1;
            emit("frame_one",values,SampleKind::Frame);
        }
    }
    if (!found) throw Diagnostic("E_ARGUMENT","unknown sample name; omit it to list all tests");
}
}
