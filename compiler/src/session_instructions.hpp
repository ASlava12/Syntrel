#pragma once
#include "mir_charge.hpp"
#include <memory>

namespace lang::detail {
// Cache-only layout. Most instructions have no literal, and archived
// register types need no inline Type slot. Flatten the blocks in visit
// order so lifted functions and empty blocks keep their original positions.
class InstructionArchive {
    struct Packed {
        Reg id;
        Op op;
        std::vector<Reg> operands;
        std::string callee;
        Span span;
        std::optional<std::uint32_t> index,variant;
        std::string diagnostic;
        std::vector<std::uint32_t> transferred;
        std::vector<std::string> task_callees;
        TaskJoins joins;
        std::vector<Span> argument_sites;
        bool multiple_lists, literal;
    };
    std::vector<Packed> instructions_;
    std::vector<std::size_t> counts_;
    std::vector<Value> literals_;
    std::vector<Type> types_;
public:
    static std::shared_ptr<const InstructionArchive> pack(std::span<const Function> functions,
                                                          bool archived_types,MIRCharge& charge,std::size_t remaining) {
        std::size_t count=0,blocks=0,literals=0;
        for (const auto& fn:functions) for (const auto& block:fn.blocks) {
            ++blocks;
            count+=block.instructions.size();
            for (const auto& inst:block.instructions) literals+=inst.literal.has_value();
        }
        constexpr auto fixed=sizeof(InstructionArchive)+2*sizeof(void*);
        MIRCharge packed;
        packed.add(fixed);
        packed.objects<Packed>(count);
        packed.objects<std::size_t>(blocks);
        packed.objects<Value>(literals);
        if (!archived_types) packed.objects<Type>(count);
        MIRCharge original;
        original.objects<Instruction>(count);
        if (packed.total()>remaining || packed.total()>=original.total()) return {};

        auto out=std::make_shared<InstructionArchive>();
        out->instructions_.reserve(count);
        out->counts_.reserve(blocks);
        out->literals_.reserve(literals);
        if (!archived_types) out->types_.reserve(count);
        charge.add(fixed);
        charge.capacity(out->instructions_);
        charge.capacity(out->counts_);
        charge.capacity(out->literals_);
        charge.capacity(out->types_);
        for (const auto& fn:functions) for (const auto& block:fn.blocks) {
            out->counts_.push_back(block.instructions.size());
            for (const auto& inst:block.instructions) {
                // A new MIR field must be handled here and on restore.
                const auto& [result,op,args,value,callee,span,index,variant,diagnostic,transfers,tasks,joins,sites,multiple]=inst;
                if (!archived_types) out->types_.push_back(result.type);
                if (value) out->literals_.push_back(*value);
                out->instructions_.push_back({result.id,op,args,callee,
                    span,index,variant,diagnostic,transfers,
                    tasks,joins,sites,multiple,value.has_value()});
            }
        }
        for (const auto& inst:out->instructions_) charge.instruction_data(inst);
        for (const auto& value:out->literals_) charge.value(value);
        for (const auto& type:out->types_) charge.type(type);
        return out;
    }

    std::size_t size() const { return instructions_.size(); }
    std::size_t blocks() const { return counts_.size(); }

    void restore(std::span<Function> functions) const {
        std::size_t b=0,i=0,v=0;
        for (auto& fn:functions) for (auto& block:fn.blocks) {
            const auto count=counts_.at(b++);
            block.instructions.reserve(count);
            for (std::size_t j=0;j<count;++j,++i) {
                const auto& p=instructions_.at(i);
                auto& inst=block.instructions.emplace_back();
                inst.result.id=p.id;
                if (!types_.empty()) inst.result.type=types_.at(i);
                inst.op=p.op;
                inst.operands=p.operands;
                if (p.literal) inst.literal=literals_.at(v++);
                inst.callee=p.callee;
                inst.span=p.span;
                inst.index=p.index;
                inst.variant=p.variant;
                inst.diagnostic=p.diagnostic;
                inst.transferred=p.transferred;
                inst.task_callees=p.task_callees;
                inst.joins=p.joins;
                inst.argument_sites=p.argument_sites;
                inst.multiple_lists=p.multiple_lists;
            }
        }
    }
};
}
