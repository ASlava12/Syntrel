#pragma once
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace lang::detail {
inline constexpr std::size_t cost_call_depth=6;
// Shared between instrumented LLVM code, the JIT recorder and the standalone
// launcher. None and Update are internal to instruction selection.
enum class CostKind : std::uint32_t { None, Text, Bytes, Materialize, Reuse, Update, Shift, Detach, Compare, Workers, DetachShared, DetachNonlocal };
enum class LiveCharge : std::uint32_t { None, Value, Concat, Join, Retain, List, ListStorage, BigInt, ListBigInt };
enum class WorkOperation : std::uint32_t { Literal, Concat, Append, Insert, Remove, Replace, Slice, Compare, Pipeline, Array };
constexpr const char* work_name(WorkOperation op) {
    switch (op) {
    case WorkOperation::Literal:return "list literal";
    case WorkOperation::Concat:return "list concat";
    case WorkOperation::Append:return "append";
    case WorkOperation::Insert:return "insert";
    case WorkOperation::Remove:return "remove";
    case WorkOperation::Replace:return "index update";
    case WorkOperation::Slice:return "list/array slice";
    case WorkOperation::Compare:return "list equality";
    case WorkOperation::Pipeline:return "pipeline statuses";
    case WorkOperation::Array:return "array";
    }
    return "list operation";
}
inline std::string work_error(WorkOperation op,std::string_view mode,std::uint64_t needed,
                              std::uint64_t remaining,bool saturated) {
    return ": "+std::string(work_name(op))+" ("+std::string(mode)+") needs "+
           (saturated?"at least ":"")+std::to_string(needed)+" logical bytes, "+
           std::to_string(remaining)+" remaining";
}

// A site has one kind. For lists the sample describes a new slot buffer.
// For Text/Bytes it describes the capacity backing the result, including
// shared and inline storage. Never sum capacities across overlapping views.
struct BufferCosts {
    static constexpr std::uint64_t unmeasured=UINT64_MAX;
    std::uint64_t buffers{},reserved{},copied{},shared{},max_capacity{};
    bool measured{},blob{};
    void add(CostKind kind,std::uint64_t bytes,std::uint64_t capacity,std::uint64_t moved) {
        if (capacity==unmeasured) return;
        measured=true;
        auto accumulate=[](auto& total,auto n){total=n>UINT64_MAX-total?UINT64_MAX:total+n;};
        if (kind==CostKind::Text || kind==CostKind::Bytes) {
            blob=true;
            if (capacity>max_capacity) max_capacity=capacity;
            accumulate(copied,moved);
            accumulate(shared,bytes-moved);
        } else if (capacity) {
            if (buffers!=UINT64_MAX) ++buffers;
            accumulate(reserved,capacity);
            accumulate(copied,moved);
        }
    }
    template<class Stream> void print(Stream& out) const {
        if (blob) out<<"    payload copied: "<<copied<<" bytes | shared "<<shared
                     <<" bytes | max capacity "<<max_capacity<<" bytes\n";
        else if (measured) out<<"    new slot buffers: "<<buffers<<" | reserved "<<reserved
                             <<" bytes | old slots copied "<<copied<<" bytes\n";
    }
};
// Private wire format for compare-data-cost.py. Hex keeps arbitrary paths
// out of record framing. The runtime never opens a destination from the environment.
inline bool export_cost_sites() {
    const auto* format=std::getenv("SYNTREL_DATA_COST_FORMAT");
    return format && std::string_view(format)=="sites-v1";
}
template<class Stream> class CostSiteWriter {
    Stream& out;
    std::uint64_t remaining;
    std::size_t count{};
    bool invalid{};
    void hex(std::string_view text) {
        constexpr char digits[]="0123456789abcdef";
        char chunk[512];
        std::size_t used=0;
        for (unsigned char c:text) {
            chunk[used++]=digits[c>>4];
            chunk[used++]=digits[c&15];
            if (used==sizeof(chunk)) {
                out.write(chunk,used);
                used=0;
            }
        }
        if (used) out.write(chunk,used);
    }
public:
    CostSiteWriter(Stream& stream,std::uint64_t work,std::uint64_t list,std::uint64_t blob,std::uint64_t big)
        :out(stream),remaining(work) {
        out<<"sites-v1 "<<work<<' '<<list<<' '<<blob<<' '<<big<<'\n';
    }
    template<class Row>
    void site(std::string_view file,std::uint64_t line,std::uint64_t column,
              std::string_view operation,std::string_view mode,const Row& row) {
        if (mode!="output") {
            if (row.bytes>remaining) invalid=true;
            else remaining-=row.bytes;
        }
        const auto& b=row.buffers;
        hex(file);
        out<<' '<<line<<' '<<column<<' ';
        hex(operation);
        out<<' ';
        hex(mode);
        out<<' '<<row.calls<<' '<<row.bytes<<' '<<b.buffers<<' '<<b.reserved
           <<' '<<(b.blob?0:b.copied)<<' '<<(b.blob?b.copied:0)<<' '<<b.shared<<'\n';
        ++count;
    }
    void finish(bool partial) {
        out<<(partial || invalid || remaining?"partial ":"complete ")<<count<<'\n';
    }
};
// Aggregate every measured row before presentation truncates to ten sites.
// A slot buffer is not a general allocator event. Blob capacities overlap.
struct BufferTotals {
    std::uint64_t list_sites{},buffers{},reserved{},slots_copied{};
    std::uint64_t blob_sites{},payload_copied{},shared{};
    void add(const BufferCosts& row) {
        if (!row.measured) return;
        auto sum=[](auto& total,auto n){total=n>UINT64_MAX-total?UINT64_MAX:total+n;};
        if (row.blob) {
            ++blob_sites;
            sum(payload_copied,row.copied);
            sum(shared,row.shared);
        } else {
            ++list_sites;
            sum(buffers,row.buffers);
            sum(reserved,row.reserved);
            sum(slots_copied,row.copied);
        }
    }
    template<class Stream> void print(Stream& out) const {
        auto count=[&](auto n) {
            if (n==UINT64_MAX) out<<"at least ";
            out<<n;
        };
        if (list_sites) {
            out<<"  measured List | sites "<<list_sites<<" | slot buffers ";
            count(buffers);
            out<<" | reserved ";count(reserved);
            out<<" bytes | old slots copied ";count(slots_copied);
            out<<" bytes\n";
        }
        if (blob_sites) {
            out<<"  measured Text/Bytes | sites "<<blob_sites<<" | copied ";
            count(payload_copied);
            out<<" bytes | shared ";count(shared);
            out<<" bytes\n";
        }
    }
};
constexpr const char* cost_mode(CostKind kind) {
    switch (kind) {
    case CostKind::Text: case CostKind::Bytes:return "output";
    case CostKind::Materialize:return "materialize";
    case CostKind::Reuse:return "reuse";
    case CostKind::Shift:return "shift";
    case CostKind::Detach:return "detach";
    case CostKind::DetachShared:return "detach shared";
    case CostKind::DetachNonlocal:return "detach nonlocal";
    case CostKind::Compare:return "compare";
    case CostKind::Workers:return "group total";
    default:return "unknown";
    }
}
}
