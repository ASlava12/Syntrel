#pragma once
#include "lang/session.hpp"
#include <array>
#include <cstring>
#include <type_traits>

namespace lang::detail {
// Temporary workspace for one compilation. Weak ownership keeps addresses
// recycled by later specializations from matching a destroyed argument list.
struct ArgumentEncodings {
    using Storage=std::weak_ptr<const std::vector<Type>>;
    std::size_t remaining;
    std::map<Storage,std::string,std::owner_less<Storage>> entries{};
};
// Keys are never decoded. Only digests bound to the compiler binary can
// survive the process in the optional check cache. Encode
// every field in schema order, including empty containers and optionals. A
// new aggregate member must break its structured binding at compile time.
class QueryKeyWriter {
    QueryKey result_;
    const Span* extent_{};
    std::size_t remaining_;
    bool failed_{};
    bool proof_{};
    const QueryKey* expected_{};
    std::size_t backed_index_{};
    ArgumentEncodings* encodings_{};

    void raw(const char* data,std::size_t size) {
        if (failed_ || size>remaining_) { failed_=true; return; }
        if (expected_) {
            const auto offset=expected_->bytes.size()-remaining_;
            if (std::memcmp(data,expected_->bytes.data()+offset,size)!=0) failed_=true;
        } else result_.bytes.append(data,size);
        remaining_-=size;
    }
    void number(std::uint64_t n) {
        while (n>=128) {
            const char byte=static_cast<char>((n&127)|128);
            raw(&byte,1);
            n>>=7;
        }
        const char byte=static_cast<char>(n);
        raw(&byte,1);
    }
    template<class... T> void fields(const T&... values) { (write(values),...); }
    template<class T> requires (std::is_integral_v<T> || std::is_enum_v<T>)
    void write(T value) { number(static_cast<std::uint64_t>(value)); }
    void write(const std::string& value) {
        number(value.size());
        raw(value.data(),value.size());
    }
    template<class T> void write(const std::vector<T>& values) {
        number(values.size());
        for (const T& v:values) {
            if (failed_) break;
            write(v);
        }
    }
    template<class T> void write(const std::optional<T>& value) {
        number(value.has_value());
        if (value) write(*value);
    }
    void write(const llvm::APInt& bits) {
        number(bits.getBitWidth());
        raw(reinterpret_cast<const char*>(bits.getRawData()),bits.getNumWords()*sizeof(std::uint64_t));
    }
    void write(const Span& site) {
        // Successful proofs contain no locations. The function file
        // itself is encoded separately to preserve intrinsic identity.
        if (proof_) return;
        const auto& [file,begin,end]=site;
        const bool local=extent_ && file==extent_->file && begin>=extent_->begin && end<=extent_->end && begin<=end;
        number(local);
        if (local) fields(begin-extent_->begin,end-extent_->begin);
        else fields(file,begin,end);
    }
    void write(const IntegerRange& range) {
        const auto& [low,high]=range;
        fields(low,high);
    }
    void write(const FieldInvariant& atom) {
        const auto& [left,right,constant,relation,left_measure,right_measure]=atom;
        fields(left,right,constant,relation,left_measure,right_measure);
    }
    // Back-references are local to one complete type. A cached encoding
    // of an argument list must be independent of preceding types and must
    // not alter the encoding of the following ones. Keep only completed
    // nodes, so even deeply nested types incur bounded lookups per node.
    std::array<const Type*,16> recent_{};
    std::size_t recorded_{};
    bool inside_type_{};
    void write(const Type& type) {
        if (failed_) return;
        const auto& [kind,bits,policy,elements,names,nominal,mutability,variants,args,range,invariants,extent,modes,effects]=type;
        const bool root=!inside_type_;
        if (!root && !args.empty()) {
            const auto count=std::min(recorded_,recent_.size());
            for (std::size_t distance=1;distance<=count;++distance) {
                const auto& prior=*recent_[(recorded_-distance)%recent_.size()];
                if (prior.nominal==nominal && prior==type) {
                    number(0);
                    number(distance);
                    return;
                }
            }
        }
        inside_type_=true;
        number(1+static_cast<unsigned>(kind));
        fields(bits,policy,elements,names,nominal,mutability,variants,args,range,invariants,extent,modes,effects);
        if (root) {
            inside_type_=false;
            recorded_=0;
        } else if (!args.empty()) recent_[recorded_++%recent_.size()]=&type;
    }
    void write(const std::vector<Type>& types) {
        // Consecutive equal fields in a large product need only one
        // structural encoding. Keep both total and individual run lengths.
        number(types.size());
        for (std::size_t i=0;i<types.size() && !failed_;) {
            auto end=i+1;
            while (end<types.size() && types[end]==types[i]) ++end;
            if (types.size()>1) number(end-i);
            write(types[i]);
            i=end;
        }
    }
    void write(const Value& value) {
        const auto& [type,bits,elements,data,storage]=value;
        number(bool(storage));
        // Preserve Shared identity, List equality and capacity accounting.
        if (storage) {
            if (failed_) return;
            if (expected_) {
                if (backed_index_>=expected_->backed.size() || expected_->backed[backed_index_++]!=value)
                    failed_=true;
            } else result_.backed.push_back(value);
        } else fields(type,bits,elements,data.bytes());
    }
    void write(const TaskJoins& joins) {
        const auto& [checked]=joins;
        fields(checked);
    }
    void write(const hir::BinaryStep& step) { fields(step.kind,step.span); }
    // Only the ordinal enters the key. Its first occurrence is followed
    // by the complete type list. Subsequent references are unambiguous
    // because lists are immutable for the duration of this traversal.
    std::map<const std::vector<Type>*,std::size_t> arguments_;
    void write(const hir::TypeArguments& args) {
        if (args.empty()) { number(0); return; }
        auto [it,first]=arguments_.emplace(&args.values(),arguments_.size()+1);
        number(it->second);
        if (!first || failed_) return;
        // Only the list itself is position-independent. Its ordinal belongs
        // to the current definition and must always be emitted separately.
        if (!encodings_) return write(args.values());
        auto storage=args.storage();
        auto& table=encodings_->entries;
        if (auto saved=table.find(storage);saved!=table.end())
            return raw(saved->second.data(),saved->second.size());
        const auto before=remaining_;
        write(args.values());
        if (failed_ || storage.use_count()<2) return;
        const auto size=before-remaining_;
        constexpr auto node=sizeof(std::pair<const ArgumentEncodings::Storage,std::string>)+4*sizeof(void*);
        if (encodings_->remaining<node || size>=encodings_->remaining-node) return;
        const auto& bytes=expected_?expected_->bytes:result_.bytes;
        const auto end=bytes.size()-(expected_?remaining_:0);
        auto copy=bytes.substr(end-size,size);
        if (copy.capacity()>=encodings_->remaining-node) return;
        encodings_->remaining-=node+copy.capacity()+1;
        table.emplace(std::move(storage),std::move(copy));
    }
    void write(const hir::LambdaParameter& param) {
        const auto& [name,site,annotation]=param;
        fields(name,site,annotation);
    }
    void write(const hir::Expr& expr) {
        const auto& [kind,args,name,literal,span,target,labels,sites,types,owners,mask,mode,params,joins,steps,callee_begin,module_member_begin,argument_mode_begin]=expr;
        fields(kind,args,name,literal,span,target,labels,sites,types,owners,mask,mode,params,joins,steps);
        // Keep identifiers relative to the call so relocating the entire
        // definition remains a hit. Mark absent tokens separately.
        number((callee_begin!=UINT64_MAX?1:0) | (module_member_begin!=UINT64_MAX?2:0) |
               (argument_mode_begin!=UINT64_MAX?4:0));
        if (argument_mode_begin!=UINT64_MAX) number(span.begin-argument_mode_begin);
        if (callee_begin!=UINT64_MAX) number(callee_begin-span.begin);
        if (module_member_begin!=UINT64_MAX) number(module_member_begin-span.begin);
    }
    void write(const hir::BindingPattern& pattern) {
        const auto& [name,elements,site,constructor,labels,sites,rest]=pattern;
        fields(name,elements,site,constructor,labels,sites,rest);
    }
    void write(const hir::MatchPattern& pattern) {
        const auto& [kind,name,literal,children,labels,sites,rest,payload,site,gap,rest_span]=pattern;
        fields(kind,name,literal,children,labels,sites,rest,payload,site,gap,rest_span);
    }
    void write(const hir::TargetAccess& item) {
        const auto& [field,index,site]=item;
        fields(field,index,site);
    }
    void write(const hir::MatchCase& arm) {
        const auto& [pattern,guard,body,site,loop_fallback]=arm;
        fields(pattern,guard,body,site,loop_fallback);
    }
    void write(const hir::Stmt& stmt) {
        const auto& [kind,name,annotation,exprs,body,alternate,site,pattern,path,mode,cases,message,assignment]=stmt;
        fields(kind,name,annotation,exprs,body,alternate,site,pattern,path,mode,cases,message,assignment);
    }
    void write(const hir::Parameter& param) {
        const auto& [name,type,site,mode]=param;
        fields(name,type,site,mode);
    }
    void write(const hir::InterfaceRef& ref) {
        const auto& [name,site,args]=ref;
        fields(name,site,args);
    }
    void write(const hir::GenericParameter& param) {
        const auto& [name,site,constraints,length]=param;
        fields(name,site,constraints,length);
    }
    void write(const hir::ContractClause& clause) {
        const auto& [expr,site]=clause;
        fields(expr,site);
    }
    void write(const hir::LoadPolicy& policy) {
        const auto& [kind,ms]=policy;
        fields(kind,ms);
    }
    // A proof key describes verified MIR, including the contracts
    // lowered into blocks. Keep the file identity of iteration intrinsics.
    void write(const Binding& binding) {
        const auto& [id,type]=binding;
        fields(id,type);
    }
    std::vector<const Instruction*>* order_sites_{};
    void write(const Instruction& instruction) {
        const auto& [result,op,args,literal,callee,site,index,variant,message,transfers,tasks,joins,sites,multiple]=instruction;
        // The proof session compares direction separately for each root.
        // Read/write identity and the position in the MIR remain exact.
        auto operation=op;
        if (order_sites_ && (op==Op::ReadBE || op==Op::ReadLE || op==Op::WriteBE || op==Op::WriteLE)) {
            order_sites_->push_back(&instruction);
            if (op==Op::ReadLE) operation=Op::ReadBE;
            if (op==Op::WriteLE) operation=Op::WriteBE;
        }
        fields(result,operation,args,literal,callee,site,index,variant,message,transfers,tasks,joins,sites,multiple);
    }
    void write(const Edge& edge) {
        const auto& [target,args]=edge;
        fields(target,args);
    }
    void write(const Block& block) {
        const auto& [parameters,instructions,exit,releases]=block;
        const auto& [kind,value,edges,span]=exit;
        fields(parameters,instructions,kind,value,edges,span,releases.size());
        for (const auto& [pc,reg]:releases) fields(pc,reg);
    }
    void write(const ContractEffectCall& call) {
        const auto& [name,site]=call;
        fields(name,site);
    }
    void write(const EffectRequirement& requirement) {
        const auto& [name,upper,site,infer]=requirement;
        fields(name,upper,site,infer);
    }
    void encode(const Function& fn,std::vector<const Instruction*>* orders) {
        order_sites_=orders;
        const auto& [name,params,result,blocks,span,borrow,take,inout,share,upper,site,effects,
                     contracts,refs,captures,entry,script,imported]=fn;
        proof_=true;
        fields(name,params,result,blocks,span.file,span,borrow,take,inout,share,upper,site,effects,
               contracts,refs,captures,entry,script,imported);
    }
    explicit QueryKeyWriter(std::size_t limit):remaining_(limit) {}
    void encode(const hir::Definition& def,ArgumentEncodings* encodings) {
        encodings_=encodings;
        const auto& [name,params,result,body,site,generics,receiver,owners,target,pre,post,effects,effect_site,
                     entry,script,cell,domain,imported,extent,policy,derive,numbered,resource_close,defaults,explicitly_public,aliases,infer_header_limits,length_values]=def;
        if (extent && !extent->file.empty() && extent->begin<=extent->end) extent_=&*extent;
        number(bool(extent_));
        if (extent_) write(extent_->file);
        fields(name,params,result,body,site,generics,receiver,owners,target,pre,post,effects,effect_site,
               entry,script,cell,domain,imported,extent,policy,derive,resource_close,explicitly_public,infer_header_limits);
        number(length_values.size());
        for (const auto& [key,length]:length_values) fields(key,length);
        number(aliases.size());
        for (const auto& alias:aliases)
            fields(alias.name,alias.target,alias.spelling,alias.prefix,alias.span,alias.parameters);
        number(defaults.size());
        for (const auto& [index,value]:defaults) fields(index,value);
        number(numbered.size());
        for (const auto& [index,binding]:numbered) fields(index,binding.first,binding.second);
    }
    void encode(const hir::Signature& sig,bool ignore_names) {
        const auto& [params,result,names,constructor,variant,owner,types,missing,constraints,receiver,owners,target,
                     pre,post,fallible,modes,effects,domain,resource_marker,constant,field_reader,immediate,copy,lengths]=sig;
        fields(params,result);
        if (ignore_names) number(0);
        else write(names);
        fields(constructor,variant,owner,types,missing,constraints,receiver,owners,target,
               pre,post,fallible,modes,effects,domain,resource_marker,constant,field_reader,immediate,copy.has_value(),lengths);
        if (copy) fields(copy->destination,copy->source);
    }
public:
    template<class... Args> static QueryKey pack(std::size_t budget,const Args&... args) {
        QueryKeyWriter writer(budget);
        writer.encode(args...);
        // Empty is reserved for an oversized key and is never retained.
        if (writer.failed_) return {};
        writer.result_.bytes.shrink_to_fit();
        return std::move(writer.result_);
    }
    template<class... Args> static bool matches(const QueryKey& key,const Args&... args) {
        QueryKeyWriter writer(key.bytes.size());
        writer.expected_=&key;
        writer.encode(args...);
        return !writer.failed_ && !writer.remaining_ && writer.backed_index_==key.backed.size();
    }
};
}
