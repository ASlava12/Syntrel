#pragma once
#include "prove.hpp"
#include <llvm/Support/SaveAndRestore.h>
#include "prove_header_switch.hpp"
#include "prove_header_lists.hpp"
#include "prove_header_bounded.hpp"
#include "prove_header_fold.hpp"

namespace lang {
inline std::optional<HeaderProof> prepare_header_case(hir::Program& program,const std::string& identity,
                                                     const std::string& name,frontend::Limits limits,unsigned presence,unsigned form,
                                                     std::optional<hir::Signatures>& resolved) {
    for (const auto& decl:program.structures) {
        if (decl.name!=identity || !decl.header_layout) continue;
        if (auto proof=prepare_switch(program,decl,name,limits)) return proof;
        const auto child=paired_fields(program,decl);
        std::string parameters,checks,encoded_extra,raw_extra;
        struct Segment {
            std::string name,begin,end,body,valid,invalid;
            bool prefixed;
            unsigned depth;
            std::string declared,minimum;
            HeaderOrigin origin{};
        };
        std::vector<Segment> segments;
        struct Boundary {
            std::string end,declared{},minimum{},text_begin{};
            HeaderOrigin origin{};
        };
        std::vector<Boundary> raw_ends;
        std::size_t bits=0,inputs=0,body_at=0;
        bool prefixed=false,direct=false,raw_layout=true;
        std::string raw_declared,frame_size;
        bool total=false;
        bool subtracts=false;
        struct SizeField { std::string argument,read; unsigned width; };
        auto fresh=[&](std::string arg) {
            while (arg==name || std::any_of(program.structures.begin(),program.structures.end(),
                   [&](const auto& item){return item.name==arg || item.name.ends_with("::"+arg);})) arg+="_";
            return arg;
        };
        const auto input=fresh("raw");
        const auto index=fresh("item_index");
        struct Word {
            std::string member,method,write;
            unsigned offset,bytes;
        };
        struct Counted {
            std::string argument,field,stride;
            std::vector<Word> words;
            bool byte_length,rows=false;
            std::string begin{},raw_begin{},declared{};
            HeaderOrigin origin{};
        };
        const auto decoded_list=fresh("decoded");
        std::vector<Counted> lists;
        HeaderOrigin origin{"",decl.span};
        std::vector<std::pair<std::size_t,HeaderOrigin>> field_ends;
        std::map<std::size_t,std::string> signatures;
        struct Conditional {
            std::size_t offset,argument_start,argument_length;
            std::string guard,raw_guard,opposite;
            std::vector<std::string> raw_cases{};
        };
        std::vector<Conditional> conditions;
        struct Extension {
            std::size_t tag_end,end;
            std::string encode,tag,number,lower,upper,reserved,overflow;
            HeaderOrigin origin{};
        };
        std::vector<Extension> extensions;
        unsigned groups=0;
        std::size_t group_start=0;
        std::string group_guard;
        unsigned last_mask=0;
        std::string prefix_guard,prefix_sum,prefix_limit,prefix_field;
        bool wide_payload=false,full_prefix=false;
        std::uint64_t prefix_max=0;
        unsigned digits=0;
        std::size_t pending_bytes=0;
        auto position=[&](std::size_t byte) {
            return std::to_string(byte)+encoded_extra;
        };
        const bool rest=decl.header_layout->fields.back().rest;
        const auto offset=fresh("window_start"),extent=fresh("window_size"),budget=fresh("window_limit");
        // A nested prefix record can start anywhere in the caller's
        // buffer. Model its byte budget independently of available input.
        // A pair of packed extension tags, followed by the bytes whose
        // length is supplied by the second tag, can occur anywhere in a list.
        const bool paired_extensions=[&] {
            const auto& fields=decl.header_layout->fields;
            if (decl.header_layout->signature || fields.size()!=3 || !fields[0].extended ||
                !fields[1].extended || fields[0].extended->bits+fields[1].extended->bits!=8 ||
                !fields[1].extended->offset || fields[1].extended->large>32) return false;
            const auto& n=fields[2].length;
            return decl.fields[2].type.kind==TypeKind::Bytes && n && n.source==decl.fields[1].name &&
                   !n.offset && n.other.empty() && n.scale==1;
        }();
        const bool positioned=[&] {
            if (paired_extensions) return true;
            if (child) return true;
            const auto& fields=decl.header_layout->fields;
            if (decl.header_layout->signature || fields.empty() || rest) return false;
            const auto i=fields.front().prefix_int?0u:1u;
            if (i>=fields.size() || !fields[i].prefix_int) return false;
            if (i && (decl.fields[0].type.kind!=TypeKind::Unsigned || decl.fields[0].type.bits>=8 ||
                      fields[0].extended || fields[0].uleb128)) return false;
            if (i+1==fields.size()) return true;
            const auto& n=fields.back().length;
            return i+2==fields.size() && decl.fields.back().type.kind==TypeKind::Bytes &&
                   n && n.source==decl.fields[i].name && !n.offset && n.other.empty() && n.scale==1;
        }();
        auto absolute=[&](std::size_t byte) {
            return (rest || positioned?offset+" + ":"")+std::to_string(byte);
        };
        std::string tail;
        auto raw_position=[&](std::size_t byte) {
            return absolute(byte)+raw_extra;
        };
        auto field_end=[&](std::size_t end) {
            if (segments.empty()) field_ends.emplace_back(end,origin);
            else raw_ends.push_back({raw_position(end),{},{},{},origin});
        };
        std::map<std::string,SizeField> sizes;
        auto parameter=[&](const auto& type,const Span& at) {
            if (inputs>=max_byte_proof_inputs)
                throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected at most "+std::to_string(max_byte_proof_inputs)+" header fields",at);
            auto arg=fresh("field"+std::to_string(inputs++));
            if (!parameters.empty()) parameters+=", ";
            parameters+=arg+": "+type.display();
            return arg;
        };
        auto construct=[&](auto& self,const hir::StructureDefinition& record,const std::string& path,
                           unsigned depth)->std::pair<std::string,std::string> {
            const auto& layout=*record.header_layout;
            if (layout.signature) {
                llvm::SaveAndRestore<HeaderOrigin> signature(origin,HeaderOrigin{"",record.span});
                constexpr std::string_view prefix="magic ";
                const auto& magic=record.binary_layout.at(1);
                if (!magic.starts_with(prefix))
                    throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing header signature",record.span);
                auto start=bits/8;
                bits+=layout.signature*8;
                field_end(bits/8);
                signatures.emplace(bits/8,magic.substr(prefix.size()));
                checks+="    ensures result["+std::to_string(start)+":"+std::to_string(bits/8)+"] == "+
                        magic.substr(prefix.size())+"\n";
            }
            std::string arguments,raw_arguments;
            for (std::size_t i=0;i<record.fields.size();++i) {
                if (child && !depth && i==2) break;
                const auto& field=record.fields[i];
                const auto& opt=layout.fields.at(i);
                llvm::SaveAndRestore<HeaderOrigin> field_scope(origin,HeaderOrigin{name+"."+path+field.name,field.span});
                auto unsupported=[&] {
                    return origin.unknown("expected fixed integers, byte arrays, headers, sized Text or Bytes, final @rest Bytes, @count lists or @length records");
                };
                if (groups && (opt.extended || opt.when || opt.prefix_int || opt.uleb128))
                    throw origin.unknown("expected one variable integer without conditional or extended fields");
                if (opt.until ||
                    (opt.rest && (depth || field.type.kind!=TypeKind::Bytes)) || (opt.mask && !opt.when) || !opt.discriminator.empty()) throw unsupported();
                if (opt.when && (depth || conditions.size()>=(rest?2u:1u) || !segments.empty() || bits%8 ||
                    field.type.type_arguments.size()!=1 || (!field.type.type_arguments.front().is_fixed_integer() &&
                    !field.type.type_arguments.front().is_array() && field.type.type_arguments.front().kind!=TypeKind::Named)))
                    throw origin.unknown("expected a conditional integer, byte array or fixed record before variable data");
                auto type=opt.when?field.type.type_arguments.front():field.type;
                // Resolve named and computed lengths with the same constant evaluator as HIR.
                if (type.is_array() && !type.nominal.empty()) {
                    if (!resolved) resolved=hir::prepare(program,{limits.numeric,limits.nesting}).signatures;
                    auto ctor=resolved->find(record.name);
                    if (ctor==resolved->end() || i>=ctor->second.parameters.size()) throw unsupported();
                    const auto& param=ctor->second.parameters[i];
                    if (opt.when && param.type_arguments.size()!=1) throw unsupported();
                    type=opt.when?param.type_arguments.front():param;
                    if (!type.is_array() || !type.nominal.empty()) throw unsupported();
                }
                if (i) { arguments+=", "; raw_arguments+=", "; }
                const bool present=presence & (1u<<conditions.size());
                const auto field_start=bits/8;
                auto optional=[&](const std::string& value) {
                    auto tag=sizes.find(opt.when->first);
                    if (tag==sizes.end() || (type.is_fixed_integer() && type.bits%8)) throw unsupported();
                    auto condition=[&](std::string value) {
                        if (opt.mask) value="("+value+" & "+std::to_string(*opt.mask)+")";
                        // A single flag has exactly two possible masked values.
                        // Express its complement directly, avoiding an infeasible
                        // ordering branch in the integer solver.
                        if (!present && opt.mask && *opt.mask && !(*opt.mask & (*opt.mask-1)))
                            return "    requires "+value+" == "+std::to_string(opt.when->second ^ *opt.mask)+"\n";
                        return "    requires "+value+(present?" == ":" != ")+std::to_string(opt.when->second)+"\n";
                    };
                    auto some="Some("+value+")";
                    auto current=present?some:"None";
                    conditions.push_back({field_start,arguments.size(),current.size(),
                        condition(tag->second.argument),condition(tag->second.read),present?"None":some});
                    // A missing conditional can lie on either side of the tag.
                    // Give each list induction a separate, nonempty interval.
                    auto& cases=conditions.back().raw_cases;
                    if (!present && !opt.mask && tag->second.width && tag->second.width<=64) {
                        auto pre="    requires "+tag->second.read;
                        auto n=std::to_string(opt.when->second)+"\n";
                        if (opt.when->second) cases.push_back(pre+" < "+n);
                        if (opt.when->second<(UINT64_MAX>>(64-tag->second.width))) cases.push_back(pre+" > "+n);
                    }
                    if (cases.empty()) cases.push_back(conditions.back().raw_guard);
                    arguments+=current;
                };
                if (type.kind==TypeKind::Named && !opt.length) {
                    if (!segments.empty() || depth>=16 || bits%8 || !type.type_arguments.empty()) throw unsupported();
                    auto key=program.namespaces?program.namespaces->lookup(type.nominal,field.span):type.nominal;
                    auto nested=std::find_if(program.structures.begin(),program.structures.end(),
                        [&](const auto& item){return item.name==key;});
                    if (nested==program.structures.end() || !nested->header_layout ||
                        (nested->span.file!=decl.span.file && record.span.file!=decl.span.file)) throw unsupported();
                    if (opt.when && !present) {
                        // The mismatched encoder still needs an arbitrary value,
                        // including the fields of nested fixed records.
                        auto opposite=[&](auto& build,const hir::StructureDefinition& d,unsigned level)->std::string {
                            if (level>=16) throw unsupported();
                            std::string members;
                            for (const auto& member:d.fields) {
                                if (!members.empty()) members+=", ";
                                const auto& t=member.type;
                                if (t.is_fixed_integer()) members+=parameter(t,member.span);
                                else {
                                    if (t.kind!=TypeKind::Named || d.span.file!=decl.span.file) throw unsupported();
                                    auto id=program.namespaces?program.namespaces->lookup(t.nominal,member.span):t.nominal;
                                    auto found=std::find_if(program.structures.begin(),program.structures.end(),
                                        [&](const auto& v){return v.name==id;});
                                    if (found==program.structures.end() || !found->header_layout) throw unsupported();
                                    members+=t.nominal+"("+build(build,*found,level+1)+")";
                                }
                            }
                            return members;
                        };
                        optional(type.nominal+"("+opposite(opposite,*nested,depth+1)+")");
                        raw_arguments+="None";
                        continue;
                    }
                    auto [args,raw]=self(self,*nested,path+field.name+".",depth+1);
                    auto value=type.nominal+"("+args+")";
                    auto decoded=type.nominal+"("+raw+")";
                    if (opt.when) {
                        optional(value);
                        raw_arguments+="Some("+decoded+")";
                    } else {
                        arguments+=value;
                        raw_arguments+=decoded;
                    }
                    continue;
                }
                auto arg=parameter(type,field.span);
                if (opt.when) {
                    optional(arg);
                    if (!present) {
                        raw_arguments+="None";
                        continue;
                    }
                } else arguments+=arg;
                if (opt.uleb128 || opt.prefix_int) {
                    if ((opt.uleb128 && bits%8) || rest || !segments.empty() || !extensions.empty() ||
                        !conditions.empty() || type.kind!=TypeKind::Unsigned || !type.bits || type.bits>64)
                        throw unsupported();
                    const auto prefix=opt.prefix_int?(1u<<(8-bits%8))-1:0u;
                    const auto maximum=UINT64_MAX>>(64-type.bits);
                    const unsigned count=(type.bits+6)/7;
                    if (prefix>maximum) throw unsupported();
                    full_prefix=prefix==maximum;
                    // Otherwise even the largest penultimate partial sum fits.
                    if (prefix && !full_prefix && maximum-prefix < (UINT64_C(1)<<(7*(count-1)))) throw unsupported();
                    groups=count+unsigned(opt.prefix_int);
                    digits=opt.prefix_int?form:form+1;
                    last_mask=(1u<<((type.bits-1)%7+1))-1;
                    auto value="("+arg+" as UInt[64])";
                    std::string read;
                    if (prefix) {
                        prefix_field=path+field.name;
                        // The inline form of a one-bit prefix is always zero.
                        // A saturated prefix can carry zero even in a long form.
                        prefix_max=!digits?prefix-1:digits==count?maximum:
                            std::min(maximum,prefix+((UINT64_C(1)<<(7*digits))-1));
                        auto pos=std::to_string(bits/8),mask=std::to_string(prefix);
                        auto head="(("+input+"["+absolute(bits/8)+"] & "+mask+") as UInt[64])";
                        prefix_guard="    requires "+head+(form?" == ":" < ")+mask+"\n";
                        group_guard="    requires "+value+(form?" >= ":" < ")+mask+"\n";
                        checks+="    ensures ((result["+pos+"] & "+mask+") as UInt[64]) == "+(form?mask:value)+"\n";
                        if (bits%8==0) field_end(bits/8+1);
                        bits+=8-bits%8;
                        read=head;
                        value="("+value+" - "+mask+")";
                    }
                    group_start=bits/8;
                    if (digits>1) group_guard+="    requires "+value+" >= "+std::to_string(UINT64_C(1)<<(7*(digits-1)))+"\n";
                    if (digits && digits<count)
                        group_guard+="    requires "+value+" < "+std::to_string(UINT64_C(1)<<(7*digits))+"\n";
                    // Check each base-128 digit directly against the source
                    // value. Reconstruct raw input independently by addition.
                    std::string sum;
                    for (unsigned j=0;j<digits;++j) {
                        auto pos=std::to_string(bits/8),shift=std::to_string(7*j);
                        auto extra=j+1<digits?"128":"0";
                        checks+="    ensures (result["+pos+"] as UInt[64]) == (("+value+" >> "+shift+") & 127) + "+extra+"\n";
                        if (j) sum+=" + ";
                        sum+="((("+input+"["+absolute(bits/8)+"] as UInt[64]) - "+extra+") << "+shift+")";
                        bits+=8;
                        field_end(bits/8);
                    }
                    if (prefix && digits && (digits==count || full_prefix)) {
                        prefix_sum="("+sum+")";
                        prefix_limit="(("+std::to_string(maximum)+" as UInt[64]) - "+read+")";
                    }
                    if (digits) read=prefix?read+" + ("+sum+")":sum;
                    read="("+read+").try_as::["+type.display()+"]().ok().value_or(0)";
                    raw_arguments+=read;
                    sizes[path+field.name]={arg,read,type.bits};
                    continue;
                }
                if (type.is_array()) {
                    if (bits%8 || type.sequence_element()!=Type::natural(8) || type.extent>(SIZE_MAX-bits)/8)
                        throw unsupported();
                    auto begin=position(bits/8),raw_begin=raw_position(bits/8);
                    bits+=std::size_t(type.extent)*8;
                    checks+="    ensures result["+begin+":"+position(bits/8)+"] == "+arg+".to_bytes()\n";
                    auto read=input+"["+raw_begin+":"+raw_position(bits/8)+"].to_array("+
                        std::to_string(type.extent)+").value_or(array.fill(0))";
                    raw_arguments+=opt.when?"Some("+read+")":read;
                    if (type.extent) field_end(bits/8);
                    continue;
                }
                if (opt.extended) {
                    const auto& e=*opt.extended;
                    if (depth || extensions.size()>=2 || !conditions.empty() || !segments.empty() ||
                        bits%8+e.bits>8 || !e.tag || type.bits<=e.small ||
                        (e.offset?type.bits<=e.large:type.bits>e.large))
                        throw origin.unknown("unsupported canonical extension width or layout");
                    // Each digit of the case number selects one of three widths.
                    const auto mode=extensions.empty()?form%3:form/3;
                    const auto first=std::to_string(e.tag);
                    const auto split=(std::uint64_t{1}<<e.small)+(e.offset?e.tag:0);
                    const auto boundary=std::to_string(split);
                    const auto marker=std::to_string(e.tag+(mode==2));
                    const auto mask=std::to_string((1u<<e.bits)-1);
                    const auto tag_byte=bits/8;
                    const auto shift=std::to_string(8-bits%8-e.bits);
                    auto tag_at=[&](const std::string& data) {
                        auto at=data==input?absolute(tag_byte):std::to_string(tag_byte);
                        return "(("+data+"["+at+"] >> "+shift+") & "+mask+")";
                    };
                    const auto tag=tag_at(input);
                    const auto value="("+arg+" as UInt[64])";
                    if (bits%8==0) field_end(bits/8+1);
                    // Tags share the byte. Extras follow that byte in field order.
                    const auto cursor=bits/8+1+pending_bytes;
                    bits+=e.bits;
                    Extension ext{cursor,cursor,{},{},{},{},{},{},{}};
                    if (!mode && e.tag+2<(1u<<e.bits))
                        ext.reserved="    requires "+tag+" > "+std::to_string(e.tag+1)+"\n";
                    checks+="    ensures ("+tag_at("result")+" as UInt[64]) == "+(mode?marker:value)+"\n";
                    if (!mode) {
                        ext.encode="    requires "+value+" < "+first+"\n";
                        ext.tag="    requires "+tag+" < "+first+"\n";
                        ext.number="("+tag+" as UInt[64])";
                        if (e.offset) {
                            const auto limit=std::to_string(split+(std::uint64_t{1}<<e.large));
                            ext.overflow="    requires "+value+" >= "+limit+"\n";
                        }
                    } else {
                        const auto width=mode==1?e.small:e.large;
                        const auto base=mode==1?first:boundary;
                        ext.encode="    requires "+value+" >= "+base+"\n";
                        if (mode==1) ext.encode+="    requires "+value+" < "+boundary+"\n";
                        else if (e.offset)
                            ext.encode+="    requires "+value+" < "+std::to_string(split+(std::uint64_t{1}<<width))+"\n";
                        ext.tag="    requires "+tag+" == "+marker+"\n";
                        auto read=[&](const std::string& at) {
                            return ".read_be_at::[UInt["+std::to_string(width)+"]]("+at+").value_or(0) as UInt[64])";
                        };
                        ext.number="("+input+read(absolute(cursor));
                        if (e.offset) ext.number="("+ext.number+" + "+base+")";
                        else ext.lower=base;
                        checks+="    ensures (result"+read(std::to_string(cursor))+" == "+value+(e.offset?" - "+base:"")+"\n";
                        if (type.bits<width) ext.upper=std::to_string((std::uint64_t{1}<<type.bits)-1);
                        pending_bytes+=width/8;
                        ext.end+=width/8;
                        field_end(ext.end);
                    }
                    if (bits%8==0) { bits+=pending_bytes*8; pending_bytes=0; }
                    raw_arguments+=ext.number+".try_as::["+type.display()+"]().ok().value_or(0)";
                    sizes[path+field.name]={arg,ext.number,e.offset?e.large+1:type.bits};
                    ext.origin=origin;
                    extensions.push_back(std::move(ext));
                    continue;
                }
                if (opt.rest) {
                    if (bits%8 || !segments.empty() || !extensions.empty() || !signatures.empty())
                        throw unsupported();
                    tail=arg;
                    encoded_extra=" + "+arg+".byte_length()";
                    checks+="    ensures result["+std::to_string(bits/8)+":] == "+arg+"\n";
                    raw_arguments+=input+"["+raw_position(bits/8)+":"+offset+" + "+extent+"]";
                    continue;
                }
                if (type.is_blob() || opt.count || (type.is_list() && opt.length)) {
                    const auto& n=opt.count?opt.count:opt.length;
                    Counted* counted=nullptr;
                    if (opt.count || type.is_list()) {
                        // Further counted fields can follow a variable prefix.
                        // A byte-sized list still needs its own alignment partition.
                        const bool more=i+1!=record.fields.size();
                        if (depth || !type.is_list() || inputs>=max_byte_proof_inputs ||
                            (more && (!opt.count || !layout.fields[i+1].count)) ||
                            (!segments.empty() && !opt.count) || !extensions.empty() || n.offset || !n.other.empty() || n.scale!=1)
                            throw unsupported();
                        const auto& item=type.sequence_element();
                        Counted list{arg,field.name,"",{},!opt.count};
                        unsigned stride=0;
                        auto word=[&](const Type& t,bool little,std::string member) {
                            if (!t.is_fixed_integer() || t.bits%8 || t.bits>504)
                                throw origin.unknown("expected byte-aligned integer list");
                            list.words.push_back({member,std::string(little?".read_le_at::[":".read_be_at::[")+t.display()+"]",
                                little?".to_le_bytes()":".to_be_bytes()",stride,t.bits/8});
                            stride+=t.bits/8;
                        };
                        if (opt.count && item.kind!=TypeKind::Named) word(item,opt.little,"");
                        else {
                            if (item.kind!=TypeKind::Named || !item.type_arguments.empty()) throw unsupported();
                            const auto key=program.namespaces?program.namespaces->lookup(item.nominal,field.span):item.nominal;
                            auto row=std::find_if(program.structures.begin(),program.structures.end(),
                                [&](const auto& r){return r.name==key;});
                            if (row==program.structures.end() || row->span.file!=decl.span.file ||
                                !row->header_layout || row->header_layout->signature || row->fields.size()>16 ||
                                !hir::integer_row_width(*row,row->header_layout->fields)) throw unsupported();
                            for (std::size_t j=0;j<row->fields.size();++j)
                                word(row->fields[j].type,row->header_layout->fields[j].little,"."+row->fields[j].name);
                            // @length builds the body before comparing lengths. @count checks first.
                            list.rows=true;
                            if (!opt.count && stride>(INT64_MAX-1)/maximum_list_elements) throw unsupported();
                        }
                        list.stride=std::to_string(stride);
                        list.origin=origin;
                        lists.push_back(std::move(list));
                        counted=&lists.back();
                    }
                    if (type.is_text() && rest) throw unsupported();
                    auto measured=arg+(counted?".length()":".byte_length()");
                    if (counted && counted->byte_length) measured+=" * "+counted->stride;
                    std::string length,declared,minimum,raw_minimum;
                    if (bits%8 || ((n.offset || !n.other.empty()) && !n.subtract)) throw unsupported();
                    if (n.bits) {
                        // Only widths with a representable maximum and a reachable
                        // oversized input can use the two complementary contracts.
                        if (n.bits>=64)
                            throw origin.unknown("automatic length prefix needs UInt[8], UInt[16] or UInt[32]");
                        prefixed=true;
                        length=std::to_string((std::uint64_t{1}<<n.bits)-1);
                        checks+="    ensures (result.read_"+std::string(opt.little?"le":"be")+
                            "_at::[UInt["+std::to_string(n.bits)+"]]("+position(bits/8)+
                            ").value_or(0) as UInt[64]) == "+measured+"\n";
                        raw_declared="("+input+".read_"+std::string(opt.little?"le":"be")+
                            "_at::[UInt["+std::to_string(n.bits)+"]]("+raw_position(bits/8)+
                            ").value_or(0) as UInt[64])";
                        bits+=n.bits;
                        field_end(bits/8);
                    } else {
                        direct=true;
                        // Resolve lengths relative to the declaring record. A
                        // nested header can have names shared by its parent.
                        auto term=[&](const std::string& key,std::uint64_t scale) {
                            auto source=sizes.find(path+key);
                            if (source==sizes.end()) throw unsupported();
                            const auto& field_size=source->second;
                            if (!field_size.width) throw unsupported();
                            if (field_size.width>32) {
                                if (path+key==prefix_field && scale==1 && !n.offset && n.other.empty() &&
                                    !depth && i+1==record.fields.size() && segments.empty() &&
                                    type.kind==TypeKind::Bytes)
                                    wide_payload=true;
                                else raw_layout=false;
                            }
                            // A contract must never multiply before checking
                            // that the whole field domain fits in UInt[64].
                            if (scale!=1 && (field_size.width>32 ||
                                scale>UINT64_MAX/((std::uint64_t{1}<<field_size.width)-1)))
                                throw origin.unknown("scaled length needs a safe UInt[64] product from a field up to 32 bits");
                            auto scaled=[&](const std::string& value) {
                                auto cast="("+value+" as UInt[64])";
                                return scale==1?cast:"("+cast+" * "+std::to_string(scale)+")";
                            };
                            return SizeField{scaled(field_size.argument),scaled(field_size.read),field_size.width};
                        };
                        auto left=term(n.source,n.scale);
                        length=left.argument;
                        raw_declared=left.read;
                        if (n.offset || !n.other.empty()) {
                            if (!raw_layout) throw unsupported();
                            declared=length;
                            if (n.other.empty()) {
                                if (n.offset>=((std::uint64_t{1}<<left.width)-1)*n.scale) throw unsupported();
                                raw_minimum=minimum=std::to_string(n.offset);
                            } else {
                                auto right=term(n.other,n.other_scale);
                                if (!raw_layout) throw unsupported();
                                minimum=right.argument;
                                raw_minimum=right.read;
                            }
                            subtracts=true;
                            length+=" - "+minimum;
                        }
                    }
                    if (segments.empty()) body_at=bits/8;
                    auto body=measured;
                    auto begin=position(bits/8),raw_begin=raw_position(bits/8);
                    auto scale=counted && !counted->byte_length?" * "+counted->stride:"";
                    encoded_extra+=" + "+body+scale;
                    raw_extra+=" + "+(minimum.empty()?raw_declared:"("+raw_declared+" - "+raw_minimum+")")+scale;
                    // Later inline lengths can embed all earlier offsets.
                    if (raw_extra.size()>8192)
                        throw origin.unknown("length expression budget exceeded");
                    auto end=position(bits/8);
                    raw_ends.push_back({raw_position(bits/8),raw_declared,raw_minimum,{},origin});
                    if (counted) {
                        counted->begin=begin;
                        counted->raw_begin=raw_begin;
                        counted->declared=raw_declared;
                        raw_arguments+=decoded_list+"."+field.name;
                    } else {
                        raw_arguments+=input+"["+raw_begin+":"+raw_ends.back().end+"]";
                        if (type.is_text()) {
                            raw_ends.back().text_begin=raw_begin;
                            raw_arguments+=".decode_utf8().ok().value_or(\"\")";
                        }
                        checks+="    ensures result["+begin+":"+end+"] == "+arg+(type.is_text()?".encode_utf8()":"")+"\n";
                    }
                    segments.push_back({path+field.name,begin,end,body,
                                        n.bits?body+" <= "+length:length+" == "+body,
                                        n.bits?body+" > "+length:length+" != "+body,n.bits!=0,depth,declared,minimum,origin});
                    continue;
                }
                if (!type.is_fixed_integer() || opt.length) throw unsupported();
                auto read=header_integer(type,opt,field,bits,arg,input,checks,position,raw_position,field_end);
                raw_arguments+=opt.when?"Some("+read+")":read;
                if (!opt.when && type.kind==TypeKind::Unsigned && type.bits<=64)
                    sizes[path+field.name]={arg,read,type.bits};
                if (!depth && (opt.body_length || opt.frame_length) && type.bits<=32) {
                    total=opt.frame_length;
                    frame_size="("+read+" as UInt[64])";
                }
                bits+=type.bits;
                if (bits%8==0) { bits+=pending_bytes*8; pending_bytes=0; }
            }
            return {arguments,raw_arguments};
        };
        const auto [args,raw_args]=construct(construct,decl,"",0);
        const auto value=name+"("+args+")";
        if (!bits || bits%8)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: expected whole header bytes",decl.span);
        const auto size=position(bits/8);
        const auto encode="encode_"+name+"("+value+")";
        HeaderProof proof{{},bits/8,decl.span,segments.size(),prefixed,direct,subtracts,raw_layout,
                          static_cast<unsigned>(conditions.size()),static_cast<unsigned>(extensions.size()),{bits/8}};
        const bool counted=!lists.empty();
        proof.records=counted && lists.front().byte_length;
        proof.counted=counted && !proof.records;
        proof.counted_rows=proof.counted && lists.front().rows;
        proof.list_count=lists.size();
        proof.rest=rest;
        proof.framed=!frame_size.empty() && raw_layout && !counted && conditions.empty() && extensions.empty();
        if (counted && !raw_layout)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: count needs an arbitrary-input proof",decl.span);
        if (!extensions.empty() && !raw_layout)
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: extension needs an arbitrary-input proof",decl.span);
        if (groups && !raw_layout) throw Diagnostic("E_PROOF_UNKNOWN","not proved: variable integer needs an arbitrary-input proof",decl.span);
        proof.groups=groups;
        proof.prefix_integer=!prefix_guard.empty();
        proof.positioned=positioned;
        proof.child=child;
        std::string encoding_case=group_guard;
        std::string guards;
        for (const auto& c:conditions) guards+=c.guard;
        auto root_for=[&](std::string label,const std::string& clauses,bool raw=false,bool indexed=false,
                          const std::string& extra="",const std::vector<std::string>& descriptions={}) {
            if (!raw && full_prefix && form>1) return;
            auto params=(raw?input+": Bytes"+
                (rest?", "+offset+": UInt[64], "+extent+": UInt[64], "+budget+": UInt[64]":
                 positioned?", "+offset+": UInt[64], "+budget+": UInt[64]":""):parameters)+
                (indexed?", "+index+": UInt[64]":"")+extra;
            auto key="<prove:"+identity+":"+std::to_string(form)+":"+std::to_string(presence)+":"+
                std::to_string(proof.obligations.size())+">";
            emit_header_root(program,decl.span,limits,key,params,"Bytes",(raw?"":encoding_case+guards)+clauses);
            proof.obligations.push_back({key,std::move(label),origin});
            if (!child) return;
            auto& plan=proof.calls[key];
            plan.callee=(raw?"scan_":"encode_")+child->name;
            auto result=raw?"(Bytes, UInt[64], UInt[64], Result[Option[("+child->name+", UInt[64])], "+
                             child->name+"ReadError])":"("+child->name+", Option[Bytes])";
            for (const auto& description:descriptions) {
                auto id=key+"<call:"+std::to_string(plan.descriptions.size())+">";
                emit_header_root(program,decl.span,limits,id,params,result,"    return ("+description+")\n");
                plan.descriptions.push_back(id);
            }
        };
        if (child) {
            const auto& source=sizes.at(decl.fields[1].name);
            paired_encoding(*child,form,name,args,checks,size,source.argument,root_for);
        }
        // A value too large for the last offset form must be rejected
        // regardless of the following fields. Earlier extensions still fit.
        for (const auto& ext:extensions) {
            llvm::SaveAndRestore<HeaderOrigin> at_ext(origin,ext.origin);
            if (!ext.overflow.empty())
                root_for("extension overflow",ext.overflow+"    ensures "+encode+" == None\n    return b\"\"\n");
            encoding_case+=ext.encode;
        }
        // Try every inconsistent presence pattern, including simultaneous mismatches.
        for (unsigned wrong_mask=1;wrong_mask<(1u<<conditions.size());++wrong_mask) {
            auto wrong=args;
            for (auto i=conditions.size();i--;) {
                const auto& c=conditions[i];
                if (wrong_mask & (1u<<i)) wrong.replace(c.argument_start,c.argument_length,c.opposite);
            }
            root_for("conditional mismatch "+std::to_string(wrong_mask),
                     "    ensures encode_"+name+"("+name+"("+wrong+")) == None\n    return b\"\"\n");
        }
        // The encoder checks local lengths before evaluating nested
        // encode calls in its final join. The decoder uses wire order.
        auto encoding_order=segments;
        std::stable_sort(encoding_order.begin(),encoding_order.end(),
                         [](const auto& a,const auto& b){return a.depth<b.depth;});
        std::string requires_size;
        // A canonical tenth continuation requires at least 2^63
        // payload bytes. Check rejection without assuming a mismatch.
        const bool oversized=wide_payload && digits==10;
        if (oversized)
            root_for("unrepresentable payload","    ensures "+encode+" == None\n    return b\"\"\n");
        for (const auto& part:encoding_order) {
            llvm::SaveAndRestore<HeaderOrigin> at_part(origin,part.origin);
            if (oversized) break;
            if (!part.minimum.empty()) {
                root_for(part.name+" length underflow",requires_size+
                    "    requires "+part.declared+" < "+part.minimum+"\n    ensures "+encode+
                    " == None\n    return b\"\"\n");
                requires_size+="    requires "+part.declared+" >= "+part.minimum+"\n";
            }
            root_for(part.name+(part.prefixed?" length overflow":" length mismatch"),
                     requires_size+"    requires "+part.invalid+"\n    ensures "+encode+
                     " == None\n    return b\"\"\n");
            requires_size+="    requires "+part.valid+"\n";
        }
        if (wide_payload)
            requires_size+="    requires "+segments.front().body+" <= "+std::to_string(INT64_MAX-1-bits/8)+"\n";
        // Each obligation checks its own output length under the same input contract.
        auto add=[&](std::string label,const std::string& postconditions,std::string extra="") {
            if (child || oversized) return;
            root_for(label,requires_size+extra+"    ensures result.byte_length() == "+size+"\n"+
                     postconditions+"    return "+encode+".value_or(b\"\")\n");
        };
        if (rest) {
            // A representable record must fit the blob ceiling, including its prefix.
            requires_size+="    requires "+tail+".byte_length() <= "+
                std::to_string(INT64_MAX-1-bits/8)+"\n";
        }
        add("wire layout",checks);
        // An arbitrary index checks the field order independently of the
        // generated decoder. The ordinary layout root includes empty lists.
        for (const auto& list:lists) {
            llvm::SaveAndRestore<HeaderOrigin> at_list(origin,list.origin);
            std::string layout;
            for (const auto& word:list.words) {
                auto element="result"+word.method+"("+list.begin+" + "+std::to_string(word.offset)+" + "+index+" * "+list.stride+")";
                layout+="    ensures "+element+".is_some()\n"+
                        "    ensures "+element+".value_or(0) == "+list.argument+"["+index+"]"+word.member+"\n";
            }
            root_for("encoded element of "+list.field,requires_size+
                     "    requires "+index+" < "+list.argument+".length()\n"+
                     layout+"    return "+encode+".value_or(b\"\")\n",false,true);
        }
        add("round trip","    ensures read_"+name+"(result) == Some(("+value+", "+size+"))\n");
        if (rest) {
            // scan uses an explicit record boundary. read consumes its entire buffer.
            const auto scan="scan_"+name+"("+input+", "+offset+", "+extent+", "+budget+")";
            auto window=[&](std::string label,std::string pre,std::string expected) {
                root_for(label,pre+"    ensures "+scan+" == "+expected+"\n    return "+input+"\n",true);
            };
            const auto large="Err("+name+"ReadError.TooLarge)";
            auto length=input+".byte_length()";
            window("invalid start","    requires "+offset+" > "+length+"\n","Err("+name+"ReadError.InvalidStart)");
            auto valid="    requires "+offset+" <= "+length+"\n";
            window("read budget",valid+"    requires "+extent+" > "+budget+"\n",large);
            valid+="    requires "+extent+" <= "+budget+"\n";
            window("end overflow",valid+"    requires "+extent+" > ~"+offset+"\n",large);
            window("incomplete window",valid+"    requires "+extent+" <= ~"+offset+"\n    requires "+
                extent+" > "+length+" - "+offset+"\n","Ok(None)");
            valid+="    requires "+extent+" <= "+length+" - "+offset+"\n";
            std::size_t begin=0;
            for (const auto& [limit,source]:field_ends) {
                llvm::SaveAndRestore<HeaderOrigin> at_field(origin,source);
                for (const auto& c:conditions) if (begin==c.offset) valid+=c.raw_guard;
                auto stop=std::to_string(limit);
                window("short window at "+std::to_string(begin),valid+"    requires "+extent+" < "+stop+"\n",large);
                valid+="    requires "+extent+" >= "+stop+"\n";
                begin=limit;
            }
            for (const auto& c:conditions) if (begin==c.offset) valid+=c.raw_guard;
            window("complete window",valid,"Ok(Some(("+name+"("+raw_args+"), "+offset+" + "+extent+")))");
            return proof;
        }
        add("header truncation","    ensures scan_"+name+"(result[:"+std::to_string((segments.empty()?bits/8:body_at)-1)+"]) == Ok(None)\n");
        add("trailing byte","    ensures scan_"+name+"(result + b\"!\") == Ok(Some(("+value+", "+size+")))\n");
        if ((!extensions.empty() || groups) && segments.empty()) {
            add("exact header budget","    ensures scan_"+name+"(result, 0, "+size+") == Ok(Some(("+
                value+", "+size+")))\n");
            add("short header budget","    ensures scan_"+name+"(result, 0, "+size+"-1) == Err("+name+
                "ReadError.TooLarge)\n");
        }
        if (!segments.empty()) {
            if (segments.back().end!=size) {
                add("suffix truncation","    ensures scan_"+name+"(result[:result.byte_length()-1]) == Ok(None)\n");
                add("suffix budget","    ensures scan_"+name+"(result, 0, result.byte_length()-1) == Err("+name+"ReadError.TooLarge)\n");
            }
            add("exact read budget","    ensures scan_"+name+"(result, 0, result.byte_length()) == Ok(Some(("+
                value+", result.byte_length())))\n");
            add("header budget","    ensures scan_"+name+"(result, 0, "+std::to_string(body_at-1)+") == Err("+name+"ReadError.TooLarge)\n");
            for (const auto& part:segments) {
                llvm::SaveAndRestore<HeaderOrigin> at_part(origin,part.origin);
                if (positioned && !prefix_max && !paired_extensions) continue;
                auto positive="    requires "+part.body+" > 0\n";
                add(part.name+" truncation","    ensures scan_"+name+"(result[:"+part.end+"-1]) == Ok(None)\n",positive);
                auto list=std::find_if(lists.begin(),lists.end(),[&](const auto& item){return item.field==part.name;});
                if (list!=lists.end() && list->rows && !list->byte_length && list->stride!="1") {
                    // With no body, a short budget can still cover the first
                    // word. In this case the first missing byte wins.
                    auto limit=part.body+" * "+list->stride;
                    auto first=std::to_string(list->words.front().bytes);
                    auto probe="    ensures scan_"+name+"(result[:"+part.begin+"], 0, "+part.end+"-1) == ";
                    if (list->words.size()==1)
                        add(part.name+" first word budget",probe+"Err("+name+"ReadError.TooLarge)\n",
                            "    requires "+part.body+" == 1\n");
                    add(part.name+" missing first word",probe+"Ok(None)\n","    requires "+limit+" > "+first+"\n");
                } else {
                    add(part.name+" declared budget","    ensures scan_"+name+"(result[:"+part.begin+
                        "], 0, "+part.end+"-1) == Err("+name+"ReadError.TooLarge)\n",positive);
                }
                add(part.name+" budget","    ensures scan_"+name+"(result, 0, "+part.end+
                    "-1) == Err("+name+"ReadError.TooLarge)\n",positive);
            }
        }
        if (proof.raw_input) {
            // Start from arbitrary input, independent of the generated encoder.
            const auto header_size=segments.empty()?bits/8:body_at;
            const auto start=absolute(header_size);
            auto end=start;
            const auto available=input+".byte_length()";
            std::size_t begin=0;
            auto frame=[&](const std::string& label,const std::string& pre,const std::string& expected) {
                root_for("frame "+label,pre+"    ensures scan_frame_"+name+"(result, 0, "+index+
                         ") == "+expected+"\n    return "+input+"\n",true,true);
            };
            auto frame_error=[&](const std::string& label,const std::string& pre,const std::string& expected) {
                frame(label,pre,expected);
                root_for("frame parser "+label,pre+"    ensures parse_frame_"+name+"(result) == "+
                         expected+"\n    return "+input+"\n",true);
            };
            auto scan=[&](std::string label,const std::string& pre,const std::string& expected,bool success=false) {
                // A short input before the optional field need not contain
                // the tag. Read it only after the fixed prefix is available.
                std::string post;
                for (const auto& c:conditions) if (begin>=c.offset) post+=c.raw_guard;
                post+="    ensures scan_"+name+"(result"+(positioned?", "+offset+", "+budget:"")+") == "+expected+"\n    return "+input+"\n";
                root_for(label,pre+post,true);
                // Failed and incomplete headers have the same outcome
                // before the frame reader can inspect the body budget.
                if (proof.framed && !success) frame_error(label,pre,expected);
            };
            // Partition short buffers by the first incomplete integer read.
            std::string matched;
            const auto large="Err("+name+"ReadError.TooLarge)";
            if (positioned) {
                scan("invalid start","    requires "+offset+" > "+available+"\n","Err("+name+"ReadError.InvalidStart)");
                matched="    requires "+offset+" <= "+available+"\n";
            }
            for (const auto& [limit,source]:field_ends) {
                llvm::SaveAndRestore<HeaderOrigin> at_field(origin,source);
                if (limit>header_size) break;
                auto offset=absolute(begin),stop=absolute(limit);
                if (positioned) {
                    scan("short budget at "+offset,matched+"    requires "+budget+" < "+std::to_string(limit)+"\n",large);
                    matched+="    requires "+budget+" >= "+std::to_string(limit)+"\n";
                }
                auto short_input=matched+"    requires "+available+" >= "+offset+"\n    requires "+
                                 available+" < "+stop+"\n";
                auto signature=signatures.find(limit);
                if (signature!=signatures.end()) {
                    auto bad="Err("+name+"ReadError.BadMagic)";
                    // A partial signature may already disagree. An empty
                    // fragment is always a prefix, including one-byte magic.
                    if (limit-begin>1) {
                        auto prefix=signature->second+".starts_with("+input+"["+offset+":])\n";
                        scan("bad partial signature at "+offset,short_input+"    requires not "+prefix,bad);
                        short_input+="    requires "+prefix;
                    }
                    auto full=matched+"    requires "+available+" >= "+stop+"\n    requires "+
                              input+"["+offset+":"+stop+"]";
                    scan("bad signature at "+offset,full+" != "+signature->second+"\n",bad);
                    matched=full+" == "+signature->second+"\n";
                }
                scan("short header at byte "+offset,short_input,"Ok(None)");
                begin=limit;
                if (paired_extensions) matched+="    requires "+available+" >= "+stop+"\n";
                if (proof.prefix_integer && limit==group_start)
                    matched+="    requires "+available+" >= "+stop+"\n"+prefix_guard;
                if (groups && limit>group_start && limit<=group_start+digits) {
                    const auto digit=limit-group_start-1;
                    const auto octet="("+input+"["+offset+"] as UInt[64])";
                    matched+="    requires "+available+" >= "+stop+"\n";
                    if (digit+1<digits) {
                        matched+="    requires "+octet+" >= 128\n";
                        if (full_prefix) {
                            scan("early prefix overflow",matched+"    requires "+octet+" > 128\n",
                                 "Err("+name+"ReadError.InvalidSize)");
                            matched+="    requires "+octet+" == 128\n";
                        }
                    } else {
                        auto bad="Err("+name+"ReadError.InvalidSize)";
                        if (digit && !proof.prefix_integer) {
                            scan("nonminimal ULEB128",matched+"    requires "+octet+" == 0\n",bad);
                            matched+="    requires "+octet+" > 0\n";
                        }
                        auto max=std::to_string(form+1==groups?last_mask:127);
                        if (form+1==groups)
                            scan("continuation overflow",matched+"    requires "+octet+" > "+max+"\n",bad);
                        matched+="    requires "+octet+" <= "+max+"\n";
                        if (!prefix_sum.empty()) {
                            scan("prefix addition overflow",matched+"    requires "+prefix_sum+" > "+prefix_limit+"\n",bad);
                            matched+="    requires "+prefix_sum+" <= "+prefix_limit+"\n";
                        }
                    }
                }
                // Read the tag only when its byte exists. Validate the numeric
                // extension before asking for any following field (e.g. mask).
                for (const auto& ext:extensions) {
                    llvm::SaveAndRestore<HeaderOrigin> at_ext(origin,ext.origin);
                    if (limit==ext.tag_end) {
                        matched+="    requires "+available+" >= "+stop+"\n";
                        if (!ext.reserved.empty())
                            scan("reserved extension tag",matched+ext.reserved,"Err("+name+"ReadError.InvalidSize)");
                        matched+=ext.tag;
                    }
                    if (limit!=ext.end || ext.lower.empty()) continue;
                    matched+="    requires "+available+" >= "+stop+"\n";
                    auto bad="Err("+name+"ReadError.InvalidSize)";
                    scan("nonminimal extension",matched+"    requires "+ext.number+" < "+ext.lower+"\n",bad);
                    matched+="    requires "+ext.number+" >= "+ext.lower+"\n";
                    if (!ext.upper.empty()) {
                        scan("extension overflow",matched+"    requires "+ext.number+" > "+ext.upper+"\n",bad);
                        matched+="    requires "+ext.number+" <= "+ext.upper+"\n";
                    }
                }
            }
            const auto header=matched+"    requires "+available+" >= "+start+"\n";
            // Match decoder order. A later invalid size is observable
            // only after every earlier segment has arrived in full.
            std::string complete=header;
            for (const auto& boundary:raw_ends) {
                llvm::SaveAndRestore<HeaderOrigin> at_boundary(origin,boundary.origin);
                if (!boundary.minimum.empty()) {
                    auto check=complete+"    requires "+boundary.declared;
                    scan("invalid declared size at "+end,check+" < "+boundary.minimum+"\n",
                         "Err("+name+"ReadError.InvalidSize)");
                    complete=check+" >= "+boundary.minimum+"\n";
                }
                // Check the cursor budget before forming cursor + size.
                // A long, nonminimal wire form can still denote a small body.
                if (positioned && (prefix_max || paired_extensions)) {
                    auto check=complete+"    requires "+boundary.declared;
                    auto remaining=budget+" - "+std::to_string(header_size);
                    scan("payload budget",check+" > "+remaining+"\n",large);
                    complete=check+" <= "+remaining+"\n";
                    // Even a nine-group residual can cross UInt64.max
                    // when added to a cursor near the blob ceiling.
                    if (prefix_max>UINT64_MAX-(INT64_MAX-1)) {
                        auto limit="~("+start+")";
                        scan("payload cursor overflow",complete+"    requires "+boundary.declared+" > "+limit+"\n",large);
                        complete+="    requires "+boundary.declared+" <= "+limit+"\n";
                    }
                } else if (wide_payload && digits==10) {
                    auto check=complete+"    requires "+boundary.declared;
                    auto limit=std::to_string(UINT64_MAX-bits/8);
                    scan("payload cursor overflow",check+" > "+limit+"\n","Err("+name+"ReadError.TooLarge)");
                    complete=check+" <= "+limit+"\n";
                }
                const auto& next=boundary.end;
                if (!positioned || prefix_max || paired_extensions)
                    scan("incomplete input at "+end,complete+"    requires "+next+" > "+available+"\n","Ok(None)");
                complete+="    requires "+next+" <= "+available+"\n";
                if (!boundary.text_begin.empty()) {
                    proof.utf8=true;
                    auto decode=input+"["+boundary.text_begin+":"+next+"].decode_utf8()";
                    auto error=fresh("utf8_error");
                    auto expected="Err("+name+"ReadError.InvalidUtf8("+boundary.text_begin+" + "+error+"))";
                    std::string assertions="            assert scan_"+name+"("+input+") == "+expected+"\n";
                    if (proof.framed) assertions+="            assert scan_frame_"+name+"("+input+") == "+expected+"\n"
                        "            assert parse_frame_"+name+"("+input+") == "+expected+"\n";
                    root_for("invalid UTF-8 at "+end,complete+
                        "    match "+decode+":\n"
                        "        case Err(EncodingError.InvalidUtf8("+error+")):\n"+assertions+
                        "        case Ok(_):\n"
                        "            return "+input+"\n"
                        "    return "+input+"\n",true);
                    complete+="    requires "+decode+".ok().is_some()\n";
                }
                end=next;
            }
            if (counted) {
                // Each index is universal over just one list. An empty
                // neighbouring list must not make any field check vacuous.
                for (const auto& list:lists) {
                    llvm::SaveAndRestore<HeaderOrigin> at_list(origin,list.origin);
                    const auto& decoded=decoded_list;
                    auto next=fresh("consumed");
                    auto pre=complete;
                    auto items=decoded+"."+list.field;
                    auto count=list.declared;
                    if (list.byte_length) {
                        count="("+list.declared+" // "+list.stride+")";
                        if (list.stride!="1") {
                            auto represented=count+" * "+list.stride;
                            // Floor division by the positive stride cannot round up.
                            scan("partial record",pre+"    requires "+represented+" < "+list.declared+"\n",
                                 "Err("+name+"ReadError.InvalidSize)");
                            pre+="    requires "+represented+" == "+list.declared+"\n";
                        }
                    }
                    // Prove the row boundary once. Every word is then checked
                    // against an independent constant slice within that row.
                    auto row=fresh("row");
                    auto at=fresh("row_start");
                    auto fields="        val "+at+" = "+list.raw_begin+" + "+index+" * "+list.stride+"\n"+
                        "        val "+row+" = "+input+"["+at+":"+at+" + "+list.stride+"]\n";
                    for (const auto& word:list.words) {
                        fields+="        assert "+items+"["+index+"]"+word.member+word.write+" == "+row+
                                "["+std::to_string(word.offset)+":"+std::to_string(word.offset+word.bytes)+"]\n";
                    }
                    auto pair=fresh("pair");
                    auto decode=
                        "    val ("+decoded+", "+next+") = match read_"+name+"("+input+"):\n"+
                        "        case Some("+pair+"):\n            "+pair+"\n"+
                        "        case None:\n            assert false\n            return "+input+"\n"+
                        "    assert "+next+" == "+end+"\n"+
                        "    assert "+decoded+" == "+name+"("+raw_args+")\n"+
                        "    assert "+items+".length() == "+count+"\n"+
                        "    if "+index+" < "+count+":\n"+fields+
                        "    return "+input+"\n";
                    if (conditions.empty()) root_for("decoded "+list.field,pre+decode,true,true);
                    else {
                        if (conditions.size()!=1) throw Diagnostic("E_PROOF_UNKNOWN","not proved: multiple list conditions",decl.span);
                        for (const auto& guard:conditions.front().raw_cases)
                            root_for("decoded "+list.field,pre+guard+decode,true,true);
                    }
                }
            } else if (child) {
                const auto& source=sizes.at(decl.fields[1].name);
                paired_reading(*child,form,name,raw_args,source.read,complete,input,offset,budget,end,root_for);
            } else scan(segments.empty()?"complete header":"complete input",complete,
                 "Ok(Some(("+name+"("+raw_args+"), "+end+")))",true);
            if (proof.framed) {
                // start=0. The independent budget bounds the body only.
                const auto header_value=name+"("+raw_args+")";
                if (total) {
                    frame_error("short declared length",complete+"    requires "+frame_size+" < "+end+"\n",
                          "Err("+name+"ReadError.InvalidSize)");
                    complete+="    requires "+frame_size+" >= "+end+"\n";
                }
                auto body=total?"("+frame_size+" - ("+end+"))":frame_size;
                auto next=total?frame_size:end+" + "+frame_size;
                root_for("frame boundary",complete+"    ensures parse_frame_"+name+"(result) == Ok(Some(("+
                         header_value+", "+end+", "+body+")))\n    return "+input+"\n",true);
                frame("body budget",complete+"    requires "+body+" > "+index+"\n",
                      "Err("+name+"ReadError.TooLarge)");
                complete+="    requires "+body+" <= "+index+"\n";
                frame("incomplete body",complete+"    requires "+next+" > "+available+"\n","Ok(None)");
                frame("complete body",complete+"    requires "+next+" <= "+available+"\n",
                      "Ok(Some(("+header_value+", "+input+"["+end+":"+next+"], "+next+")))");
            }
        }
        return proof;
    }
    return {};
}
inline std::optional<HeaderProof> prepare_header_proof(hir::Program& program,const std::string& identity,
                                                       const std::string& name,frontend::Limits limits) {
    std::optional<hir::Signatures> resolved;
    for (const auto& d:program.structures)
        if (d.name==identity && d.header_layout) {
            if (auto tail=prepare_list_tail(program,d,name,limits)) return tail;
            if (auto marked=header_fold::prepare_marker(program,d,name,limits,[&](const auto& key,const auto& child) {
                    return prepare_header_proof(program,key,child,limits);
                })) return marked;
            if (auto fold=header_fold::prepare(program,d,name,limits)) return fold;
            if (auto records=prepare_bounded_records(program,d,name,limits)) return records;
        }
    auto proof=prepare_header_case(program,identity,name,limits,0,0,resolved);
    if (!proof || (!proof->conditional && !proof->extensions && !proof->groups)) return proof;
    auto prefix=[&](unsigned form,unsigned presence) {
        std::string label;
        if (proof->groups) label=std::string(proof->prefix_integer?"prefix integer width ":"ULEB128 width ")+std::to_string(form+1)+": ";
        for (unsigned i=0;i<proof->extensions;++i,form/=3)
            label+=form%3==0?"inline: ":form%3==1?"short extension: ":"long extension: ";
        for (unsigned i=0;i<proof->conditional;++i) label+=(presence & (1u<<i))?"present: ":"absent: ";
        return label;
    };
    for (auto& item:proof->obligations) item.label=prefix(0,0)+item.label;
    const auto cases=proof->groups?proof->groups:proof->extensions==2?9u:proof->extensions?3u:1u;
    for (unsigned form=0;form<cases;++form) {
        for (unsigned presence=0;presence<(1u<<proof->conditional);++presence) {
            if (!form && !presence) continue;
            auto next=prepare_header_case(program,identity,name,limits,presence,form,resolved);
            proof->calls.merge(next->calls);
            proof->widths.insert(next->bytes);
            proof->raw_input=proof->raw_input && next->raw_input;
            for (auto& item:next->obligations) {
                item.label=prefix(form,presence)+item.label;
                proof->obligations.push_back(std::move(item));
            }
        }
    }
    if (proof->child) {
        auto nested=prepare_header_proof(program,proof->child->identity,proof->child->name,limits);
        if (!nested || !nested->positioned || !nested->raw_input || !nested->prefix_integer ||
            nested->payloads!=1 || !nested->calls.empty())
            throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing child record contract",proof->site);
        proof->obligations.insert(proof->obligations.begin(),nested->obligations.begin(),nested->obligations.end());
    }
    return proof;
}
} // namespace lang
