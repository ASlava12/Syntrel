#pragma once
#include "lang/session.hpp"
#include <cstring>
#include <type_traits>

namespace lang::detail {
// These keys live only in one compiler process and are never decoded. Encode
// every field in schema order, including empty containers and optionals. A
// new aggregate member must break its structured binding at compile time.
class QueryKeyWriter {
    QueryKey result_;
    const Span* extent_{};
    std::size_t remaining_;
    bool failed_{};
    const QueryKey* expected_{};
    std::size_t backed_index_{};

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
        const auto& [left,right,constant,relation]=atom;
        fields(left,right,constant,relation);
    }
    void write(const Type& type) {
        const auto& [kind,bits,policy,elements,names,nominal,mutability,variants,args,range,invariants,extent,modes,effects]=type;
        fields(kind,bits,policy,elements,names,nominal,mutability,variants,args,range,invariants,extent,modes,effects);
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
    void write(const hir::Expr& expr) {
        const auto& [kind,args,name,literal,span,target,labels,sites,types,owners,mask,mode,params,param_sites,joins,steps]=expr;
        fields(kind,args,name,literal,span,target,labels,sites,types,owners,mask,mode,params,param_sites,joins,steps);
    }
    void write(const hir::BindingPattern& pattern) {
        const auto& [name,elements,site]=pattern;
        fields(name,elements,site);
    }
    void write(const hir::MatchPattern& pattern) {
        const auto& [kind,name,literal,children,labels,sites,rest,payload,site,gap]=pattern;
        fields(kind,name,literal,children,labels,sites,rest,payload,site,gap);
    }
    void write(const hir::TargetAccess& item) {
        const auto& [field,index,site]=item;
        fields(field,index,site);
    }
    void write(const hir::MatchCase& arm) {
        const auto& [pattern,guard,body,site]=arm;
        fields(pattern,guard,body,site);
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
        const auto& [name,site,constraints]=param;
        fields(name,site,constraints);
    }
    void write(const hir::ContractClause& clause) {
        const auto& [expr,site]=clause;
        fields(expr,site);
    }
    void write(const hir::LoadPolicy& policy) {
        const auto& [kind,ms]=policy;
        fields(kind,ms);
    }
    explicit QueryKeyWriter(std::size_t limit):remaining_(limit) {}
    void encode(const hir::Definition& def) {
        const auto& [name,params,result,body,site,generics,receiver,owners,target,pre,post,effects,effect_site,
                     entry,script,cell,domain,imported,extent,policy,derive,numbered,resource_close,defaults]=def;
        if (extent && !extent->file.empty() && extent->begin<=extent->end) extent_=&*extent;
        number(bool(extent_));
        if (extent_) write(extent_->file);
        fields(name,params,result,body,site,generics,receiver,owners,target,pre,post,effects,effect_site,
               entry,script,cell,domain,imported,extent,policy,derive,resource_close);
        number(defaults.size());
        for (const auto& [index,value]:defaults) fields(index,value);
        number(numbered.size());
        for (const auto& [index,binding]:numbered) fields(index,binding.first,binding.second);
    }
    void encode(const hir::Signature& sig,bool ignore_names) {
        const auto& [params,result,names,constructor,variant,owner,types,missing,constraints,receiver,owners,target,
                     pre,post,fallible,modes,effects,domain,resource_marker,immediate]=sig;
        fields(params,result);
        if (ignore_names) number(0);
        else write(names);
        fields(constructor,variant,owner,types,missing,constraints,receiver,owners,target,
               pre,post,fallible,modes,effects,domain,resource_marker,immediate);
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
