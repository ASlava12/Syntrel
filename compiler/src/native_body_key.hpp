#pragma once
#include "iteration_site.hpp"
#include "lang/native.hpp"
#include "task_reads.hpp"
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/SHA256.h>
#include <type_traits>

namespace lang::detail {
// Session-local only. The caller checks NativeOptions before looking up a
// digest. Encode each field in schema order, prefixing variable lengths.
// Source spans and diagnostic messages live in the process projection.
class NativeBodyKey {
    llvm::SHA256 hash_;
    template<class T> requires (std::is_integral_v<T> || std::is_enum_v<T>)
    void put(T value) {
        const uint64_t word=static_cast<uint64_t>(value);
        hash_.update(llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(&word),sizeof(word)));
    }
    void put(const std::string& value) {
        put(value.size());
        hash_.update(llvm::StringRef(value));
    }
    void put(const llvm::APInt& bits) {
        put(bits.getBitWidth());
        for (unsigned i=0;i<bits.getNumWords();++i) put(bits.getRawData()[i]);
    }
    template<class T> void put(const std::optional<T>& value) {
        put(value.has_value());
        if (value) put(*value);
    }
    template<class T> void put(const std::vector<T>& values) {
        put(values.size());
        for (const T& v:values) put(v);
    }
    template<class... Ts> void fields(const Ts&... values) {(put(values),...);}
    void put(const IntegerRange& range) {
        const auto& [low,high]=range;
        fields(low,high);
    }
    void put(const FieldInvariant& atom) {
        const auto& [left,right,constant,relation,left_measure,right_measure]=atom;
        fields(left,right,constant,relation,left_measure,right_measure);
    }
    void put(const Type& type) {
        const auto& [kind,bits,policy,children,names,nominal,mutability,variants,args,
                     range,invariants,extent,modes,effects]=type;
        fields(kind,bits,policy,children,names,nominal,mutability,variants,args,
               range,invariants,extent,modes,effects);
    }
    void put(const Binding& binding) {
        const auto& [id,type]=binding;
        fields(id,type);
    }
    void put(const Edge& edge) {
        const auto& [target,args]=edge;
        fields(target,args);
    }
    const Span* literal_span_{};
    void put(const Value& value) {
        const auto& [type,bits,elements,data,storage]=value;
        if (type.heap_sequence()) {
            // Use the same bounded wire encoder as list_literal. Recursing
            // through a shared list DAG could expand it before the size check.
            put(type);
            auto bytes=pack_arguments(NativeEntry{"list.literal",*literal_span_,{type},type,value.resources().wire_bytes,8,{}},{value});
            put(bytes.size());
            hash_.update(llvm::ArrayRef<uint8_t>(bytes));
        } else fields(type,bits,elements,data.bytes());
    }
    void signature(const Function& f) {
        fields(f.name,iteration_core(f),f.parameters,f.result,f.capture_count,f.borrowed_parameters,
               f.take_parameters,f.inout_parameters,f.share_parameters);
    }
public:
    // Only compared when all body objects also match in order. Those
    // objects already identify the ABI, runtime flags and descriptors.
    template<class Locations>
    auto projection(const NativeEntry& entry,Locations& locations,const ExecutionLimits& limits) {
        auto position=[&](const Span& span) {
            const auto [line,column]=locations.at(span.file,span.begin);
            fields(span.file,span.begin,line,column);
        };
        fields(limits.steps,limits.call_depth,limits.bigint_bits,limits.bigint_live_bytes,
               limits.blob_bytes,limits.blob_live_bytes,limits.list_elements,limits.list_live_bytes,
               limits.list_work_bytes,limits.io_bytes,limits.file_io_bytes,limits.process_attempts,limits.output_timeout_ms,limits.wall_ms);
        fields(entry.name,entry.parameters,entry.result,entry.sites.size());
        position(entry.span);
        for (const auto& site:entry.sites) {
            position(site.span);
            fields(site.function,site.arithmetic,site.diagnostic,site.list_notes.size(),site.nonlocal_count);
            for (const auto& use:site.list_notes) {
                fields(use.label);
                position(use.span);
            }
        }
        return hash_.final();
    }
    template<class Definitions>
    auto digest(const Function& fn,const NativeEntry& abi,bool worker,const std::vector<bool>& reached,
                const Definitions& definitions) {
        fields(abi.bigint_runtime,abi.blob_runtime,abi.list_runtime,abi.io_runtime,abi.float_runtime,
               abi.files_runtime,abi.capture_runtime,abi.task_runtime,worker);
        signature(fn);
        put(fn.blocks.size());
        put(reached);
        for (std::size_t n=0;n<fn.blocks.size();++n) if (reached[n]) {
            const auto& [params,instructions,exit,releases]=fn.blocks[n];
            fields(params,instructions.size());
            for (const auto& [result,op,args,literal,callee,span,index,variant,message,moved,tasks,joins,sites,multiple]:instructions) {
                literal_span_=&span;
                fields(result,op,args,literal,callee,index,variant,moved,tasks,joins.checked,sites.size(),multiple);
                if (op==Op::Call || op==Op::FunctionRef || op==Op::ClosureCreate)
                    signature(*definitions.at(callee));
                for (const auto& name:tasks) {
                    const auto& target=*definitions.at(name);
                    signature(target);
                    put(TaskReads::eligible(target));
                }
            }
            const auto& [kind,value,edges,span]=exit;
            fields(kind,value,edges);
        }
        return hash_.final();
    }
};
}
