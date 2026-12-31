#pragma once
#include <unordered_set>
#include <unordered_map>
#include "lang/mir.hpp"
#include "lang/data_profile.hpp"

namespace lang::detail {
enum class DataBound { BlobCopy, ListCopy, ListBuffer };
struct DataCheck {
    DataBound bound;
    const char* option;
    const char* code;
    const char* summary;
};
inline constexpr DataCheck data_checks[]={
    {DataBound::BlobCopy,"--no-blob-copy","E_BLOB_COPY","No derived Text/Bytes payload copies"},
    {DataBound::ListCopy,"--no-list-copy","E_LIST_COPY","No bulk copies or shifts of existing list slots"},
    {DataBound::ListBuffer,"--no-list-buffer","E_LIST_BUFFER","No new list slot buffers"},
};
std::size_t check_data_bound(const VerifiedModule& module,const Function& root,const DataCheck& check);
std::unordered_set<Reg> growing_copies(const Function& fn);
std::optional<VerifiedModule> optimized_list_lengths(const VerifiedModule& module);
inline void optimize_list_lengths(VerifiedModule& module) {
    if (auto result=optimized_list_lengths(module)) module=std::move(*result);
}
WorkOperation work_operation(Op op);
std::string_view list_operation(Op op);
bool collection_update(const Instruction& inst);
struct ListEstimate {
    std::string text;
    std::optional<std::size_t> minimum;
    std::optional<std::size_t> maximum;
    std::optional<std::size_t> after_length_snapshot{};
    struct Growth {
        std::size_t old_slots,required,upper;
        bool certain,can_detach;
    };
    std::optional<Growth> growth{};
};
struct SlotProof {
    bool no_copy{},no_buffer{};
};
struct ListWorkPlan {
    std::unordered_map<Reg,SlotProof> native_slots;
    struct Loop {std::uint64_t trips;std::vector<BlockId> body;};
    std::unordered_map<BlockId,Loop> loops;
    struct Buffers {
        std::uint64_t start,trips;
        bool materialize;
        std::vector<const Instruction*> appends;
    };
    std::unordered_map<Reg,Buffers> buffers;
    std::unordered_map<Reg,ListEstimate> updates;
    std::unordered_map<BlockId,std::size_t> range_ids;
    std::unordered_map<std::size_t,std::string> summaries;
};
std::uint64_t range_reservation(const ListWorkPlan::Buffers& loop);
RelatedSpan range_buffer_cost(const ListWorkPlan::Buffers& loop,std::optional<std::size_t> elements,bool reserve,
                              const ListWorkPlan::Buffers* candidate);
ListWorkPlan list_work_plan(const VerifiedModule& module,const Function& fn,std::optional<std::size_t> budget);
using BlobPlan=std::unordered_map<Reg,std::string>;
struct BlobNotes {
    std::unordered_map<Reg,std::vector<RelatedSpan>> related;
    enum class First { Possible, Certain };
    std::unordered_map<Reg,First> first_in_loop;
};
struct BlobReservation {std::uint64_t seed,capacity;bool prepend;};
using BlobReservations=std::unordered_map<Reg,BlobReservation>;
BlobPlan blob_work_plan(const VerifiedModule& module,const Function& fn,const ListWorkPlan& plan,std::optional<std::size_t> limit,
                        BlobReservations* reservations,bool suggest=false,BlobNotes* notes=nullptr);
using ListPlans=std::unordered_map<const Function*,ListWorkPlan>;
struct EntryEstimate {
    std::string text;
    std::vector<RelatedSpan> notes;
};
EntryEstimate entry_live(const VerifiedModule& module,const ExecutionLimits& limits);
EntryEstimate entry_list_work(const VerifiedModule& module,std::optional<std::size_t> budget,ListPlans& plans);

// Only an unchanged visible input can carry attribution across a call.
inline std::size_t forwarded_parameter(const Function& fn,const Instruction& call,std::size_t arg) {
    auto index=call_argument_offset(call.op)+arg-1;
    if (index>=call.operands.size()) return 0;
    for (std::size_t j=0;j<fn.visible_parameter_count();++j)
        if (fn.parameters[j].id==call.operands[index]) return j+1;
    return 0;
}

inline std::optional<Reg> index_operand(const Instruction& inst) {
    switch (inst.op) {
    case Op::Index: case Op::CheckIndex: case Op::ReplaceIndex:
    case Op::ListInsert: case Op::ListRemove:
        if (!inst.literal && inst.operands.size()>1) return inst.operands[1];
        break;
    default:break;
    }
    return {};
}

// Follow only an exact register identity. An arithmetic result is a
// separate origin, even when it happens to equal a function argument.
inline bool index_calculation(const Instruction& inst) {
    switch (inst.op) {
    case Op::ListLength: case Op::ArrayLength: case Op::ByteLength: case Op::ScalarLength:
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Neg:
    case Op::FloorDiv: case Op::Mod: case Op::Shl: case Op::Shr:
    case Op::BitNot: case Op::BitAnd: case Op::BitOr: case Op::BitXor:
        return inst.result.type.is_integer() && !inst.span.file.empty() && inst.span.file.front()!='<';
    default:return false;
    }
}

// Direct definitions and block inputs with one unambiguous definition.
struct IndexOrigin {
    const Instruction* calculation{};
    std::size_t parameter{};
    bool operator==(const IndexOrigin&) const = default;
};
using IndexOrigins=std::unordered_map<Reg,IndexOrigin>;
IndexOrigins index_origins(const Function& fn);
// Static analysis only. A successful lookup proves a bounds failure if reached.
class LengthIndices {
    std::unordered_map<Reg,const Instruction*> lengths;
    std::unordered_map<Reg,std::pair<BlockId,std::size_t>> slots;
    std::unordered_map<BlockId,std::vector<const Edge*>> incoming;
public:
    explicit LengthIndices(const Function& fn);
    std::vector<const Instruction*> failure_sources(const Instruction& inst) const;
};
inline IndexOrigin index_source(const IndexOrigins& origins,Reg input) {
    auto it=origins.find(input);
    return it==origins.end()?IndexOrigin{}:it->second;
}

// Only add a second position for an argument computed separately.
// A calculation written directly in the call already has a source hint.
inline const Span* argument_calculation(const IndexOrigins& origins,const Instruction& call,std::size_t i) {
    auto operand=call_argument_offset(call.op)+i;
    if (i>=call.argument_sites.size() || operand>=call.operands.size()) return nullptr;
    auto* calc=index_source(origins,call.operands[operand]).calculation;
    if (!calc) return nullptr;
    const auto& at=call.argument_sites[i];
    return calc->span.file==at.file && calc->span.begin==at.begin?nullptr:&calc->span;
}

// Keyed by the update's unique result register across the function.
struct ListOwner {
    std::vector<RelatedSpan> notes;
    bool conditional{};
    std::size_t parameter{}; // one-based visible argument, zero for other origins
    std::vector<RelatedSpan> nonlocal;
    const auto& for_detach(bool from_outside) const {return from_outside?nonlocal:notes;}
};
using ListOwners=std::unordered_map<Reg,ListOwner>;
ListOwners list_owners(const VerifiedModule& module,const Function& fn);

// A source explanation only. Never used to authorize storage reuse.
std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc,const ListEstimate* estimate=nullptr);
}
