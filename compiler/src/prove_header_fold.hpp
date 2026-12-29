#pragma once
#include "prove_header_switch.hpp"

namespace lang::header_fold {
// Check the two induction rules against verified MIR. Each register denotes
// its defining value. Edge parameters forward values, except at the induction
// header where we replace the entire tuple with fresh, distinct symbols.
// No reliance on source variable names, block numbers or a sampled list size.
class Path {
    const Function& fn;
    BlockId block=0;
    std::size_t pc=0;
    std::map<Reg,Reg> ids;
    std::set<BlockId> seen{0};
    const Block& here() const {return fn.blocks.at(block);}
    Reg id(Reg key) const {
        auto it=ids.find(key);
        require(it!=ids.end());
        return it->second;
    }
    void edge(unsigned side,bool back=false) {
        const auto& e=here().exit.edges.at(side);
        require(pc==here().instructions.size());
        require(seen.insert(e.target).second!=back);
        std::map<Reg,Reg> next;
        for (const auto& p:fn.parameters) next.emplace(p.id,p.id);
        const auto& params=fn.blocks.at(e.target).parameters;
        for (unsigned i=0;i<params.size();++i) next.emplace(params[i].id,id(e.arguments[i]));
        ids=std::move(next);
        block=e.target;
        pc=0;
    }
    void advance() {
        while (pc==here().instructions.size() && here().exit.kind==ExitKind::Jump) edge(0);
    }
    void tuple(const std::vector<Reg>& values) const {
        const auto& params=here().parameters;
        require(params.size()==values.size());
        for (unsigned i=0;i<params.size();++i) require(id(params[i].id)==values[i]);
    }
public:
    explicit Path(const Function& f):fn(f) {
        for (const auto& p:f.parameters) ids.emplace(p.id,p.id);
    }
    void require(bool ok) const {
        if (!ok) throw Diagnostic("E_PROOF_UNKNOWN","not proved: list induction in "+fn.name+
            " at block "+std::to_string(block)+", instruction "+std::to_string(pc),fn.span);
    }
    Reg op(Op kind,std::vector<Reg> args={},std::optional<unsigned> index={},
           std::optional<unsigned> tag={},const std::string& callee={}) {
        advance();
        require(pc<here().instructions.size());
        const auto& inst=here().instructions[pc++];
        require(inst.op==kind && inst.index==index && inst.variant==tag && inst.callee==callee &&
                inst.literal.has_value()==(kind==Op::Constant || (kind==Op::Index && args.size()==1)) && args.size()==inst.operands.size());
        for (unsigned i=0;i<args.size();++i) require(id(inst.operands[i])==args[i]);
        if (kind==Op::Index && inst.literal) require(inst.literal->bits.isZero());
        auto reg=inst.result.id;
        require(ids.emplace(reg,reg).second);
        return reg;
    }
    Reg constant(std::uint64_t value,bool bytes=false) {
        auto reg=op(Op::Constant);
        const auto& v=*here().instructions[pc-1].literal;
        require(bytes?v.type.kind==TypeKind::Bytes && !v.data.size():
                (v.type.is_integer() || v.type.kind==TypeKind::Bool) && v.bits==value);
        return reg;
    }
    Reg call(const Function& callee,std::vector<Reg> args) {
        return op(Op::Call,std::move(args),{},{},callee.name);
    }
    Reg payload(Reg value,unsigned tag) {return op(Op::VariantProject,{value},0,tag);}
    Reg wrap(unsigned tag,std::vector<Reg> args={}) {return op(Op::MakeVariant,std::move(args),tag);}
    void finish(Reg result) {
        advance();
        require(pc==here().instructions.size() && here().exit.kind==ExitKind::Return &&
                id(*here().exit.value)==result);
    }
    void branch(Reg predicate,bool truth) {
        advance();
        require(pc==here().instructions.size() && here().exit.kind==ExitKind::Branch &&
                id(*here().exit.value)==predicate);
        edge(truth?0:1);
    }
    void error(unsigned tag) {finish(wrap(1,{wrap(tag)}));}
    void incomplete() {finish(wrap(0,{wrap(0)}));}
    void reject(Reg predicate,std::optional<unsigned> tag) {
        auto failure=*this;
        failure.branch(predicate,true);
        if (tag) failure.error(*tag);
        else failure.incomplete();
        branch(predicate,false);
    }
    // Both arms of a short-circuit OR. The second comparison only runs
    // when the first is false.
    void either(Reg first,auto second,unsigned tag) {
        auto yes=*this;
        yes.branch(first,true);
        yes.branch(yes.constant(1),true);
        yes.error(tag);
        branch(first,false);
        reject(second(),tag);
    }
    std::pair<BlockId,std::vector<Reg>> begin(std::vector<Reg> initial) {
        require(here().exit.kind==ExitKind::Jump);
        edge(0);
        tuple(initial);
        std::vector<Reg> fresh;
        for (const auto& p:here().parameters) {
            ids[p.id]=p.id;
            fresh.push_back(p.id);
        }
        return {block,fresh};
    }
    void repeat(BlockId header,std::vector<Reg> expected) {
        require(here().exit.kind==ExitKind::Jump && here().exit.edges[0].target==header);
        edge(0,true);
        tuple(expected);
    }
    // Check dispatch on each possible child outcome. The result tags are
    // Ok/Err and None/Some. Only a successful pair continues the fold.
    std::pair<Reg,Reg> scan(const Function& child,Reg data,Reg pos,Reg remaining,bool bounded) {
        auto result=call(child,{data,pos,remaining});
        auto outcome=[&](Path& path,int mode) -> std::optional<Reg> {
            // mode -2 = Ok(Some), -1 = Ok(None), otherwise the error tag.
            std::map<Reg,unsigned> tags{{result,unsigned(mode>=0)}};
            for (;;) {
                path.advance();
                path.require(path.pc<path.here().instructions.size());
                const auto& inst=path.here().instructions[path.pc];
                if (inst.op!=Op::IsVariant && inst.op!=Op::VariantProject) break;
                path.require(inst.index && inst.operands.size()==1);
                const auto arg=path.id(inst.operands.front());
                auto active=tags.find(arg);
                path.require(active!=tags.end());
                if (inst.op==Op::IsVariant) {
                    auto tag=*inst.index;
                    path.branch(path.op(Op::IsVariant,{arg},tag),tag==active->second);
                } else {
                    auto value=path.payload(arg,active->second);
                    if (arg==result) tags.emplace(value,mode<0?unsigned(mode==-2):unsigned(mode));
                    else if ((mode==-2 && active->second==1) || (mode==3 && active->second==3)) return value;
                    else path.require(false);
                }
            }
            return {};
        };
        for (int mode:{-1,0,1,2,3,4}) {
            auto path=*this;
            auto field=outcome(path,mode);
            if (mode==3) {
                require(field.has_value());
                path.finish(path.wrap(1,{path.wrap(3,{*field})}));
                continue;
            }
            require(!field);
            if (mode==-1 && !bounded) path.incomplete();
            else path.error(mode==-1 || (bounded && mode==2)?4:unsigned(mode));
        }
        auto value=outcome(*this,-2);
        require(value.has_value());
        return {op(Op::Project,{*value},0),op(Op::Project,{*value},1)};
    }
    Reg extract(Reg value) {
        auto ok=op(Op::IsVariant,{value},1);
        auto failure=*this;
        failure.branch(ok,false);
        failure.branch(failure.op(Op::IsVariant,{value},0),true);
        failure.incomplete();
        branch(ok,true);
        return payload(value,1);
    }
    void check_room(Reg data,Reg pos,Reg size,Reg remaining) {
        reject(op(Op::Greater,{size,remaining}),2);
        reject(op(Op::Greater,{size,op(Op::BitNot,{pos})}),2);
        auto available=op(Op::Sub,{op(Op::ByteLength,{data}),pos});
        reject(op(Op::Greater,{size,available}),{});
    }
    Reg slice(Reg data,Reg pos,Reg size,Reg remaining) {
        check_room(data,pos,size,remaining);
        auto end=op(Op::Add,{pos,size});
        return op(Op::Slice,{data,pos,end},3);
    }
    void absent_if(Reg test) {
        auto fail=*this;
        fail.branch(test,true);
        fail.finish(fail.wrap(0));
        branch(test,false);
    }
    Reg encode(const Function& child,Reg value) {
        auto result=call(child,{value});
        auto ok=op(Op::IsVariant,{result},1);
        auto failure=*this;
        failure.branch(ok,false);
        failure.finish(failure.wrap(0));
        branch(ok,true);
        return payload(result,1);
    }
};

inline void reader(const Function& fn,const Function& item,const Function* prefix,
                   std::optional<unsigned> marker={}) {
    Path p(fn);
    auto signature=[&](const Function& f,unsigned arity) {
        p.require(f.parameters.size()==arity && f.result.is_result());
        p.require(f.parameters[0].type.kind==TypeKind::Bytes);
        for (unsigned i=1;i<arity;++i) p.require(f.parameters[i].type==Type::natural(64));
        p.require(f.result.type_arguments[1].fields==std::vector<std::string>{
            "InvalidStart","BadMagic","TooLarge","InvalidUtf8","InvalidSize"});
    };
    signature(fn,4);
    signature(item,3);
    if (prefix) signature(*prefix,3);
    auto data=fn.parameters[0].id,start=fn.parameters[1].id,size=fn.parameters[2].id,budget=fn.parameters[3].id;
    p.reject(p.op(Op::Greater,{start,p.op(Op::ByteLength,{data})}),0);
    p.either(p.op(Op::Greater,{size,budget}),[&]{
        return p.op(Op::Greater,{size,p.op(Op::BitNot,{start})});
    },2);
    auto available=[&](Reg cursor){return p.op(Op::Sub,{p.op(Op::ByteLength,{data}),cursor});};
    p.reject(p.op(Op::Greater,{size,available(start)}),{});
    Reg cursor=start;
    auto remaining=[&]{return p.op(Op::Sub,{size,p.op(Op::Sub,{cursor,start})});};
    // The marker is tested at an item boundary, never inside a token,
    // a length extension, or a child value. Preserve all prefix fields
    // and both window bounds across the backedge.
    if (marker) {
        auto space=[&](Reg width) {p.reject(p.op(Op::Greater,{width,remaining()}),2);};
        space(p.constant(1));
        auto packed=p.extract(p.op(Op::GetIndex,{data,cursor}));
        cursor=p.op(Op::Add,{cursor,p.constant(1)});
        auto nibble=[&](unsigned shift) {
            auto shifted=p.op(Op::Shr,{packed,p.constant(shift)});
            auto masked=p.op(Op::BitAnd,{shifted,p.constant(15)});
            auto converted=p.op(Op::TryConvert,{masked});
            return p.extract(p.op(Op::Call,{converted},{},{},
                "<method:Result[$0, $1].ok>::[UInt[4], ConversionError]"));
        };
        auto high=nibble(4);
        auto low=nibble(0);
        space(p.constant(1));
        auto code=p.extract(p.op(Op::ReadBE,{data,cursor}));
        cursor=p.op(Op::Add,{cursor,p.constant(1)});
        auto length=p.op(Op::ConvertExact,{low});
        auto token=p.slice(data,cursor,length,remaining());
        cursor=p.op(Op::Add,{cursor,length});
        auto rest=remaining();
        p.check_room(data,cursor,rest,remaining());
        auto end=p.op(Op::Add,{cursor,rest});
        auto [loop,v]=p.begin({start,size,cursor,high,low,code,token,end,p.op(Op::List)});
        cursor=v[2];
        end=v[7];
        auto more=p.op(Op::Less,{cursor,end});
        auto finish=[&](Path path,Reg pos) {
            auto left=[&]{return path.op(Op::Sub,{v[1],path.op(Op::Sub,{pos,v[0]})});};
            auto count=left();
            auto body=path.slice(data,pos,count,left());
            auto stop=path.op(Op::Add,{pos,count});
            auto message=path.op(Op::Product,{v[3],v[4],v[5],v[6],v[8],body});
            auto pair=path.op(Op::Tuple,{message,stop});
            path.finish(path.wrap(0,{path.wrap(1,{pair})}));
        };
        auto done=p;
        done.branch(more,false);
        finish(done,cursor);
        p.branch(more,true);
        auto byte=p.op(Op::Index,{data,cursor});
        auto marked=p.op(Op::Equal,{byte,p.constant(*marker)});
        auto suffix=p;
        suffix.branch(marked,true);
        auto first=suffix.op(Op::Add,{cursor,suffix.constant(1)});
        suffix.reject(suffix.op(Op::Equal,{first,end}),4);
        finish(suffix,first);
        p.branch(marked,false);
        auto [row,next]=p.scan(item,data,cursor,p.op(Op::Sub,{end,cursor}),true);
        p.either(p.op(Op::LessEqual,{next,cursor}),[&]{return p.op(Op::Greater,{next,end});},4);
        v[2]=next;
        v[8]=p.op(Op::ListAppend,{v[8],row});
        p.repeat(loop,v);
        return;
    }
    std::optional<Reg> head;
    if (prefix) {
        auto [value,next]=p.scan(*prefix,data,cursor,remaining(),false);
        head=value;
        cursor=next;
    }
    // Complete window and verified fixed prefix imply cursor <= start+size.
    auto bytes=remaining();
    p.reject(p.op(Op::Greater,{bytes,remaining()}),2);
    p.reject(p.op(Op::Greater,{bytes,p.op(Op::BitNot,{cursor})}),2);
    p.reject(p.op(Op::Greater,{bytes,available(cursor)}),{});
    auto end=p.op(Op::Add,{cursor,bytes});
    auto state=[&](Reg pos,Reg stop,Reg rows) {
        return head?std::vector<Reg>{pos,*head,stop,rows}:std::vector<Reg>{pos,stop,rows};
    };
    auto [loop,vars]=p.begin(state(cursor,end,p.op(Op::List)));
    cursor=vars.front();
    if (head) head=vars[1];
    end=vars[vars.size()-2];
    auto rows=vars.back();
    auto more=p.op(Op::Less,{cursor,end});
    auto done=p;
    done.branch(more,false);
    auto value=done.op(Op::Product,head?std::vector<Reg>{*head,rows}:std::vector<Reg>{rows});
    auto pair=done.op(Op::Tuple,{value,cursor});
    done.finish(done.wrap(0,{done.wrap(1,{pair})}));
    // One step must use the exact suffix, append the returned record
    // and decrease end-cursor strictly, or return an error.
    p.branch(more,true);
    auto [row,next]=p.scan(item,data,cursor,p.op(Op::Sub,{end,cursor}),true);
    p.either(p.op(Op::LessEqual,{next,cursor}),[&]{return p.op(Op::Greater,{next,end});},4);
    p.repeat(loop,state(next,end,p.op(Op::ListAppend,{rows,row})));
}

inline void writer(const Function& fn,const Function& item,const Function* prefix,
                   std::optional<unsigned> marker={}) {
    Path p(fn);
    p.require(fn.parameters.size()==1 && fn.result==Type::option(Type::bytes()));
    auto record=fn.parameters[0].id;
    if (marker) {
        auto length=p.op(Op::ConvertExact,{p.op(Op::Project,{record},1)});
        auto token=p.op(Op::Project,{record},3);
        auto size=p.op(Op::ByteLength,{token});
        p.absent_if(p.op(Op::NotEqual,{size,length}));
    }
    auto chunks=p.op(Op::List);
    auto rows=p.op(Op::Project,{record},marker?4:prefix?1:0);
    auto length=p.op(Op::ListLength,{rows});
    auto [loop,vars]=p.begin({chunks,rows,length,p.constant(0)});
    chunks=vars[0];
    rows=vars[1];
    length=vars[2];
    auto i=vars[3];
    auto more=p.op(Op::Less,{i,length});
    auto done=p;
    done.branch(more,false);
    if (marker) {
        auto payload=done.op(Op::Project,{record},5);
        auto size=done.op(Op::ByteLength,{payload});
        auto empty=done.op(Op::Equal,{size,done.constant(0)});
        auto nonempty=done.op(Op::Not,{empty});
        for (bool present:{false,true}) {
            auto path=done;
            path.branch(nonempty,present);
            auto parts=chunks;
            if (present) {
                auto tag=path.op(Op::WriteBE,{path.constant(*marker)});
                parts=path.op(Op::ListAppend,{chunks,tag});
            }
            auto body=path.op(Op::JoinList,{path.constant(0,true),parts});
            auto sep=path.constant(0,true);
            auto nibble=[&](unsigned index,unsigned shift) {
                auto value=path.op(Op::ConvertExact,{path.op(Op::Project,{record},index)});
                return path.op(Op::Shl,{value,path.constant(shift)});
            };
            auto high=nibble(0,4);
            auto low=nibble(1,0);
            auto packed=path.op(Op::WriteBE,{path.op(Op::BitOr,{high,low})});
            auto code=path.op(Op::WriteBE,{path.op(Op::Project,{record},2)});
            auto token=path.op(Op::Project,{record},3);
            auto tail=path.op(Op::Project,{record},5);
            auto all=path.op(Op::List,{packed,code,token,body,tail});
            path.finish(path.wrap(1,{path.op(Op::JoinList,{sep,all})}));
        }
    } else {
        auto body=done.op(Op::JoinList,{done.constant(0,true),chunks});
        auto sep=done.constant(0,true);
        std::vector<Reg> pieces;
        if (prefix) pieces.push_back(done.encode(*prefix,done.op(Op::Project,{record},0)));
        pieces.push_back(body);
        auto bytes=done.op(Op::JoinList,{sep,done.op(Op::List,pieces)});
        done.finish(done.wrap(1,{bytes}));
    }
    // i starts at zero. The guard makes indexing and i+1 safe; the
    // invariant is exactly the first i encoded items, in input order.
    p.branch(more,true);
    auto row=p.op(Op::Index,{rows,i});
    auto next=p.op(Op::Add,{i,p.constant(1)});
    auto chunk=p.encode(item,row);
    auto size=p.op(Op::ByteLength,{chunk});
    auto empty=p.op(Op::Equal,{size,p.constant(0)});
    if (marker) {
        auto failure=p;
        failure.branch(empty,true);
        failure.branch(failure.constant(1),true);
        failure.finish(failure.wrap(0));
        p.branch(empty,false);
        auto first=p.op(Op::Index,{chunk});
        p.absent_if(p.op(Op::Equal,{first,p.constant(*marker)}));
    } else p.absent_if(empty);
    p.repeat(loop,{p.op(Op::ListAppend,{chunks,chunk}),rows,length,next});
}

// Limit composition to local, independently proved codecs. A tagged child
// has a nonzero fixed prefix and consumes exactly its declared payload.
inline std::optional<HeaderProof> prepare(hir::Program& program,const hir::StructureDefinition& d,
                                         const std::string& name,frontend::Limits limits) {
    auto& layout=*d.header_layout;
    if (layout.signature || d.fields.empty() || d.fields.size()>2) return {};
    auto& tail=d.fields.back();
    auto& last=layout.fields.back();
    if (!last.rest || !tail.type.is_list() || last.until || last.when || last.count || last.length) return {};
    const auto type=tail.type.sequence_element();
    if (type.kind!=TypeKind::Named || !type.type_arguments.empty() || type.nominal.find('.')!=std::string::npos) return {};
    auto key=program.namespaces?program.namespaces->lookup(type.nominal,tail.span):type.nominal;
    auto child=std::find_if(program.structures.begin(),program.structures.end(),[&](const auto& t){return t.name==key;});
    if (child==program.structures.end() || !child->header_layout || child->fields.size()!=2 ||
        child->fields.front().type.kind!=TypeKind::Unsigned || !child->header_layout->fields.back().length.bits)
        return {};
    std::optional<SwitchRecord> prefix;
    std::string head;
    if (d.fields.size()==2) {
        const auto& field=d.fields.front();
        auto& opt=layout.fields.front();
        if (field.type.kind!=TypeKind::Named || opt.length || opt.when || opt.count ||
            field.type.nominal.find('.')!=std::string::npos) return {};
        prefix=switch_record(program,field,0,"");
        if (!prefix || !prefix->width || prefix->stops.empty() || prefix->stops.back()!=prefix->width) return {};
        head=field.type.nominal;
    }
    auto proof=prepare_switch(program,*child,type.nominal,limits);
    if (!proof || !proof->positioned || !proof->raw_input || proof->nested_switch || !proof->bytes) return {};
    for (auto& item:proof->obligations)
        if (item.origin.path.empty()) item.label=type.nominal+" "+item.label;
    auto width=prefix?prefix->width:0;
    proof->fold=RecordFold{name,type.nominal,head};
    proof->site=d.span;
    proof->bytes=width;
    proof->widths={width};
    proof->switched=false;
    auto root=[&](std::string label,std::string params,std::string body) {
        auto id="<prove:"+d.name+":fold:"+std::to_string(proof->obligations.size())+">";
        emit_header_root(program,d.span,limits,id,params,"Bytes",body);
        proof->obligations.push_back({id,std::move(label),{"",d.span}});
    };
    // Discharge the base case and outer window errors through the ordinary
    // symbolic executor as well as checking the loop's structural rule.
    const std::string inputs="data: Bytes, start: UInt[64], size: UInt[64], budget: UInt[64]";
    auto outer=[&](std::string label,const std::string& pre,const std::string& expected) {
        root(label,inputs,pre+"    ensures scan_"+name+"(result, start, size, budget) == "+expected+
             "\n    return data\n");
    };
    auto large="Err("+name+"ReadError.TooLarge)";
    outer("invalid start","    requires start > data.byte_length()\n","Err("+name+"ReadError.InvalidStart)");
    std::string pre="    requires start <= data.byte_length()\n";
    outer("window budget",pre+"    requires size > budget\n",large);
    pre+="    requires size <= budget\n";
    outer("window overflow",pre+"    requires size > ~start\n",large);
    pre+="    requires size <= ~start\n";
    outer("incomplete window",pre+"    requires size > data.byte_length() - start\n","Ok(None)");
    pre+="    requires size <= data.byte_length() - start\n";
    auto bytes=std::to_string(width);
    auto fields=prefix?prefix->decoded+", ":"";
    outer("empty list",pre+"    requires size == "+bytes+"\n",
          "Ok(Some(("+name+"("+fields+"[]), start + "+bytes+")))");
    if (prefix) {
        root("wire layout",prefix->params,"    ensures result.byte_length() == "+bytes+"\n"+prefix->checks+
             "    return encode_"+head+"("+prefix->value+").value_or(b\"\")\n");
        std::string params="data: Bytes, start: UInt[64], size: UInt[64]";
        std::string valid="    requires start <= data.byte_length()\n    requires size <= data.byte_length() - start\n";
        auto scan="    ensures scan_"+head+"(result, start, size) == ";
        for (auto stop:prefix->stops) {
            auto end=std::to_string(stop);
            outer("short message prefix "+end,pre+"    requires size < "+end+"\n",large);
            pre+="    requires size >= "+end+"\n";
            root("short prefix "+end,params,valid+"    requires size < "+end+"\n"+
                 scan+"Err("+head+"ReadError.TooLarge)\n    return data\n");
            valid+="    requires size >= "+end+"\n";
        }
        root("header fields",params,valid+scan+"Ok(Some(("+prefix->decoded+", start + "+bytes+")))\n    return data\n");
    }
    return proof;
}
// A packed byte, code and sized token precede a delimiter-terminated list.
// The delimiter's high nibble must be reserved by the child. Thus a valid
// first tag can never be mistaken for the marker, even with no payload.
inline std::optional<HeaderProof> prepare_marker(hir::Program& program,const hir::StructureDefinition& d,
                                                const std::string& name,frontend::Limits limits,auto prove_child) {
    const auto& f=d.fields;
    const auto& o=d.header_layout->fields;
    if (d.header_layout->signature || f.size()!=6 || !o[4].until || !o[5].rest ||
        f[0].type!=Type::natural(4) || f[1].type!=Type::natural(4) || f[2].type!=Type::natural(8) ||
        f[3].type.kind!=TypeKind::Bytes || !f[4].type.is_list() || f[5].type.kind!=TypeKind::Bytes) return {};
    for (unsigned i=0;i<6;++i) {
        const auto& field=o[i];
        if (field.little || field.extended || field.when || field.count || field.uleb128 || field.prefix_int ||
            field.frame_length || field.body_length || !field.discriminator.empty() ||
            (i!=3 && field.length) || (i!=4 && field.until) || (i!=5 && field.rest)) return {};
    }
    const auto& length=o[3].length;
    if (length.source!=f[1].name || length.bits || length.scale!=1 || length.offset || !length.other.empty())
        throw HeaderOrigin{name+"."+f[3].name,f[3].span}.unknown(
            "token length proof requires @length("+f[1].name+")",
            {{"expected length field",f[1].span}});
    auto type=f[4].type.sequence_element();
    if (type.kind!=TypeKind::Named || !type.type_arguments.empty() || type.nominal.find('.')!=std::string::npos) return {};
    auto key=program.namespaces?program.namespaces->lookup(type.nominal,f[4].span):type.nominal;
    auto child=std::find_if(program.structures.begin(),program.structures.end(),[&](const auto& t){return t.name==key;});
    if (child==program.structures.end() || !child->header_layout || child->fields.size()!=3) return {};
    const auto& parts=child->header_layout->fields;
    const auto marker=*o[4].until;
    if (!parts[0].extended || !parts[1].extended || parts[0].extended->bits!=4 ||
        parts[1].extended->bits!=4) return {};
    if ((marker>>4)<=parts[0].extended->tag+1)
        throw HeaderOrigin{name+"."+f[4].name,f[4].span}.unknown(
            "@until proof requires a reserved high nibble in the first extension tag",
            {{"first extension tag of "+type.nominal,child->fields[0].span}});
    auto proof=prove_child(key,type.nominal);
    if (!proof || !proof->positioned || !proof->raw_input || proof->extensions!=2 || proof->payloads!=1)
        throw Diagnostic("E_PROOF_UNKNOWN","not proved: missing positioned extension contract",d.span);
    for (auto& item:proof->obligations)
        if (item.origin.path.empty()) item.label=type.nominal+" "+item.label;
    proof->fold=RecordFold{name,type.nominal,"",marker};
    proof->site=d.span;
    proof->bytes=2;
    proof->widths={2};
    auto root=[&](std::string label,const std::string& params,const std::string& body,const hir::FieldDefinition* field=nullptr) {
        auto id="<prove:"+d.name+":marker:"+std::to_string(proof->obligations.size())+">";
        emit_header_root(program,d.span,limits,id,params,"Bytes",body);
        auto origin=field?HeaderOrigin{name+"."+field->name,field->span}:HeaderOrigin{"",d.span};
        proof->obligations.push_back({id,std::move(label),std::move(origin)});
    };
    const std::string params="high: UInt[4], low: UInt[4], code: UInt[8], token: Bytes, body: Bytes";
    auto value=name+"(high, low, code, token, [], body)";
    auto encode="encode_"+name+"("+value+")";
    root("token mismatch",params,"    requires token.byte_length() != (low as UInt[64])\n"
         "    ensures "+encode+" == None\n    return token\n",&f[3]);
    const auto tag=std::to_string(marker);
    for (bool body:{false,true}) {
        auto size=std::string(body?"3 + token.byte_length() + body.byte_length()":"2 + token.byte_length()");
        root(body?"payload without options":"empty list",params,
             "    requires token.byte_length() == (low as UInt[64])\n"
             "    requires body.byte_length() "+std::string(body?">":"==")+" 0\n"+
             (body?"    requires body.byte_length() <= 9223372036854775806 - 3 - token.byte_length()\n":"")+
             "    ensures result.byte_length() == "+size+"\n"
             "    ensures (result[0] >> 4) == (high as UInt[8])\n"
             "    ensures (result[0] & 15) == (low as UInt[8])\n"
             "    ensures result[1] == code\n"
             "    ensures result[2:2 + token.byte_length()] == token\n"+
             (body?"    ensures result[2 + token.byte_length()] == "+tag+"\n"
                   "    ensures result[3 + token.byte_length():] == body\n":"")+
             "    ensures scan_"+name+"(result, 0, result.byte_length()) == Ok(Some(("+value+", result.byte_length())))\n"
             "    return "+encode+".value_or(b\"\")\n");
    }
    // Validate the loop base with a symbolic window, including both
    // possible exits before any item has been consumed.
    auto req=[](const std::string& test){return "    requires "+test+"\n";};
    auto scan=[&](std::string label,const std::string& pre,const std::string& expected,
                  const hir::FieldDefinition* field=nullptr) {
        root(label,"data: Bytes, start: UInt[64], size: UInt[64], budget: UInt[64]",pre+
             "    ensures scan_"+name+"(result, start, size, budget) == "+expected+"\n    return data\n",field);
    };
    const auto large="Err("+name+"ReadError.TooLarge)";
    scan("invalid start",req("start > data.byte_length()"),"Err("+name+"ReadError.InvalidStart)");
    auto pre=req("start <= data.byte_length()");
    scan("window budget",pre+req("size > budget"),large);
    pre+=req("size <= budget");
    scan("window overflow",pre+req("size > ~start"),large);
    pre+=req("size <= ~start");
    scan("incomplete window",pre+req("size > data.byte_length() - start"),"Ok(None)");
    pre+=req("size <= data.byte_length() - start");
    scan("empty window",pre+req("size == 0"),large);
    scan("missing code",pre+req("size == 1"),large,&f[2]);
    pre+=req("size >= 2");
    const std::string n="2 + ((data[start] & 15) as UInt[64])";
    scan("short token",pre+req("size < "+n),large,&f[3]);
    auto packet=name+"((data[start] >> 4).try_as::[UInt[4]]().ok().value_or(0), "
                "(data[start] & 15).try_as::[UInt[4]]().ok().value_or(0), "
                "data.read_be_at::[UInt[8]](start + 1).value_or(0), data[start + 2:start + "+n+"], [], ";
    scan("no options",pre+req("size == "+n),"Ok(Some(("+packet+"b\"\"), start + size)))");
    pre+=req("size > "+n)+req("data[start + "+n+"] == "+tag);
    scan("dangling marker",pre+req("size == "+n+" + 1"),"Err("+name+"ReadError.InvalidSize)",&f[4]);
    scan("payload suffix",pre+req("size > "+n+" + 1"),
         "Ok(Some(("+packet+"data[start + "+n+" + 1:start + size]), start + size)))");
    return proof;
}
} // namespace lang::header_fold
