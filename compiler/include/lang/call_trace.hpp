#pragma once
#include "lang/data_profile.hpp"
#include <algorithm>
#include <cstdint>
#include <utility>
#include <string>

namespace lang::detail {
// Compare exact decimal values so a negative or wide index cannot look
// like the length after truncation. No subtraction for empty sequences.
inline std::string index_detail(const std::string& position,std::uint64_t length,bool text,bool insert) {
    auto size=std::to_string(length);
    auto result=" (index "+position+", length "+size;
    if (text) result+=" Unicode scalars";
    if (insert) return result+", insertion allows 0 through "+size+")";
    result+=")";
    if (!length) result+=". The sequence is empty. No index is valid.";
    else if (position==size)
        result+=". Indices start at 0. The last valid index is "+std::to_string(length-1)+".";
    return result;
}

inline std::string blob_detail(std::uint64_t needed,std::uint64_t limit,bool minimum) {
    return std::string(" (needs ")+(minimum?"at least ":"")+std::to_string(needed)+
           " bytes, --blob-bytes limit "+std::to_string(limit)+")";
}

inline std::string live_detail(std::uint64_t requested,std::uint64_t charged,
                                    std::uint64_t limit,LiveCharge reason) {
    const char* option=reason==LiveCharge::ListStorage?"--list-live-bytes":
        reason==LiveCharge::BigInt || reason==LiveCharge::ListBigInt?"--bigint-live-bytes":"--blob-live-bytes";
    auto text=" (needs "+std::to_string(requested)+(requested==1?" logical byte, ":" logical bytes, ")+
        std::to_string(charged)+" charged, "+std::to_string(limit-charged)+
        " remaining, effective "+option+" limit "+std::to_string(limit)+")";
    switch (reason) {
    case LiveCharge::ListBigInt:return text+". List elements count toward the Int budget.";
    case LiveCharge::BigInt:return text+". Int payloads are charged in 8-byte units.";
    case LiveCharge::Concat:return text+". Both operands stay live while building the result.";
    case LiveCharge::Join:return text+". The parts stay live while building the joined result.";
    case LiveCharge::Retain:return text+". Another reference also counts toward the budget.";
    case LiveCharge::List:return text+". List elements count toward the Text/Bytes budget.";
    default:return text;
    }
}

// The hosted wrapper publishes only the selected failure after all joins.
// Nested host invocations restore the enclosing diagnostic on exit.
struct ProcessFailure {
#if defined(__GNUC__)
    __attribute__((visibility("hidden")))
#endif
    inline static thread_local ProcessFailure* current=nullptr;
    ProcessFailure* previous;
    const std::uint32_t* slot;
    std::uint64_t low{},high{},length{};
    enum : std::uint32_t { Negative=1, Wide=2, Text=4, Insert=8, Present=16, ListWork=32, Computed=64, Payload=128, ModeShift=8 };
    std::uint32_t flags{},caller{};
    bool present{};
    explicit ProcessFailure(const std::uint32_t* site):previous(std::exchange(current,this)),slot(site) {}
    ~ProcessFailure() { current=previous; }
    ProcessFailure(const ProcessFailure&)=delete;
    ProcessFailure& operator=(const ProcessFailure&)=delete;
    static void record(const std::uint32_t* site,std::uint64_t lo,std::uint64_t hi,
                       std::uint64_t size,std::uint32_t mode,std::uint32_t caller_site) noexcept {
        if (!current || current->slot!=site) return;
        current->low=lo;
        current->high=hi;
        current->length=size;
        current->flags=mode;
        current->caller=caller_site;
        current->present=true;
    }
    std::string position() const {
        if (flags&Wide) return "<more than 128 bits>";
        // Divide the unsigned magnitude in base 2^32, including INT128_MIN.
        std::uint32_t words[]={std::uint32_t(high>>32),std::uint32_t(high),
                               std::uint32_t(low>>32),std::uint32_t(low)};
        std::string digits;
        do {
            std::uint64_t carry=0;
            for (auto& word:words) {
                auto n=(carry<<32)|word;
                word=static_cast<std::uint32_t>(n/10);
                carry=n%10;
            }
            digits.push_back(static_cast<char>('0'+carry));
        } while (words[0] || words[1] || words[2] || words[3]);
        if (flags&Negative) digits.push_back('-');
        std::reverse(digits.begin(),digits.end());
        return digits;
    }
    static bool live_denial() noexcept {
        return current && current->present && (current->flags&Payload) && (current->flags>>ModeShift);
    }
    static CostKind work_mode() noexcept {
        return current && current->present && (current->flags&ListWork)?
               static_cast<CostKind>(current->flags>>ModeShift):CostKind::None;
    }
    static std::uint32_t work_caller() noexcept {
        return work_mode()==CostKind::DetachNonlocal?current->caller:0;
    }
    static const char* index_label() noexcept {
        return current && (current->flags&Computed)?"index computed here":"index passed here";
    }
    static std::uint32_t index_origin() noexcept {
        return current && current->present && (current->flags&Present)?current->caller:0;
    }
    static std::string describe() {
        if (!current || !current->present) return {};
        // The flags select the interpretation of the three payload words.
        if (current->flags&Payload) {
            auto charge=static_cast<LiveCharge>(current->flags>>ModeShift);
            if (charge!=LiveCharge::None)
                return live_detail(current->low,current->high,current->length,charge);
            return blob_detail(current->low,current->length,current->high!=0);
        }
        if (current->flags&ListWork)
            return work_error(static_cast<WorkOperation>(static_cast<std::uint32_t>(current->high)),
                              cost_mode(static_cast<CostKind>(current->flags>>ModeShift)),
                              current->low,current->length,current->low==UINT64_MAX);
        return index_detail(current->position(),current->length,current->flags&Text,current->flags&Insert);
    }
};

using TraceExchange=std::uint32_t* (*)(std::uint32_t*) noexcept;
inline constexpr char trace_exchange_symbol[]="syntrel_trace_exchange_v1";
// One count followed by the nearest caller sites. A saturated count of
// limit+1 records truncation. No allocation or source strings in the hot path.
struct CallTrace {
    static constexpr unsigned limit=32,words=limit+1;
    static constexpr const char* label(bool truncated) {
        return truncated?"called from (older calls omitted)":"called from";
    }
#if defined(__GNUC__)
    __attribute__((visibility("hidden")))
#endif
    inline static thread_local std::uint32_t* current=nullptr;
    static std::uint32_t* exchange(std::uint32_t* buffer) noexcept {
        return std::exchange(current,buffer);
    }
    std::uint32_t buffer[words];
    std::uint32_t* previous;
    TraceExchange remote;
    std::uint32_t* previous_remote{};
    explicit CallTrace(TraceExchange bind=nullptr):previous(exchange(buffer)),remote(bind) {
        buffer[0]=0;
        if (remote) previous_remote=remote(buffer);
    }
    ~CallTrace() {
        if (remote) remote(previous_remote);
        exchange(previous);
    }
    CallTrace(const CallTrace&)=delete;
    CallTrace& operator=(const CallTrace&)=delete;
    static void record(const std::uint32_t* slot,std::uint32_t caller) noexcept {
        // Only a synthetic callee can deliberately reuse its caller's
        // location. Equal locations in recursive user calls are distinct.
        if (!current || !caller || (slot && *slot==caller && !current[0])) return;
        auto& n=current[0];
        if (n<limit) current[++n]=caller;
        else n=limit+1;
    }
    static void join(const std::uint32_t* slot,const std::uint32_t* child,std::uint32_t caller) noexcept {
        if (!current) return;
        std::copy_n(child,1+std::min(child[0],limit),current);
        record(slot,caller);
    }
    template<class Show> static void visit(Show show) {
        if (!current) return;
        for (unsigned i=1;i<=std::min(current[0],limit);++i)
            show(current[i],label(i==limit && current[0]>limit));
    }
};
}
