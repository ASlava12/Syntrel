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
                inst.literal.has_value()==(kind==Op::Constant) && args.size()==inst.operands.size());
        for (unsigned i=0;i<args.size();++i) require(id(inst.operands[i])==args[i]);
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

inline void reader(const Function& fn,const Function& item,const Function* prefix) {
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

inline void writer(const Function& fn,const Function& item,const Function* prefix) {
    Path p(fn);
    p.require(fn.parameters.size()==1 && fn.result==Type::option(Type::bytes()));
    auto record=fn.parameters[0].id;
    auto chunks=p.op(Op::List);
    auto rows=p.op(Op::Project,{record},prefix?1:0);
    auto length=p.op(Op::ListLength,{rows});
    auto [loop,vars]=p.begin({chunks,rows,length,p.constant(0)});
    chunks=vars[0];
    rows=vars[1];
    length=vars[2];
    auto i=vars[3];
    auto more=p.op(Op::Less,{i,length});
    auto done=p;
    done.branch(more,false);
    auto body=done.op(Op::JoinList,{done.constant(0,true),chunks});
    auto sep=done.constant(0,true);
    std::vector<Reg> pieces;
    if (prefix) pieces.push_back(done.encode(*prefix,done.op(Op::Project,{record},0)));
    pieces.push_back(body);
    auto bytes=done.op(Op::JoinList,{sep,done.op(Op::List,pieces)});
    done.finish(done.wrap(1,{bytes}));
    // i starts at zero. The guard makes indexing and i+1 safe; the
    // invariant is exactly the first i encoded items, in input order.
    p.branch(more,true);
    auto row=p.op(Op::Index,{rows,i});
    auto next=p.op(Op::Add,{i,p.constant(1)});
    auto chunk=p.encode(item,row);
    auto size=p.op(Op::ByteLength,{chunk});
    auto empty=p.op(Op::Equal,{size,p.constant(0)});
    auto failure=p;
    failure.branch(empty,true);
    failure.finish(failure.wrap(0));
    p.branch(empty,false);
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
    for (auto& pair:proof->obligations) pair.second=type.nominal+" "+pair.second;
    auto width=prefix?prefix->width:0;
    proof->fold=RecordFold{name,type.nominal,head};
    proof->site=d.span;
    proof->bytes=width;
    proof->widths={width};
    proof->switched=false;
    auto root=[&](std::string label,std::string params,std::string body) {
        auto id="<prove:"+d.name+":fold:"+std::to_string(proof->obligations.size())+">";
        emit_header_root(program,d.span,limits,id,params,"Bytes",body);
        proof->obligations.emplace_back(id,std::move(label));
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
} // namespace lang::header_fold
