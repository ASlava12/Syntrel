#include "compiler_stack.hpp"
#include "inferred_errors.hpp"
#include "lang/file_runtime.h"
#include "lang/hir.hpp"
#include "lang/numeric.hpp"
#include "access.hpp"
#include "list_ownership.hpp"
#include <algorithm>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <deque>

namespace lang::hir {
namespace {
using Slot = std::uint64_t;
// Block and instruction vectors grow until the CFG is complete. Keep
// indices across reallocations, never addresses into these vectors.
// Rewriting passes run only after the last state has been consumed.
struct SlotBinding {
    enum class Source { Parameter, BlockParameter, Instruction, Local };
    Reg id;
    Source source;
    BlockId block;
    std::size_t index;
};
struct State {
    BlockId block{};
    // A slot identifies a semantic local or live temporary throughout CFG
    // construction. Its current register changes across edges.
    std::map<Slot, SlotBinding> values;
    bool open{true};
};
struct Loop { State header; std::optional<State> exit; std::size_t cleanup_depth; };

Type call_result(const Signature& signature) {
    std::vector<Type> elements{signature.result};
    for (std::size_t i=0;i<signature.parameters.size();++i)
        if (signature.mode(i)==ParameterMode::Inout) elements.push_back(signature.parameters[i]);
    if (elements.size()==1) return signature.result;
    return Type::tuple(std::move(elements));
}

// A match subject, a borrowed rest and a loop cursor can all carry the
// same backing collection across a branch. Keep one block argument per
// distinct source, or use a dominating function parameter directly.
// Refine the partition on backedges before rewriting any register.
void coalesce_collection_inputs(Function& fn,std::size_t registers) {
    std::vector<std::vector<Edge*>> incoming(fn.blocks.size());
    for (auto& block:fn.blocks) for (auto& edge:block.exit.edges)
        incoming.at(edge.target).push_back(&edge);
    const auto unknown=std::numeric_limits<Reg>::max();
    std::vector<Reg> source(registers);
    for (std::size_t i=0;i<registers;++i) source[i]=static_cast<Reg>(i);
    for (std::size_t b=0;b<fn.blocks.size();++b) if (!incoming[b].empty())
        for (const auto& p:fn.blocks[b].parameters) if (p.type.is_collection() || p.type==Type::bytes()) source[p.id]=unknown;
    std::size_t budget=5000000;
    bool changed;
    do {
        changed=false;
        for (std::size_t b=0;b<fn.blocks.size();++b) {
            if (incoming[b].empty()) continue;
            const auto& params=fn.blocks[b].parameters;
            std::map<std::vector<Reg>,Reg> columns;
            for (std::size_t i=0;i<params.size();++i) {
                if (!params[i].type.is_collection() && params[i].type!=Type::bytes()) continue;
                if (incoming[b].size()>budget) throw Diagnostic("E_LIMIT","collection alias analysis budget exhausted",fn.span);
                budget-=incoming[b].size();
                std::vector<Reg> column;
                Reg common=unknown;
                bool mixed=false;
                for (auto* edge:incoming[b]) {
                    auto reg=source[edge->arguments[i]];
                    column.push_back(reg);
                    if (reg==unknown) continue;
                    if (common!=unknown && common!=reg) mixed=true;
                    common=reg;
                }
                // Only function parameters are visible in every MIR block.
                auto id=params[i].id;
                auto next=common;
                if (mixed || (common!=unknown && (common>=fn.parameters.size() || fn.entry_local(common))))
                    next=columns.try_emplace(std::move(column),id).first->second;
                if (source[id]!=next) {source[id]=next;changed=true;}
            }
        }
    } while (changed);
    for (auto& block:fn.blocks) {
        auto rewrite=[&](Reg& reg) {if (source[reg]!=unknown) reg=source[reg];};
        for (auto& inst:block.instructions) for (auto& reg:inst.operands) rewrite(reg);
        if (block.exit.value) rewrite(*block.exit.value);
        for (auto& edge:block.exit.edges) for (auto& reg:edge.arguments) rewrite(reg);
    }
    // The following liveness pass removes superseded parameters and edges.
}

// The source-level move checker has already proved availability at
// every read. Keeping an SSA slot's old binding as a construction-only
// placeholder avoids path-dependent state shapes, especially when the
// same defer body is lowered on several exits. Remove dead block
// parameters by sparse backward propagation before physical transfers.
void optimize_transfers(Function& function) {
    std::size_t work=0;
    auto tick=[&](std::size_t amount=1) {
        if (amount>5000000-work) throw Diagnostic("E_LIMIT","transfer liveness analysis budget exhausted",function.span);
        work+=amount;
    };
    std::unordered_map<Reg,std::size_t> nodes;
    for (const auto& block:function.blocks)
        for (const auto& param:block.parameters) {tick();auto n=nodes.size();nodes.emplace(param.id,n);}
    std::vector<std::vector<std::size_t>> dependencies(nodes.size());
    std::vector<bool> live(nodes.size());
    std::deque<std::size_t> queue;
    auto mark=[&](Reg reg) {
        if (auto it=nodes.find(reg);it!=nodes.end() && !live[it->second]) {
            live[it->second]=true;queue.push_back(it->second);
        }
    };
    for (const auto& block:function.blocks) {
        for (const auto& inst:block.instructions) {
            tick(1+inst.operands.size());
            for (auto reg:inst.operands) mark(reg);
        }
        if (block.exit.value) mark(*block.exit.value);
        for (const auto& edge:block.exit.edges) {
            const auto& target=function.blocks.at(edge.target).parameters;
            tick(1+edge.arguments.size());
            for (std::size_t i=0;i<edge.arguments.size();++i)
                if (auto it=nodes.find(edge.arguments[i]);it!=nodes.end())
                    dependencies[nodes.at(target[i].id)].push_back(it->second);
        }
    }
    while (!queue.empty()) {
        auto n=queue.front();queue.pop_front();tick(1+dependencies[n].size());
        for (auto prior:dependencies[n]) if (!live[prior]) {live[prior]=true;queue.push_back(prior);}
    }
    // Edge argument order must be filtered before target parameter lists.
    for (auto& block:function.blocks) for (auto& edge:block.exit.edges) {
        const auto& target=function.blocks.at(edge.target).parameters;
        std::size_t write=0;
        for (std::size_t i=0;i<edge.arguments.size();++i)
            if (live[nodes.at(target[i].id)]) edge.arguments[write++]=edge.arguments[i];
        edge.arguments.resize(write);
    }
    for (auto& block:function.blocks)
        std::erase_if(block.parameters,[&](const Binding& p){return !live[nodes.at(p.id)];});

    std::unordered_map<Reg,bool> globals;
    for (std::size_t i=0;i<function.parameters.size();++i)
        if (!function.entry_local(i)) globals.emplace(function.parameters[i].id,!function.borrowed(i));
    for (auto& block:function.blocks) {
        bool terminal=block.exit.kind==ExitKind::Return || block.exit.kind==ExitKind::MatchFailure;
        std::unordered_set<Reg> later;
        if (block.exit.value) later.insert(*block.exit.value);
        for (const auto& edge:block.exit.edges) later.insert(edge.arguments.begin(),edge.arguments.end());
        for (auto it=block.instructions.rbegin();it!=block.instructions.rend();++it) {
            auto& inst=*it;
            tick(1+inst.operands.size());
            if (!inst.transferred.empty()) {
                std::unordered_map<Reg,std::size_t> occurrences;
                for (auto reg:inst.operands) ++occurrences[reg];
                // A register used by an ordinary alias, another argument,
                // or an outgoing edge still has a live caller occurrence.
                // A global owned parameter may transfer in a terminal
                // block: no later CFG path can need it. Other global inputs
                // remain owned/loaned by the frame.
                std::erase_if(inst.transferred,[&](std::uint32_t index) {
                    auto reg=inst.operands.at(index);
                    auto input=globals.find(reg);
                    const bool sink=is_call(inst.op) || inst.op==Op::Project || inst.op==Op::VariantProject;
                    bool global_blocked=input!=globals.end() && (!sink || !terminal || !input->second);
                    return global_blocked || later.contains(reg) || occurrences.at(reg)!=1;
                });
            }
            later.insert(inst.operands.begin(),inst.operands.end());
        }
    }
}

class Lowering {
    compiler_stack::Guard stack_;
    const ResolvedFunction& input_;
    Function output_;
    State state_;
    std::uint64_t next_reg_{};
    Slot next_slot_;
    std::vector<Loop> loops_;
    struct ExitCleanup {std::size_t actions; std::optional<Slot> result; State entry;};
    struct CleanupScope {
        std::vector<Slot> locals;
        std::vector<const Statement*> defers;
        bool stream{};
        // No destination block denotes a function return. Break and
        // continue each use their own concrete loop target.
        std::map<std::optional<BlockId>,ExitCleanup> exits{};
    };
    // Deferred bodies push scopes while their parent's actions are visited.
    std::deque<CleanupScope> cleanup_;
    std::size_t cleanup_nesting_{},cleanup_work_{},cleanup_limit_;
    bool has_call_transfer_{},has_append_{},has_local_transfer_{};
public:
    explicit Lowering(const ResolvedFunction& input,std::size_t cleanup_limit)
        : input_(input), output_{input.name, {}, call_result(input.signature), {}, input.span},
          next_slot_(input.locals.size()),cleanup_limit_(std::min<std::size_t>(cleanup_limit,1000000)) {
        output_.blocks.emplace_back();
        output_.effect_upper=input.signature.effect_upper;
        output_.capture_count=input.capture_count;
        output_.reference_effects=input.reference_effects;
        if (std::any_of(input.signature.modes.begin(),input.signature.modes.end(),[](auto mode){return mode==ParameterMode::Share;}))
            for (auto mode:input.signature.modes) output_.share_parameters.push_back(mode==ParameterMode::Share);
        output_.effect_span=input.effect_span;
        output_.entry_attribute=input.entry_attribute;
        output_.implicit_script=input.implicit_script;
        output_.imported_entry=input.imported_entry;
        if (std::any_of(input.signature.modes.begin(),input.signature.modes.end(),[](auto mode){return mode==ParameterMode::Inout;}))
            for (auto mode:input.signature.modes) output_.inout_parameters.push_back(mode==ParameterMode::Inout);
        auto contract_effects=[&](auto&& self,const Expression& expression)->void {
            if (expression.kind==ExprKind::ConsoleWrite || expression.kind==ExprKind::ConsoleWriteLine ||
                expression.kind==ExprKind::ConsoleWriteBytes ||
                expression.kind==ExprKind::StderrWrite ||
                expression.kind==ExprKind::StderrWriteLine ||
                expression.kind==ExprKind::StderrWriteBytes)
                throw Diagnostic("E_EFFECT","requires/ensures cannot perform console I/O",expression.span);
            if (expression.kind==ExprKind::TaskScope)
                throw Diagnostic("E_EFFECT","requires/ensures cannot suspend for tasks",expression.span);
            if (atomic_op(expression.kind))
                throw Diagnostic("E_EFFECT","requires/ensures cannot access shared atomic words",expression.span);
            if (virt_register(expression.kind) || expression.kind==ExprKind::VirtUserWrite ||
                expression.kind==ExprKind::VirtProcessId || expression.kind==ExprKind::VirtUserRead ||
                expression.kind==ExprKind::VirtUserBatch)
                throw Diagnostic("E_EFFECT","requires/ensures cannot perform device I/O",expression.span);
            if (expression.kind==ExprKind::Tcp || expression.kind==ExprKind::TcpClient)
                throw Diagnostic("E_EFFECT","requires/ensures cannot perform network I/O",expression.span);
            if (expression.kind==ExprKind::FilesReadText || expression.kind==ExprKind::FilesReadBytes || expression.kind==ExprKind::FilesReadAt ||
                expression.kind==ExprKind::FilesWriteText || expression.kind==ExprKind::FilesWriteBytes ||
                expression.kind==ExprKind::FilesAppendBytes || expression.kind==ExprKind::FilesReplaceBytes)
                throw Diagnostic("E_EFFECT","requires/ensures cannot perform file I/O",expression.span);
            if (expression.kind==ExprKind::Child || expression.kind==ExprKind::ProcessCapture || expression.kind==ExprKind::ProcessPipeline)
                throw Diagnostic("E_EFFECT","requires/ensures cannot start an external process",expression.span);
            if (expression.kind==ExprKind::SharedCreate)
                throw Diagnostic("E_EFFECT","requires/ensures cannot create a fresh identity",expression.span);
            if (expression.kind==ExprKind::Call)
                output_.contract_effect_calls.push_back({expression.callee,expression.span});
            if (expression.kind==ExprKind::IndirectCall) {
                const auto& type=expression.args.at(expression.order.empty()?0:expression.order[0]).type;
                if (type.callable_effects&effect_ambient)
                    throw Diagnostic("E_EFFECT","requires/ensures cannot invoke a callable with ambient effects "+effects_str(type.callable_effects&effect_ambient),expression.span);
            }
            for (const auto& arg:expression.args) self(self,arg);
        };
        for (const auto* clauses:{&input.preconditions,&input.postconditions})
            for (const auto& clause:*clauses) contract_effects(contract_effects,clause.condition);
        if (std::any_of(input.signature.modes.begin(),input.signature.modes.end(),[](auto mode) {
            return mode==ParameterMode::Borrow || mode==ParameterMode::Inout;
        })) for (std::size_t i=0;i<input.signature.parameters.size();++i) {
            auto mode=input.signature.mode(i);
            output_.borrowed_parameters.push_back(mode==ParameterMode::Borrow ||
                (mode==ParameterMode::Inout && !owned_inout(mode,input.signature.parameters[i])));
        }
        if (std::any_of(input.signature.modes.begin(),input.signature.modes.end(),[](auto mode){return mode==ParameterMode::Take;}))
            for (auto mode:input.signature.modes) output_.take_parameters.push_back(mode==ParameterMode::Take);
        // A range occupies its source argument's position for the borrowed
        // owner. Append scalar bounds after all source arguments so inout,
        // take and diagnostic positions remain stable.
        for (std::size_t i=0; i<input.signature.parameters.size(); ++i) {
            const auto& type=input.signature.parameters[i];
            auto b=fresh(is_byte_range(type)?Type::bytes():type,input.span);
            state_.values.emplace(i,SlotBinding{b.id,SlotBinding::Source::Parameter,0,i});
            output_.parameters.push_back(std::move(b));
        }
        for (std::size_t i=0;i<2*input.range_parameters.size();++i) {
            output_.parameters.push_back(fresh(Type::natural(64),input.span));
            output_.borrowed_parameters.push_back(true);
            if (!output_.take_parameters.empty()) output_.take_parameters.push_back(false);
            if (!output_.share_parameters.empty()) output_.share_parameters.push_back(false);
            if (!output_.inout_parameters.empty()) output_.inout_parameters.push_back(false);
        }
    }

    void bind_ranges() {
        auto index=input_.signature.parameters.size();
        for (auto [carrier,owner]:input_.range_parameters) {
            state_.values.emplace(owner,state_.values.at(carrier));
            const auto& view=*input_.locals.at(owner).view;
            for (auto slot:{view.begin,view.length}) {
                auto reg=output_.parameters.at(index).id;
                state_.values.emplace(slot,SlotBinding{reg,SlotBinding::Source::Parameter,0,index++});
            }
        }
    }

    Function run() {
        bind_ranges();
        for (const auto& clause:input_.preconditions) check(Op::Require,clause.condition,clause.span);
        enter_scope(input_.body);
        sequence(input_.body);
        if (state_.open && input_.cell_output) {
            const auto& cell=*input_.cell_output;
            auto display=cell.display?expr(*cell.display):literal(Value::unit(),input_.span);
            // The final expression observes execution before scope exit;
            // persisted bindings observe the mutations performed by defer.
            emit_cleanup(0,input_.span,false);
            std::vector<Slot> fields{display};
            for (auto id:cell.bindings) fields.push_back(temporary(state_.values.at(id)));
            const auto& result=input_.signature.result;
            auto snapshot=operation(Op::Tuple,result.is_result()?result.type_arguments[0]:result,fields,input_.span);
            if (result.is_result()) snapshot=operation(Op::MakeVariant,result,{snapshot},input_.span,{},0);
            finish({ExitKind::Return,reg(snapshot),{},input_.span});
        } else if (state_.open) {
            auto unit = literal(Value::unit(), input_.span);
            if (input_.implicit_script && input_.signature.result.is_result())
                unit=operation(Op::MakeVariant,input_.signature.result,{unit},input_.span,{},0);
            return_value(unit,input_.span);
        }
        cleanup_.pop_back();
        bool views=std::any_of(input_.locals.begin(),input_.locals.end(),[](const auto& local){return local.view.has_value();});
        if (views) coalesce_collection_inputs(output_,next_reg_);
        if (views || has_call_transfer_ || has_append_ || has_local_transfer_) optimize_transfers(output_);
        if (has_append_) {
            auto exclusive=detail::exclusive_lists(output_);
            for (auto& b:output_.blocks) for (auto& i:b.instructions)
                if (i.op==Op::ListAppend && !i.transferred.empty() && !exclusive.contains(i.operands.front()))
                    i.op=Op::ListAppendCow;
        }
        return std::move(output_);
    }
private:
    void cleanup_tick(const Span& span,std::size_t amount=1) {
        if (!cleanup_nesting_) return;
        if (amount>cleanup_limit_-cleanup_work_)
            throw Diagnostic("E_LIMIT","defer cleanup expansion exceeds lowering budget",span);
        cleanup_work_+=amount;
    }
    Binding fresh(Type type, const Span& span) {
        cleanup_tick(span);
        if (next_reg_ >= std::numeric_limits<Reg>::max())
            throw Diagnostic("E_LIMIT", "too many registers", span);
        return {static_cast<Reg>(next_reg_++), std::move(type)};
    }
    const Type& slot_type(SlotBinding binding) const {
        using Source=SlotBinding::Source;
        switch (binding.source) {
        case Source::Parameter: return output_.parameters.at(binding.index).type;
        case Source::BlockParameter: return output_.blocks.at(binding.block).parameters.at(binding.index).type;
        case Source::Instruction: return output_.blocks.at(binding.block).instructions.at(binding.index).result.type;
        case Source::Local: return input_.locals.at(binding.index).type;
        }
        throw Diagnostic("E_INTERNAL","invalid lowering slot",input_.span);
    }
    Slot temporary(SlotBinding binding) {
        if (next_slot_ == std::numeric_limits<Slot>::max())
            throw Diagnostic("E_LIMIT", "too many lowering slots", input_.span);
        Slot s = next_slot_++;
        state_.values.emplace(s,binding);
        return s;
    }
    Reg reg(Slot slot) const { return state_.values.at(slot).id; }
    void remove(Slot slot) { state_.values.erase(slot); }
    bool permanent_input(Slot slot) const {
        if (slot>=input_.signature.parameters.size()) return false;
        const auto mode=input_.signature.mode(slot);
        if (mode==ParameterMode::Borrow) return true;
        // The frame already owns the closure across branches. Passing it
        // through block parameters would charge its entire environment again.
        return mode==ParameterMode::Value && input_.signature.parameters[slot].is_callable() &&
               slot<input_.locals.size() && !input_.locals[slot].mutable_binding && !input_.locals[slot].cell_write;
    }
    State block_like(const State& source, const Span& span) {
        cleanup_tick(span,1+source.values.size());
        if (output_.blocks.size() >= std::numeric_limits<BlockId>::max())
            throw Diagnostic("E_LIMIT", "too many basic blocks", span);
        State target{static_cast<BlockId>(output_.blocks.size()), {}, true};
        Block block;
        for (const auto& [slot, binding] : source.values) {
            if (permanent_input(slot)) {target.values.emplace(slot,binding);continue;}
            auto b = fresh(slot_type(binding), span);
            target.values.emplace(slot,SlotBinding{b.id,SlotBinding::Source::BlockParameter,
                                                   target.block,block.parameters.size()});
            block.parameters.push_back(std::move(b));
        }
        output_.blocks.push_back(std::move(block));
        return target;
    }
    Edge edge(const State& from, const State& to) {
        Edge out{to.block, {}};
        for (const auto& [slot, _] : to.values) if (!permanent_input(slot)) out.arguments.push_back(from.values.at(slot).id);
        return out;
    }
    void finish(Terminator exit) {
        output_.blocks.at(state_.block).exit = std::move(exit);
        state_.open = false;
    }
    void jump(const State& to, const Span& span) {
        finish({ExitKind::Jump, {}, {edge(state_,to)},span});
    }
    void branch(Reg cond, const State& yes, const State& no, const Span& span) {
        finish({ExitKind::Branch, cond, {edge(state_,yes),edge(state_,no)},span});
    }
    Slot append_instruction(Instruction inst) {
        auto& instructions=output_.blocks.at(state_.block).instructions;
        SlotBinding result{inst.result.id,SlotBinding::Source::Instruction,state_.block,instructions.size()};
        instructions.push_back(std::move(inst));
        return temporary(result);
    }
    Slot literal(Value value, const Span& span) {
        auto b = fresh(value.type,span);
        return append_instruction({std::move(b),Op::Constant,{},std::move(value),{},span});
    }
    Slot operation(Op op, Type type, const std::vector<Slot>& args, const Span& span, std::string callee = {},std::optional<std::uint32_t> index={},std::optional<std::uint32_t> variant={},std::string diagnostic={}) {
        std::vector<Reg> operands;
        // A last-use projection keeps the selected field and drops its
        // siblings. Reader lifetimes follow the dedicated stream protocol.
        bool unwrap=false;
        if (op==Op::Project || op==Op::VariantProject) {
            const auto& source=slot_type(state_.values.at(args.at(0)));
            const auto& payload=op==Op::Project?source:source.elements.at(variant.value());
            unwrap=(payload.blob_leaves() || payload.bigint_leaves() || payload.list_leaves()) &&
                   !source.contains_reader();
        }
        std::vector<std::uint32_t> fields;
        if ((op==Op::MakeVariant || op==Op::Tuple || op==Op::Product ||
             op==Op::TryConstruct || op==Op::ReplaceField) && !type.contains_reader()) {
            for (std::size_t i=0;i<args.size();++i)
                if (slot_type(state_.values.at(args[i])).variable_encoding()) fields.push_back(i);
        }
        for (auto a : args) operands.push_back(reg(a));
        for (auto a : args) remove(a);
        const bool transfer=unwrap ||
            ((op==Op::WrapDistinct || op==Op::UnwrapDistinct) && type.variable_encoding() && !type.contains_reader()) || op==Op::EncodeUtf8 || op==Op::DecodeUtf8 ||
            (type.is_list() && (op==Op::Add || op==Op::ReplaceIndex));
        Instruction inst{fresh(std::move(type),span),op,std::move(operands),{},std::move(callee),span,index,variant,std::move(diagnostic)};
        if (transfer) inst.transferred={0};
        else inst.transferred=std::move(fields);
        if (!inst.transferred.empty()) has_local_transfer_=true;
        return append_instruction(std::move(inst));
    }
    static Op opcode(ExprKind kind) {
        switch (kind) {
        case ExprKind::Add: return Op::Add;
        case ExprKind::Sub: return Op::Sub;
        case ExprKind::Mul: return Op::Mul;
        case ExprKind::Neg: return Op::Neg;
        case ExprKind::FloorDiv: return Op::FloorDiv;
        case ExprKind::FloatDiv: return Op::FloatDiv;
        case ExprKind::Mod: return Op::Mod;
        case ExprKind::BitNot: return Op::BitNot;
        case ExprKind::BitAnd: return Op::BitAnd;
        case ExprKind::BitOr: return Op::BitOr;
        case ExprKind::BitXor: return Op::BitXor;
        case ExprKind::Shl: return Op::Shl;
        case ExprKind::Shr: return Op::Shr;
        case ExprKind::Equal: return Op::Equal;
        case ExprKind::Less: return Op::Less;
        case ExprKind::NotEqual: return Op::NotEqual;
        case ExprKind::LessEqual: return Op::LessEqual;
        case ExprKind::Greater: return Op::Greater;
        case ExprKind::GreaterEqual: return Op::GreaterEqual;
        case ExprKind::Cast: return Op::ConvertExact;
        case ExprKind::TryConvert: return Op::TryConvert;
        case ExprKind::TryConstruct: return Op::TryConstruct;
        case ExprKind::FindBytes: return Op::FindBytes;
        case ExprKind::AtomicLoad: case ExprKind::AtomicStore: case ExprKind::AtomicAdd:
        case ExprKind::AtomicSwap: case ExprKind::AtomicCas: return *atomic_op(kind);
        case ExprKind::VirtUserBatch: return Op::VirtUserBatch;
        case ExprKind::VirtUserRead: return Op::VirtUserRead;
        case ExprKind::VirtProcessId: return Op::VirtProcessId;
        case ExprKind::VirtUserWrite: return Op::VirtUserWrite;
        case ExprKind::VirtUartRead: case ExprKind::VirtUartStatus: case ExprKind::VirtUartWrite:
        case ExprKind::VirtTime: case ExprKind::VirtCompare:
        case ExprKind::VirtSignal: case ExprKind::VirtClearIpi:
            return virt_register(kind)->op;
        case ExprKind::Tcp: return Op::Tcp;
        case ExprKind::TcpClient: return Op::TcpClient;
        case ExprKind::RFindBytes: return Op::RFindBytes;
        case ExprKind::JsonQuote: return Op::JsonQuote;
        case ExprKind::JsonReadString: return Op::JsonReadString;
        case ExprKind::SearchBound: return Op::SearchBound;
        case ExprKind::RelativeHit: return Op::RelativeHit;
        case ExprKind::ClampOffset: return Op::ClampOffset;
        case ExprKind::SkipAnyByte: return Op::SkipAnyByte;
        case ExprKind::FindAnyByte: return Op::FindAnyByte;
        case ExprKind::CountByte: return Op::CountByte;
        case ExprKind::ByteLength: return Op::ByteLength;
        case ExprKind::ScalarLength: return Op::ScalarLength;
        case ExprKind::EncodeUtf8: return Op::EncodeUtf8;
        case ExprKind::DecodeUtf8: return Op::DecodeUtf8;
        case ExprKind::ConsoleWriteBytes: return Op::ConsoleWriteBytes;
        case ExprKind::StderrWrite: return Op::StderrWrite;
        case ExprKind::StderrWriteLine: return Op::StderrWriteLine;
        case ExprKind::StderrWriteBytes: return Op::StderrWriteBytes;
        case ExprKind::ConsoleWrite: return Op::ConsoleWrite;
        case ExprKind::ConsoleWriteLine: return Op::ConsoleWriteLine;
        case ExprKind::Index: return Op::Index;
        case ExprKind::GetIndex: return Op::GetIndex;
        case ExprKind::Slice: return Op::Slice;
        case ExprKind::TrySlice: return Op::TrySlice;
        case ExprKind::CodePoint: return Op::CodePoint;
        case ExprKind::VariantText: return Op::VariantText;
        case ExprKind::CharText: return Op::CharText;
        case ExprKind::JoinList: return Op::JoinList;
        case ExprKind::TextJoin: return Op::TextJoin;
        case ExprKind::IntegerText: return Op::IntegerText;
        case ExprKind::FloatText: return Op::FloatText;
        case ExprKind::ParseInt: return Op::ParseInt;
        case ExprKind::ParseFloat: return Op::ParseFloat;
        case ExprKind::ProcessPipeline: return Op::ProcessPipeline;
        case ExprKind::Child: return Op::Child;
        case ExprKind::ProcessCapture: return Op::ProcessCapture;
        case ExprKind::FilesReadText: return Op::FilesReadText;
        case ExprKind::FilesReadBytes: return Op::FilesReadBytes;
        case ExprKind::FilesReadAt: return Op::FilesReadAt;
        case ExprKind::FilesWriteText: return Op::FilesWriteText;
        case ExprKind::FilesWriteBytes: return Op::FilesWriteBytes;
        case ExprKind::FilesReplaceBytes: return Op::FilesReplaceBytes;
        case ExprKind::FilesAppendBytes: return Op::FilesAppendBytes;
        case ExprKind::Array: return Op::Array;
        case ExprKind::SharedCreate: return Op::SharedCreate;
        case ExprKind::SharedGet: return Op::SharedGet;
        case ExprKind::List: return Op::List;
        case ExprKind::ListLength: return Op::ListLength;
        case ExprKind::ReadLE: return Op::ReadLE;
        case ExprKind::ReadBE: return Op::ReadBE;
        case ExprKind::WriteLE: return Op::WriteLE;
        case ExprKind::WriteBE: return Op::WriteBE;
        case ExprKind::BytesToArray: return Op::BytesToArray;
        case ExprKind::ArrayToBytes: return Op::ArrayToBytes;
        case ExprKind::ListToArray: return Op::ListToArray;
        case ExprKind::ListAppend: return Op::ListAppend;
        case ExprKind::ArrayLength: return Op::ArrayLength;
        case ExprKind::ArrayFill: return Op::ArrayFill;
        case ExprKind::StartsWith: return Op::StartsWith;
        case ExprKind::EndsWith: return Op::EndsWith;
        case ExprKind::ContainsText: return Op::ContainsText;
        case ExprKind::StripPrefix: return Op::StripPrefix;
        case ExprKind::StripSuffix: return Op::StripSuffix;
        case ExprKind::SplitOnce: return Op::SplitOnce;
        case ExprKind::RSplitOnce: return Op::RSplitOnce;
        case ExprKind::TextByteSlice: return Op::TextByteSlice;
        case ExprKind::TrimText: return Op::TrimText;
        case ExprKind::AsciiLower: return Op::AsciiLower;
        case ExprKind::EqIgnoreAsciiCase: return Op::EqIgnoreAsciiCase;
        case ExprKind::PreviousField: return Op::PreviousField;
        case ExprKind::TextBounds: return Op::TextBounds;
        case ExprKind::TextNext: return Op::TextNext;
        case ExprKind::RangeAdvance: return Op::RangeAdvance;
        case ExprKind::Not: return Op::Not;
        case ExprKind::Call: return Op::Call;
        case ExprKind::Tuple: return Op::Tuple;
        case ExprKind::Construct: return Op::Product;
        case ExprKind::WrapDistinct: return Op::WrapDistinct;
        case ExprKind::UnwrapDistinct: return Op::UnwrapDistinct;
        case ExprKind::VariantConstruct: return Op::MakeVariant;
        case ExprKind::Project: return Op::Project;
        default: throw Diagnostic("E_INTERNAL", "invalid simple HIR operation");
        }
    }
    static std::optional<bool> proven_boolean(const Expression& e) {
        // Only resource-free Bool/Unit literals and short-circuit logic are
        // proven here. Never fold away BigInt/resource failures or calls.
        if (e.kind==ExprKind::Literal && e.type==Type::boolean())
            return !e.literal->bits.isZero();
        if (e.kind==ExprKind::Chain && e.type==Type::boolean()) {
            const bool stop=e.steps.front().kind==ExprKind::Or;
            for (const auto& term:e.args) {
                auto value=proven_boolean(term);
                if (!value || *value==stop) return value;
            }
            return !stop;
        }
        if (e.kind==ExprKind::PrefixChain && e.type==Type::boolean()) {
            if (auto value=proven_boolean(e.args.front())) return *value!=(e.steps.size()%2!=0);
        }
        if (e.kind==ExprKind::Not) {
            if (auto value=proven_boolean(e.args[0])) return !*value;
        }
        if (e.kind==ExprKind::And || e.kind==ExprKind::Or || e.kind==ExprKind::If) {
            auto first=proven_boolean(e.args[0]);
            if (!first) return {};
            if (e.kind==ExprKind::And) return *first?proven_boolean(e.args[1]):std::optional(false);
            if (e.kind==ExprKind::Or) return *first?std::optional(true):proven_boolean(e.args[1]);
            return proven_boolean(e.args[*first?1:2]);
        }
        if ((e.kind==ExprKind::Equal || e.kind==ExprKind::NotEqual) &&
            e.args[0].kind==ExprKind::Literal && e.args[1].kind==ExprKind::Literal &&
            (e.args[0].type==Type::boolean() || e.args[0].type==Type::unit())) {
            bool equal=*e.args[0].literal==*e.args[1].literal;
            return e.kind==ExprKind::Equal?equal:!equal;
        }
        return {};
    }
    void check(Op op,const Expression& condition,const Span& span,std::string message={}) {
        if (proven_boolean(condition)==true) return;
        auto value=expr(condition);
        remove(operation(op,Type::unit(),{value},span,{}, {}, {},std::move(message)));
    }
    struct LocalExit {
        State target;
        Slot result;
        std::size_t cleanup_depth;
    };
    LocalExit* local_exit_{};
    void local_block(const Statement& s) {
        // Preserve the enclosing locals and live temporaries (including
        // prepared assignment indices) across all local return paths.
        auto shape=state_;
        auto slot=*s.local;
        shape.values.emplace(slot,SlotBinding{0,SlotBinding::Source::Local,0,slot});
        LocalExit exit{block_like(shape,s.span),slot,cleanup_.size()};
        auto previous=local_exit_;
        local_exit_=&exit;
        scope(s.body);
        local_exit_=previous;
        if (state_.open) throw Diagnostic("E_INTERNAL","local block fell through",s.span);
        state_=std::move(exit.target);
    }
    void return_value(Slot value,const Span& span,std::optional<Slot> owner={},
                      std::optional<std::size_t> cleanup_end={}) {
        if (auto* exit=local_exit_) {
            std::set<Slot> keep{value};
            for (const auto& [slot,_]:exit->target.values) keep.insert(slot);
            unwind(exit->cleanup_depth,keep,span,{},value,cleanup_end);
            state_.values.insert_or_assign(exit->result,state_.values.at(value));
            jump(exit->target,span);
            return;
        }
        const auto& declared=input_.signature.result;
        const bool transfer=declared.is_reader() || (declared.is_reader_wrapper() && owner);
        if (transfer && !owner) throw Diagnostic("E_HIR","reader return lacks an owner",span);
        unwind(0,{value},span,transfer?owner:std::nullopt,value,cleanup_end);
        if (!state_.open) return; // already joined the shared return block
        bool checks=false;
        for (const auto& clause:input_.postconditions)
            checks|=proven_boolean(clause.condition)!=true;
        if (checks) {
            auto id=*input_.contract_result;
            auto result=state_.values.at(value);
            // No body-local value is visible to an ensures clause. Transfer
            // only the original parameter bindings and return value into
            // the postcondition block, avoiding unnecessary live handles.
            for (auto it=state_.values.begin();it!=state_.values.end();) {
                if (it->first>=input_.signature.parameters.size()) it=state_.values.erase(it);
                else ++it;
            }
            state_.values.emplace(id,std::move(result));
            auto post=block_like(state_,span);
            jump(post,span);
            state_=std::move(post);
            bind_ranges();
            for (const auto& clause:input_.postconditions) check(Op::Ensure,clause.condition,clause.span);
            value=id;
        }
        // A pending reader handoff can become Err during unwind. The
        // retained stream then belongs to this function until we close it.
        if (transfer && declared.is_result() &&
            std::any_of(cleanup_.begin(),cleanup_.end(),[](const auto& frame) {
                return std::any_of(frame.defers.begin(),frame.defers.end(),
                    [](const auto* action){return action->fallible_cleanup.has_value();});
            })) {
            auto copy=temporary(state_.values.at(value));
            auto test=operation(Op::IsVariant,Type::boolean(),{copy},span,{},0);
            auto condition=reg(test);
            remove(test);
            auto handoff=block_like(state_,span),failure=block_like(state_,span);
            branch(condition,handoff,failure,span);
            state_=std::move(failure);
            remove(operation(Op::StreamEnd,Type::unit(),{},span));
            finish_return(value,span,false);
            state_=std::move(handoff);
        }
        finish_return(value,span,transfer);
    }
    void finish_return(Slot value,const Span& span,bool transfer) {
        const auto& declared=input_.signature.result;
        if (transfer) {
            // Inner readers have closed. Return the sole remaining local
            // stream, including its cursor, buffer, mode and line limit.
            remove(value);
            const auto& type=declared.is_reader()?declared:declared.type_arguments[0];
            value=operation(Op::StreamBind,type,{},span,{},type.type_arguments[0].is_text()?
                SYNTREL_HANDOFF_TEXT:SYNTREL_HANDOFF_BYTES);
            if (declared.is_reader_wrapper())
                value=operation(Op::MakeVariant,declared,{value},span,{},declared.reader_tag());
        } else if (declared.is_reader_wrapper()) {
            // Re-establish the failure tag after defers and postconditions,
            // which can move the original result across basic blocks.
            std::vector<Slot> payload;
            if (declared.is_result())
                payload.push_back(operation(Op::VariantProject,declared.type_arguments[1],{value},span,{},0,1));
            else remove(value);
            value=operation(Op::MakeVariant,declared,payload,span,{},1u-declared.reader_tag());
        }
        if (output_.result!=input_.signature.result || std::any_of(input_.signature.modes.begin(),input_.signature.modes.end(),
            [](auto mode){return mode==ParameterMode::Inout;})) {
            std::vector<Slot> result{temporary(state_.values.at(value))};
            for (std::size_t i=0;i<input_.signature.parameters.size();++i)
                if (input_.signature.mode(i)==ParameterMode::Inout) result.push_back(temporary(state_.values.at(i)));
            value=operation(Op::Tuple,output_.result,result,span);
        }
        finish({ExitKind::Return,reg(value),{},span});
    }
    const ViewBounds* view_of(const Expression& e) const {
        if (e.kind!=ExprKind::Name || !e.local) return {};
        const auto& bounds=input_.locals.at(*e.local).view;
        return bounds?&*bounds:nullptr;
    }
    // Project scalar and immutable blob siblings from the current root, after any
    // side effects in the index or RHS. The list slot is filled by the caller.
    std::vector<Slot> list_metadata(Slot source,const Type& type,std::uint32_t field,const Span& at) {
        std::vector<Slot> values(type.elements.size());
        for (std::uint32_t i=0;i<values.size();++i)
            if (i!=field) values[i]=operation(Op::Project,type.elements[i],
                {temporary(state_.values.at(source))},at,{},i);
        return values;
    }
    std::optional<Slot> resize_list_inout(const Expression& e,bool keep_element=false) {
        auto prepared=prepare_place(*expression_place(e.args[0]),true);
        std::vector<Slot> operands{*prepared.leaf};
        for (std::size_t i=1;i<e.args.size();++i) operands.push_back(expr(e.args[i]));
        const auto& root=input_.locals.at(prepared.root).type;
        std::vector<Slot> fields;
        if (prepared.path.size()==1 && prepared.path.front().field && has_list_payload(root))
            fields=list_metadata(prepared.root,root,*prepared.path.front().field,e.span);
        std::optional<Slot> removed;
        auto op=e.kind==ExprKind::ListInsertInout?Op::ListInsert:Op::ListAppend;
        if (e.kind==ExprKind::ListRemoveInout) {
            // Retain the returned element before the owning slot disappears.
            // Reuse the evaluated index, including any effects in its expression.
            if (keep_element)
                removed=operation(Op::Index,e.type,{temporary(state_.values.at(operands[0])),
                                                   temporary(state_.values.at(operands[1]))},e.span);
            op=Op::ListRemove;
        }
        auto updated=operation(op,prepared.type,operands,e.span);
        output_.blocks.at(state_.block).instructions.back().transferred={0};
        has_append_=true;
        if (!fields.empty()) {
            fields[*prepared.path.front().field]=updated;
            updated=operation(Op::Product,root,fields,prepared.path.front().span);
            prepared.path.clear();
            prepared.type=root;
        }
        std::vector<Update> changes{{std::move(prepared),updated}};
        write_back(changes,e.span);
        return removed;
    }
    // Expand once in MIR so all engines share the same arithmetic, limits
    // and source locations. Both operands have already been evaluated.
    Slot power(Slot base,Slot exponent,const Span& at,bool literal_two=false) {
        const auto type=slot_type(state_.values.at(base));
        const auto count=slot_type(state_.values.at(exponent));
        if (count.is_float()) return operation(Op::FloatPower,type,{base,exponent},at);
        auto copy=[&](Slot slot){return temporary(state_.values.at(slot));};
        auto set=[&](Slot slot,Slot value) {
            state_.values.insert_or_assign(slot,state_.values.at(value));
            remove(value);
        };
        auto number=[&](const Type& t,unsigned n) {
            if (t.is_big_integer()) return literal(Value::big_integer(llvm::APInt(2,n)),at);
            if (t.is_float()) return literal(numeric::parse_float(n?"1.0":"0.0",t,at),at);
            return literal(Value::integer(t,llvm::APInt(t.bits,n)),at);
        };
        auto test=[&](Op op,Slot a,Slot b) {return operation(op,Type::boolean(),{a,b},at);};
        auto when=[&](Slot condition,auto body) {
            auto cond=reg(condition);remove(condition);
            auto yes=block_like(state_,at),join=block_like(state_,at);
            branch(cond,yes,join,at);
            state_=std::move(yes);
            body();
            jump(join,at);
            state_=std::move(join);
        };
        auto odd=[&]() {
            auto bit=operation(Op::BitAnd,count,{copy(exponent),number(count,1)},at);
            return test(Op::NotEqual,bit,number(count,0));
        };
        if (count.is_signed() && !type.is_float()) {
            auto valid=test(Op::GreaterEqual,copy(exponent),number(count,0));
            remove(operation(Op::Assert,Type::unit(),{valid},at,{},{},{},
                "negative exponent for integer base; use a Float base"));
        }
        // For 2 ** n a single checked shift knows the exact output size
        // before allocating. Preserve the integer exponent diagnostic above.
        if (literal_two && type.is_big_integer()) {
            remove(base);
            auto one=number(type,1);
            return operation(Op::Shl,type,{one,exponent},at);
        }
        // Signed Int[1] has only -1 and 0. Construct +1 through arithmetic
        // only if required, respecting checked/wrapping/saturating policy.
        if (type.is_signed() && type.bits==1 && !type.is_big_integer()) {
            when(operation(Op::Not,Type::boolean(),{odd()},at),[&] {
                when(test(Op::Equal,copy(exponent),number(count,0)),[&] {set(base,number(type,1));});
                set(base,operation(Op::Neg,type,{copy(base)},at));
            });
            remove(exponent);
            return base;
        }
        auto result=number(type,1);
        if (count.is_signed() && type.is_float()) {
            when(test(Op::Less,copy(exponent),number(count,0)),[&] {
                // -n = (~n) + 1 even at the signed minimum.
                set(base,operation(Op::FloatDiv,type,{copy(result),copy(base)},at));
                set(result,copy(base));
                set(exponent,operation(Op::BitNot,count,{copy(exponent)},at));
            });
        }
        auto header=block_like(state_,at);
        jump(header,at);state_=header;
        when(odd(),[&] {set(result,operation(Op::Mul,type,{copy(result),copy(base)},at));});
        set(exponent,operation(Op::Shr,count,{copy(exponent),number(Type::natural(8),1)},at));
        auto more=test(Op::NotEqual,copy(exponent),number(count,0));
        auto condition=reg(more);remove(more);
        auto square=block_like(state_,at),exit=block_like(state_,at);
        branch(condition,square,exit,at);
        state_=std::move(square);
        // No final unused square: it could spuriously overflow.
        set(base,operation(Op::Mul,type,{copy(base),copy(base)},at));
        jump(header,at);
        state_=std::move(exit);
        remove(base);remove(exponent);
        return result;
    }
    static bool literal_arithmetic(ExprKind kind,const Type& type,const Expression& rhs) {
        return type.is_big_integer() && rhs.kind==ExprKind::Literal &&
            (kind==ExprKind::Add || kind==ExprKind::Sub || kind==ExprKind::Mul ||
             kind==ExprKind::FloorDiv || kind==ExprKind::Mod);
    }
    Slot arithmetic_constant(ExprKind kind,Slot lhs,const Expression& rhs,const Span& at) {
        auto result=operation(opcode(kind),rhs.type,{lhs},at);
        output_.blocks.at(state_.block).instructions.back().literal=rhs.literal;
        return result;
    }
    // Lower an exact nonnegative Int literal to the UInt64 representation
    // of a count or index. Keep negative, oversized and dynamic values intact.
    Slot unsigned_operand(const Expression& rhs) {
        if (rhs.kind==ExprKind::Literal && rhs.type.is_big_integer()) {
            const auto& bits=rhs.literal->bits;
            if (!bits.isNegative() && bits.isIntN(64))
                return literal(Value::integer(Type::natural(64),bits.zextOrTrunc(64)),rhs.span);
        }
        return expr(rhs);
    }
    Slot binary_rhs(ExprKind kind,const Type& left,const Expression& rhs) {
        if ((kind==ExprKind::Shl || kind==ExprKind::Shr) && left.is_fixed_integer())
            return unsigned_operand(rhs);
        return expr(rhs);
    }
    Slot compound_value(ExprKind kind,const Type& type,Slot lhs,Slot rhs,const Span& at) {
        if (kind==ExprKind::Power) return power(lhs,rhs,at);
        return operation(opcode(kind),type,{lhs,rhs},at);
    }
    // Compare scalar leaves in source order. Every unequal pair goes to
    // the same exit, including unordered floats (neither < nor >).
    Slot tuple_order(Op op,const Type& type,Slot left,Slot right,const Span& at) {
        State outer=state_;
        outer.values.erase(left);
        outer.values.erase(right);
        std::optional<State> join;
        Slot result{};
        auto visit=[&](auto&& self,const Type& item,Slot a,Slot b,bool last)->void {
            stack_.check();
            if (item.is_tuple()) {
                for (std::size_t i=0;i<item.elements.size();++i) {
                    const bool end=i+1==item.elements.size();
                    auto field=[&](Slot parent) {
                        auto input=end?parent:temporary(state_.values.at(parent));
                        return operation(Op::Project,item.elements[i],{input},at,{},i);
                    };
                    auto x=field(a);
                    auto y=field(b);
                    self(self,item.elements[i],x,y,last && end);
                }
                return;
            }
            State next;
            if (!last) {
                auto equal=operation(Op::Equal,Type::boolean(),
                    {temporary(state_.values.at(a)),temporary(state_.values.at(b))},at);
                auto cond=reg(equal);
                remove(equal);
                State pair=outer;
                pair.values.emplace(a,state_.values.at(a));
                pair.values.emplace(b,state_.values.at(b));
                auto x=state_.values.extract(a);
                auto y=state_.values.extract(b);
                next=block_like(state_,at);
                state_.values.insert(std::move(x));
                state_.values.insert(std::move(y));
                auto decide=block_like(pair,at);
                branch(cond,next,decide,at);
                state_=std::move(decide);
            }
            auto value=operation(op,Type::boolean(),{a,b},at);
            if (!join) {
                result=value;
                join=block_like(state_,at);
            } else {
                state_.values.emplace(result,state_.values.at(value));
                remove(value);
            }
            jump(*join,at);
            if (!last) state_=std::move(next);
        };
        visit(visit,type,left,right,true);
        state_=std::move(*join);
        return result;
    }
    // Only literal fields and proven literal or identity defaults may
    // bypass expression evaluation. Never execute arbitrary helpers here.
    std::optional<Value> packed_item(const Expression& e,unsigned& operand_bits) {
        stack_.check();
        if (e.kind==ExprKind::Literal) return *e.literal;
        if (e.kind==ExprKind::Neg && e.type.is_big_integer() &&
            e.args[0].kind==ExprKind::Literal && e.args[0].type.is_big_integer()) {
            const auto& bits=e.args[0].literal->bits;
            if (bits.isNegative()) return {};
            // A positive power of two needs one more signed bit than
            // its negative. Do not elide the operand's width check.
            operand_bits=std::max(operand_bits,bits.getBitWidth());
            return Value::big_integer(-bits);
        }
        if (e.kind==ExprKind::List || e.kind==ExprKind::Array) {
            if (!e.order.empty()) return {};
            std::vector<Value> items;
            items.reserve(e.args.size());
            for (const auto& child:e.args) {
                auto value=packed_item(child,operand_bits);
                if (!value) return {};
                items.push_back(std::move(*value));
            }
            return e.kind==ExprKind::List?Value::list(e.type,std::move(items)):
                                          Value::array(e.type,std::move(items));
        }
        const bool variant=e.kind==ExprKind::VariantConstruct;
        if (variant) {
            if (!e.type.is_sum() || !e.index || *e.index>=e.type.elements.size()) return {};
        } else if ((e.kind!=ExprKind::Tuple && e.kind!=ExprKind::Construct) || !e.type.is_product())
            return {};
        const auto& payload=variant?e.type.elements[*e.index]:e.type;
        if (payload.elements.size()!=e.args.size() ||
            (!e.order.empty() && e.order.size()!=e.args.size())) return {};
        std::vector<Value> fields;
        fields.reserve(e.args.size());
        // Named arguments map storage positions to source positions. Only
        // read them out of order when the entire product is constant.
        for (std::size_t i=0;i<e.args.size();++i) {
            const auto& field=e.args.at(e.order.empty()?i:e.order[i]);
            if (field.kind==ExprKind::Call && field.args.empty()) {
                auto hint=input_.packed_defaults.find(field.callee);
                if (hint==input_.packed_defaults.end()) return {};
                if (hint->second) fields.push_back(*hint->second);
                else {
                    if (field.initializer_inputs.size()!=1) return {};
                    // Inputs use source argument positions. Resolve only
                    // already packed fields, never re-evaluate a dependency.
                    const auto source=field.initializer_inputs.front();
                    std::size_t prior=0;
                    while (prior<i && (e.order.empty()?prior:e.order[prior])!=source) ++prior;
                    if (prior==i || fields[prior].type!=field.type) return {};
                    fields.push_back(fields[prior]);
                }
                continue;
            }
            auto value=packed_item(field,operand_bits);
            if (!value) return {};
            fields.push_back(std::move(*value));
        }
        if (variant) return Value::variant(e.type,*e.index,std::move(fields));
        if (!e.type.invariants.empty()) {
            std::vector<const Value*> refs;
            refs.reserve(fields.size());
            for (const auto& field:fields) refs.push_back(&field);
            // An invalid row must still fail at its original source site,
            // and only if execution actually reaches the constructor.
            if (!invariants_hold(e.type,refs)) return {};
        }
        return Value::product(e.type,std::move(fields));
    }
    // A long literal run occupies one register. Dynamic operands still
    // evaluate in source order and may branch before the final constructor.
    Slot large_sequence(const Expression& e) {
        const auto count=e.args.size();
        const auto chunk_type=Type::list(e.type.elements.front());
        std::vector<Slot> args;
        bool mixed=false;
        for (std::size_t begin=0;begin<count;) {
            unsigned operand_bits=0;
            std::vector<Value> values;
            auto end=begin;
            while (end<count) {
                unsigned bits=operand_bits;
                auto value=packed_item(e.args[end],bits);
                if (!value) break;
                operand_bits=bits;
                values.push_back(std::move(*value));
                ++end;
            }
            const bool whole=begin==0 && end==count;
            bool packed=false;
            if (whole || (end-begin>=32 && count<=std::numeric_limits<std::uint32_t>::max())) {
                auto value=whole && e.type.is_array()?Value::array(e.type,std::move(values)):
                                                       Value::list(chunk_type,std::move(values));
                if (value.resources().max_bits>=operand_bits) {
                    if (whole) return literal(std::move(value),e.span);
                    args.push_back(literal(std::move(value),e.args[begin].span));
                    mixed=true;
                    packed=true;
                }
            }
            if (!packed)
                for (auto i=begin;i<end;++i) args.push_back(argument_value(e.args[i],args));
            if (end<count) args.push_back(argument_value(e.args[end++],args));
            begin=end;
        }
        return operation(opcode(e.kind),e.type,args,e.span,{},mixed?std::optional<std::uint32_t>(count):std::nullopt);
    }
    Slot expr(const Expression& e) {
        stack_.check();
        switch (e.kind) {
        case ExprKind::Literal: return literal(*e.literal, e.span);
        case ExprKind::Shl: case ExprKind::Shr:
            return operation(opcode(e.kind),e.type,
                             {expr(e.args[0]),binary_rhs(e.kind,e.type,e.args[1])},e.span);
        case ExprKind::Power: {
            auto base=expr(e.args[0]);
            auto exponent=expr(e.args[1]);
            const auto& literal=e.args[0].literal;
            bool two=literal && literal->type.is_big_integer() && !literal->bits.isNegative() && literal->bits==2;
            return power(base,exponent,e.span,two);
        }
        case ExprKind::StreamPull: case ExprKind::StreamLinePull:
            return stream_pull(e.kind==ExprKind::StreamLinePull,e.type,e.local,e.span,e.index);
        case ExprKind::Pos: case ExprKind::IdentityValue: return expr(e.args[0]);
        case ExprKind::Name:
            // Snapshot of a read, even if a later expression makes a CFG
            // and all active slots receive fresh registers.
            return temporary(state_.values.at(*e.local));
        case ExprKind::PrefixChain: case ExprKind::Chain: {
            auto result=expr(e.args.front());
            // Keep both the number of incoming edges per join and the
            // number of live heap temporaries in a straight-line block small.
            constexpr std::size_t batch=128;
            const auto first=e.steps.front().kind;
            if (first==ExprKind::And || first==ExprKind::Or) {
                // A short-circuit edge already carries the final Boolean.
                // All exits share a result slot and preserve the locals as
                // they were after the last operand actually evaluated.
                auto join=block_like(state_,e.span);
                for (std::size_t i=0;i<e.steps.size();++i) {
                    const auto& at=e.steps[i].span;
                    if (i && i%batch==0) {
                        jump(join,at);
                        state_=std::move(join);
                        join=block_like(state_,at);
                    }
                    auto value=state_.values.extract(result);
                    auto next=block_like(state_,at);
                    state_.values.insert(std::move(value));
                    if (first==ExprKind::And) branch(reg(result),next,join,at);
                    else branch(reg(result),join,next,at);
                    state_=std::move(next);
                    auto right=expr(e.args[i+1]);
                    state_.values.emplace(result,state_.values.at(right));
                    remove(right);
                }
                jump(join,e.span);
                state_=std::move(join);
                return result;
            }
            // Heap handles are released at block boundaries. Let the
            // backend retire dead partial results before a long fold
            // forces thousands of handles to stay live at once.
            for (std::size_t i=0;i<e.steps.size();++i) {
                const auto& step=e.steps[i];
                if (i && i%batch==0 && (e.type.is_big_integer() || e.type.is_blob() || e.type.is_list())) {
                    auto next=block_like(state_,step.span);
                    jump(next,step.span);
                    state_=std::move(next);
                }
                if (e.kind==ExprKind::PrefixChain) {
                    if (step.kind!=ExprKind::Pos) result=operation(opcode(step.kind),e.type,{result},step.span);
                } else if (literal_arithmetic(step.kind,e.type,e.args[i+1]))
                    result=arithmetic_constant(step.kind,result,e.args[i+1],step.span);
                else result=operation(opcode(step.kind),e.type,
                                      {result,binary_rhs(step.kind,e.type,e.args[i+1])},step.span);
            }
            return result;
        }
        case ExprKind::If: case ExprKind::And: case ExprKind::Or:
            return conditional(e);
        case ExprKind::Propagate: return propagate(e);
        case ExprKind::TaskScope: {
            std::vector<Slot> flat;
            std::vector<std::string> targets;
            for (const auto& task:e.args) {
                if (task.kind==ExprKind::Call) targets.push_back(task.callee);
                std::vector<Slot> inputs;
                for (const auto& input:task.args) inputs.push_back(argument_value(input,inputs));
                if (task.order.empty()) flat.insert(flat.end(),inputs.begin(),inputs.end());
                else for (auto i:task.order) flat.push_back(inputs.at(i));
            }
            auto group=operation(targets.empty()?Op::ReadGroup:Op::TaskGroup,e.type,flat,e.span);
            auto& instruction=output_.blocks.at(state_.block).instructions.back();
            instruction.task_callees=std::move(targets);
            // Task inputs are flattened, but each worker has its own memory budget.
            if (!instruction.task_callees.empty()) {
                instruction.argument_sites.reserve(e.args.size());
                for (const auto& task:e.args) instruction.argument_sites.push_back(task.span);
            }
            instruction.joins=e.joins;
            return group;
        }
        case ExprKind::Call: case ExprKind::IndirectCall:return call(e);
        case ExprKind::FunctionRef:return operation(Op::FunctionRef,e.type,{},e.span,e.callee);
        case ExprKind::ClosureCreate: {
            std::vector<Slot> captures;for (const auto& arg:e.args) captures.push_back(expr(arg));
            return operation(Op::ClosureCreate,e.type,captures,e.span,e.callee);
        }
        case ExprKind::FunctionWiden:return operation(Op::FunctionWiden,e.type,{expr(e.args[0])},e.span);
        case ExprKind::ListRemoveInout:return resize_list_inout(e,true).value();
        case ExprKind::ListAppendInout: case ExprKind::ListInsertInout:
            resize_list_inout(e);
            return literal(Value::unit(),e.span);
        case ExprKind::CheckedEntry: {
            auto checked=expr(e.args.front());
            auto valid=operation(Op::Project,Type::boolean(),{temporary(state_.values.at(checked))},e.span,{},0);
            remove(operation(Op::Assert,Type::unit(),{valid},e.span,{},{},{},"duplicate key in Map literal"));
            return operation(Op::Project,e.type,{checked},e.span,{},1);
        }
        case ExprKind::MapLiteral:
        case ExprKind::Pipe: {
            auto value=expr(e.args[0]);
            for (std::size_t i=1;i<e.args.size();++i) {
                state_.values.emplace(*e.local,state_.values.at(value));remove(value);
                value=expr(e.args[i]);remove(*e.local);
            }
            return value;
        }
        default: {
            if (e.args.size()==2) {
                if (literal_arithmetic(e.kind,e.type,e.args[1]))
                    return arithmetic_constant(e.kind,expr(e.args[0]),e.args[1],e.span);
                if ((e.kind==ExprKind::Add || e.kind==ExprKind::Mul) && literal_arithmetic(e.kind,e.type,e.args[0]))
                    return arithmetic_constant(e.kind,expr(e.args[1]),e.args[0],e.span);
            }
            auto op=opcode(e.kind);
            if (op==Op::DecodeUtf8 && e.args.size()==3) op=Op::DecodeRange;
            const bool equality=op==Op::Equal || op==Op::NotEqual;
            const bool comparison=(equality && e.args[0].type.is_blob()) ||
                ((equality || is_ordering(op)) && e.args[0].type.is_big_integer());
            const bool blob_index=(op==Op::Index || op==Op::GetIndex) &&
                e.args[0].type.is_blob() && !view_of(e.args[0]) && e.args[1].type.is_big_integer();
            if ((comparison || has_pattern_operand(op) || blob_index) && (e.args[1].kind==ExprKind::Literal ||
                ((comparison || op==Op::EqIgnoreAsciiCase) && e.args.size()==2 && e.args[0].kind==ExprKind::Literal))) {
                const auto index=e.args[1].kind==ExprKind::Literal?1u:0u;
                // The static operand is always on the right in MIR.
                if (index==0 && is_ordering(op))
                    op=op==Op::Less?Op::Greater:op==Op::LessEqual?Op::GreaterEqual:
                       op==Op::Greater?Op::Less:Op::LessEqual;
                std::vector<Slot> args;
                args.push_back(argument_value(e.args[1-index],args));
                for (std::size_t i=2;i<e.args.size();++i) args.push_back(argument_value(e.args[i],args));
                auto result=operation(op,e.type,args,e.span);
                output_.blocks.at(state_.block).instructions.back().literal=e.args[index].literal;
                return result;
            }
            // A literal alphabet is instruction metadata, not a temporary
            // runtime blob. Dynamic sets keep their normal evaluation order.
            if ((e.kind==ExprKind::FindAnyByte || e.kind==ExprKind::SkipAnyByte) &&
                e.args[1].kind==ExprKind::Literal && e.args[1].literal->data.size()>1) {
                std::string table(256,0);
                for (unsigned char c:e.args[1].literal->data.bytes()) table[c]=1;
                std::vector<Slot> args;
                args.push_back(argument_value(e.args[0],args));
                for (std::size_t i=2;i<e.args.size();++i) args.push_back(argument_value(e.args[i],args));
                auto result=operation(opcode(e.kind),e.type,args,e.span);
                output_.blocks.at(state_.block).instructions.back().literal=Value::blob(Type::bytes(),std::move(table));
                return result;
            }
            // Emit one packed constant instead of thousands of register
            // lifetimes and per-element runtime calls. Never fold calls,
            // computations that can fail or references to mutable locals.
            const bool large_array=e.kind==ExprKind::Array && e.type.indirect_array();
            const bool large_list=e.kind==ExprKind::List && e.args.size()>=256;
            // MIR constant eligibility applies to the whole type, even
            // when a particular variant carries no active payload.
            if ((large_array || large_list) && e.order.empty() && !e.type.contains_reader() &&
                !e.type.contains_shared() && !e.type.contains_callable()) return large_sequence(e);
            std::vector<Slot> args;
            const bool bounded_index=(op==Op::Index || op==Op::GetIndex) &&
                (e.args[0].type.is_array() || view_of(e.args[0]));
            for (const auto& arg:e.args) {
                if (bounded_index && args.size()==1 && arg.kind==ExprKind::Literal)
                    args.push_back(unsigned_operand(arg));
                else args.push_back(argument_value(arg,args));
            }
            if (is_ordering(op) && e.args[0].type.is_tuple())
                return tuple_order(op,e.args[0].type,args[0],args[1],e.span);
            if ((e.kind==ExprKind::ParseFloat || e.kind==ExprKind::ParseInt) && args.size()==2) {
                // Both arguments have been evaluated once, in source order.
                // Reject a long field before scanning its spelling.
                auto text=temporary(state_.values.at(args[0]));
                auto length=operation(Op::ByteLength,Type::natural(64),{text},e.span);
                auto test=operation(Op::LessEqual,Type::boolean(),{length,args[1]},e.span);
                auto cond=reg(test);
                remove(test);
                auto yes=block_like(state_,e.span),no=block_like(state_,e.span);
                branch(cond,yes,no,e.span);
                state_=std::move(yes);
                auto result=operation(e.kind==ExprKind::ParseInt?Op::ParseInt:Op::ParseFloat,e.type,{args[0]},e.span);
                auto join=block_like(state_,e.span);
                jump(join,e.span);
                state_=std::move(no);
                remove(args[0]);
                auto error=Value::variant(e.type.type_arguments[1],2,{});
                auto failed=literal(Value::variant(e.type,1,{std::move(error)}),e.span);
                state_.values.emplace(result,state_.values.at(failed));
                remove(failed);
                jump(join,e.span);
                state_=std::move(join);
                return result;
            }
            if (e.kind==ExprKind::Index || e.kind==ExprKind::GetIndex) {
                if (auto view=view_of(e.args[0])) {
                    // Trap before translation so the diagnostic uses the relative index.
                    auto op=e.kind==ExprKind::Index?Op::CheckedViewIndex:Op::ViewIndex;
                    args[1]=operation(op,Type::natural(64),
                        {temporary(state_.values.at(view->begin)),temporary(state_.values.at(view->length)),args[1]},e.span);
                }
            }
            if (!e.order.empty()) {
                std::vector<Slot> ordered;
                ordered.reserve(args.size());
                for (auto i:e.order) ordered.push_back(args.at(i));
                args=std::move(ordered);
            }
            return operation(op, e.type,args,e.span,e.callee,e.index);
        }
        }
    }
    // An inferred set can be a subset of the enclosing error contract.
    // Project only the active cause and rebuild its destination variant.
    Slot remap_error(Slot payload,const Type& source,const Type& target,const Span& at) {
        std::optional<State> join;
        Slot result{};
        for (std::uint32_t i=0;i<source.type_arguments.size();++i) {
            std::optional<State> next;
            if (i+1<source.type_arguments.size()) {
                auto copy=temporary(state_.values.at(payload));
                auto test=operation(Op::IsVariant,Type::boolean(),{copy},at,{},i);
                auto condition=reg(test);
                remove(test);
                auto yes=block_like(state_,at);
                next=block_like(state_,at);
                branch(condition,yes,*next,at);
                state_=std::move(yes);
            }
            const auto& cause=source.type_arguments[i];
            auto selected=operation(Op::VariantProject,cause,{payload},at,{},0,i);
            if (cause!=target) {
                const auto& member=target.is_list()?target.elements[0]:target;
                if (cause!=member)
                    selected=operation(Op::MakeVariant,member,{selected},at,{},error_tag(member,cause).value());
                if (target.is_list()) selected=operation(Op::List,target,{selected},at);
            }
            if (!join) {
                result=selected;
                join=block_like(state_,at);
            } else {
                state_.values.emplace(result,state_.values.at(selected));
                remove(selected);
            }
            jump(*join,at);
            if (next) state_=std::move(*next);
        }
        state_=std::move(*join);
        return result;
    }
    Slot propagate(const Expression& e) {
        // Ok is tag 0, Some is tag 1. Both project the first field.
        const bool optional=!e.args[0].type.is_result();
        const unsigned success=optional?1:0;
        auto result=expr(e.args[0]);
        auto copy=temporary(state_.values.at(result));
        auto condition=operation(Op::IsVariant,Type::boolean(),{copy},e.span,{},success);
        auto cond=reg(condition); remove(condition);
        auto ok=block_like(state_,e.span),error=block_like(state_,e.span);
        branch(cond,ok,error,e.span);
        state_=std::move(error);
        const auto& result_type=local_exit_?input_.locals.at(local_exit_->result).type:input_.signature.result;
        if (optional) {
            remove(result);
            return_value(operation(Op::MakeVariant,result_type,{},e.span,{},0),e.span);
        } else {
            auto payload=operation(Op::VariantProject,e.args[0].type.type_arguments[1],{result},e.span,{},0,1);
            const auto& errors=result_type.type_arguments[1];
            const auto& source=e.args[0].type.type_arguments[1];
            if (errors!=source && inferred_errors(source)) payload=remap_error(payload,source,errors,e.span);
            else if (errors!=source) {
                const auto& target=errors.is_list()?errors.elements[0]:errors;
                if (e.index) payload=operation(Op::MakeVariant,target,{payload},e.span,{},*e.index);
                if (errors.is_list()) payload=operation(Op::List,errors,{payload},e.span);
            }
            auto returned=operation(Op::MakeVariant,result_type,{payload},e.span,{},1);
            return_value(returned,e.span);
        }
        state_=std::move(ok);
        return operation(Op::VariantProject,e.type,{result},e.span,{},0,success);
    }
    Slot conditional(const Expression& e) {
        Slot condition = expr(e.args[0]);
        auto cond = reg(condition);
        remove(condition);
        auto yes = block_like(state_,e.span);
        auto no = block_like(state_,e.span);
        branch(cond,yes,no,e.span);
        // Each path evaluates exactly its selected operand. A shared virtual
        // result slot is bound to one of the two independent results.
        state_ = std::move(yes);
        Slot selected = e.kind == ExprKind::Or ? literal(Value::boolean(true),e.span) : expr(e.args[1]);
        Slot result = temporary(state_.values.at(selected));
        remove(selected);
        State yes_end = std::move(state_);

        state_ = std::move(no);
        if (e.kind == ExprKind::And) selected = literal(Value::boolean(false),e.span);
        else selected = expr(e.args[e.kind == ExprKind::If ? 2 : 1]);
        state_.values.emplace(result,state_.values.at(selected));
        remove(selected);
        State no_end = std::move(state_);

        auto join = block_like(yes_end,e.span);
        state_ = std::move(yes_end);
        jump(join,e.span);
        state_ = std::move(no_end);
        jump(join,e.span);
        state_ = std::move(join);
        return result;
    }
    void sequence(const std::vector<Statement>& body) {
        for (const auto& stmt : body) {
            // Resolver already checked all code, including dead statements.
            if (!state_.open) break;
            statement(stmt);
        }
    }
    void enter_scope(const std::vector<Statement>& body,std::vector<Slot> extra={}) {
        // Compute the set once, not by repeatedly scanning a long body on
        // each early exit that shares the same lexical scope.
        cleanup_tick(body.empty()?input_.span:body.front().span,1+body.size());
        for (const auto& stmt:body) {
            if (stmt.scope_result) extra.push_back(*stmt.scope_result);
            if (stmt.kind==StmtKind::LocalBlock || stmt.kind==StmtKind::Val || stmt.kind==StmtKind::Var ||
                (stmt.kind==StmtKind::Match && (stmt.match_mode==MatchMode::Val || stmt.match_mode==MatchMode::Var))) {
                if (stmt.pattern) pattern_slots(*stmt.pattern,extra);
                else extra.push_back(*stmt.local);
            }
        }
        cleanup_.push_back({std::move(extra),{}});
    }
    void compact(const Span& span) {
        if (!state_.open) return;
        auto next=block_like(state_,span);
        jump(next,span);state_=std::move(next);
    }
    enum class StreamExit { Close, Retain, CloseParent };
    // A close error either updates the pending Result, or initiates a
    // return through only the outer frames. Never re-enter this cleanup.
    void fallible_close(const Statement& action,std::size_t index,std::optional<Slot> pending,bool normal) {
        const auto& meta=*action.fallible_cleanup;
        const auto& call=action.body.front().expressions.front();
        const auto& at=call.span;
        if (!pending && normal && meta.result) pending=*meta.result;
        auto closed=expr(call);
        auto is_ok=[&](Slot slot) {
            auto copy=temporary(state_.values.at(slot));
            auto test=operation(Op::IsVariant,Type::boolean(),{copy},at,{},0);
            auto condition=reg(test);
            remove(test);
            return condition;
        };
        auto condition=is_ok(closed);
        auto success=block_like(state_,at),failure=block_like(state_,at);
        branch(condition,success,failure,at);
        state_=std::move(failure);
        auto error=operation(Op::VariantProject,call.type.type_arguments[1],{closed},at,{},0,1);
        const auto& errors=meta.boundary.type_arguments[1];
        if (meta.error_variant) error=operation(Op::MakeVariant,errors.elements.at(0),{error},at,{},*meta.error_variant);
        if (!pending) {
            auto list=operation(Op::List,errors,{error},at);
            auto result=operation(Op::MakeVariant,meta.boundary,{list},at,{},1);
            return_value(result,at,{},index);
            state_=std::move(success);
            remove(closed);
            return;
        }
        auto slot=*pending;
        const auto type=slot_type(state_.values.at(slot));
        auto prior_ok=is_ok(slot);
        auto first=block_like(state_,at),additional=block_like(state_,at);
        branch(prior_ok,first,additional,at);
        state_=std::move(success);
        remove(closed);
        auto join=block_like(state_,at);
        jump(join,at);
        auto replace=[&](Slot list) {
            auto failed=operation(Op::MakeVariant,type,{list},at,{},1);
            state_.values.insert_or_assign(slot,state_.values.at(failed));
            remove(failed);
            jump(join,at);
        };
        state_=std::move(first);
        replace(operation(Op::List,errors,{error},at));
        state_=std::move(additional);
        auto previous=operation(Op::VariantProject,errors,{slot},at,{},0,1);
        replace(operation(Op::ListAppend,errors,{previous,error},at));
        state_=std::move(join);
    }
    // Each active scope has an append-only defer list. Within a frame
    // and destination the action count identifies the exact prefix.
    bool join_cleanup(const CleanupScope& frame,std::optional<BlockId> destination,
                      std::optional<Slot> result,const Span& at) {
        auto found=frame.exits.find(destination);
        if (found==frame.exits.end()) return false;
        const auto& saved=found->second;
        if (saved.actions!=frame.defers.size() || saved.result.has_value()!=result.has_value()) return false;
        const auto& target=saved.entry;
        if (target.values.size()!=state_.values.size()) return false;
        for (const auto& [slot,binding]:target.values) {
            auto current=state_.values.find(saved.result==slot?*result:slot);
            if (current==state_.values.end() || slot_type(current->second)!=slot_type(binding) ||
                (permanent_input(slot) && current->second.id!=binding.id)) return false;
        }
        // Only a return has a fresh result temporary. Loop edges keep
        // their exact slots, including the iterator and latch state.
        if (result) {
            auto node=state_.values.extract(*result);
            node.key()=*saved.result;
            state_.values.insert(std::move(node));
        }
        jump(target,at);
        return true;
    }
    void emit_cleanup(std::size_t index,const Span& span,bool release_locals=true,StreamExit action=StreamExit::Close,
                      std::optional<Slot> pending={},bool normal=true,std::optional<BlockId> destination={}) {
        if (cleanup_.at(index).stream && action!=StreamExit::Retain)
            remove(operation(action==StreamExit::CloseParent?Op::StreamEndParent:Op::StreamEnd,Type::unit(),{},span));
        if (cleanup_.at(index).defers.empty()) {
            if (release_locals) {
                cleanup_tick(span,1+cleanup_.at(index).locals.size());
                for (auto slot:cleanup_.at(index).locals) remove(slot);
            }
            return;
        }
        auto& frame=cleanup_.at(index);
        const bool share=!normal && release_locals && !local_exit_ && !frame.stream &&
            (destination || (pending && *pending>=input_.locals.size() && !input_.signature.result.contains_reader())) &&
            std::none_of(frame.defers.begin(),frame.defers.end(),
                [](const auto* stmt){return stmt->fallible_cleanup.has_value();});
        if (share && join_cleanup(frame,destination,pending,span)) return;
        ++cleanup_nesting_;
        cleanup_tick(span,1+frame.locals.size()+frame.defers.size());
        for (auto it=frame.defers.rbegin();it!=frame.defers.rend();++it) {
            if (!state_.open) break;
            cleanup_tick((*it)->span);
            compact((*it)->span);
            if (share && it==frame.defers.rbegin())
                frame.exits.insert_or_assign(destination,ExitCleanup{frame.defers.size(),pending,state_});
            if ((*it)->fallible_cleanup) fallible_close(**it,index,pending,normal);
            else scope((*it)->body);
        }
        if (release_locals) for (auto slot:frame.locals) remove(slot);
        compact(span);
        --cleanup_nesting_;
    }
    void unwind(std::size_t depth,const std::set<Slot>& keep,const Span& span,std::optional<Slot> owner={},
                std::optional<Slot> pending={},std::optional<std::size_t> cleanup_end={},
                std::optional<BlockId> destination={}) {
        auto end=cleanup_end.value_or(cleanup_.size());
        // With no registered actions the ordinary terminating edge/return
        // already discards the whole outgoing live set.
        bool active=false;
        for (std::size_t i=depth;i<end;++i) active|=cleanup_[i].stream || !cleanup_[i].defers.empty();
        if (!active) return;
        // Abandoned expression temporaries must not hold memory or
        // reservations across cleanup; snapshot return/loop target slots.
        for (auto it=state_.values.begin();it!=state_.values.end();) {
            // Hidden range coordinates are lexical bindings: a defer
            // may still index the view before that scope is released.
            bool transient=it->first>=input_.locals.size() || input_.locals[it->first].temporary;
            if (transient && !keep.contains(it->first)) it=state_.values.erase(it);
            else ++it;
        }
        ++cleanup_nesting_;
        cleanup_tick(span,1+state_.values.size());
        bool retained=false;
        for (auto i=end;i>depth && state_.open;--i) {
            const auto& frame=cleanup_[i-1];
            auto action=retained?StreamExit::CloseParent:StreamExit::Close;
            if (owner && frame.stream && std::find(frame.locals.begin(),frame.locals.end(),*owner)!=frame.locals.end()) {
                retained=true;
                action=StreamExit::Retain;
            }
            emit_cleanup(i-1,span,true,action,pending,false,destination);
        }
        if (owner && !retained) throw Diagnostic("E_HIR","reader owner has no active scope",span);
        --cleanup_nesting_;
    }
    void loop_exit(bool continuing,const Span& span) {
        const auto loop=loops_.back(); // cleanup may lower nested loops
        if (!continuing && !loop.exit)
            throw Diagnostic("E_HIR","unexpected break in loop without an exit",span);
        const auto& target=continuing?loop.header:*loop.exit;
        std::set<Slot> keep;
        for (const auto& [slot,_]:target.values) keep.insert(slot);
        unwind(loop.cleanup_depth,keep,span,{},{},{},target.block);
        if (state_.open) jump(target,span);
    }
    void scope(const std::vector<Statement>& body,std::vector<Slot> extra={},std::optional<LocalId> result={}) {
        enter_scope(body,std::move(extra));
        if (result) std::erase(cleanup_.back().locals,*result);
        sequence(body);
        if (state_.open) emit_cleanup(cleanup_.size()-1,body.empty()?input_.span:body.back().span);
        cleanup_.pop_back();
    }
    static void pattern_slots(const ResolvedPattern& p,std::vector<Slot>& slots) {
        if (p.local) slots.push_back(*p.local);
        for (const auto& child:p.elements) pattern_slots(child,slots);
    }
    bool bound(const ResolvedPattern& p) const {
        if (p.local) return true;
        for (const auto& child:p.elements) if (bound(child)) return true;
        return false;
    }
    void destructure(const ResolvedPattern& p,Slot value) {
        if (p.local) state_.values.insert_or_assign(*p.local,state_.values.at(value));
        for (std::uint32_t i=0;i<p.elements.size();++i) {
            const auto& child=p.elements[i];
            if (!bound(child)) continue;
            auto copy=temporary(state_.values.at(value));
            auto extracted=operation(Op::Project,child.type,{copy},child.span,{},i);
            destructure(child,extracted);
        }
        remove(value);
    }
    void if_statement(const Statement& s) {
        auto condition = expr(s.expressions[0]);
        Reg cond = reg(condition);
        remove(condition);
        auto yes = block_like(state_,s.span);
        auto no = block_like(state_,s.span);
        branch(cond,yes,no,s.span);
        state_ = std::move(yes);
        scope(s.body);
        State yes_end = std::move(state_);
        state_ = std::move(no);
        scope(s.alternate);
        State no_end = std::move(state_);
        if (!yes_end.open && !no_end.open) {
            state_ = std::move(no_end);
            return;
        }
        auto join = block_like(yes_end.open ? yes_end : no_end, s.span);
        if (yes_end.open) { state_ = std::move(yes_end); jump(join,s.span); }
        if (no_end.open) { state_ = std::move(no_end); jump(join,s.span); }
        state_ = std::move(join);
    }
    void while_statement(const Statement& s) {
        auto header = block_like(state_,s.span);
        // Keep the condition and body as separate steps even for literal
        // true, so the existing execution budget and trace stay consistent.
        std::optional<State> exit;
        if (!s.endless_while) exit=block_like(state_,s.span);
        jump(header,s.span);
        state_ = header;
        auto condition = expr(s.expressions[0]);
        Reg cond = reg(condition);
        remove(condition);
        auto body = block_like(state_,s.span);
        if (exit) branch(cond,body,*exit,s.span);
        else jump(body,s.span);
        loops_.push_back({std::move(header),exit,cleanup_.size()});
        state_ = std::move(body);
        scope(s.body);
        if (state_.open) jump(loops_.back().header,s.span);
        loops_.pop_back();
        if (exit) state_ = std::move(*exit);
    }
    struct Enumeration {
        std::vector<Slot> indices; // inner to outer
        Slot step{};
        bool persistent{};
        void discard(State& state) const {
            if (persistent || indices.empty()) return;
            for (auto index:indices) state.values.erase(index);
            state.values.erase(step);
        }
    };
    Enumeration enumeration(const Statement& s) {
        if (s.numbering) return {{s.numbering->first},s.numbering->second,true};
        Enumeration result;
        for (std::size_t i=1;i<s.expressions.size();++i)
            result.indices.push_back(expr(s.expressions[i]));
        if (!result.indices.empty())
            result.step=literal(Value::integer(Type::natural(64),llvm::APInt(64,0)),s.span);
        return result;
    }
    Slot numbered_item(const Statement& s,const Enumeration& counter,Slot item) {
        if (counter.indices.empty()) return item;
        // First item adds zero. Only increment once the source has produced
        // another item, so exhaustion or break at UInt64.max cannot overflow.
        auto type=Type::natural(64);
        std::vector<const Type*> layers;
        auto pair=&s.pattern->type;
        for (std::size_t i=0;i<counter.indices.size();++i) {
            layers.push_back(pair);
            pair=&pair->elements.at(1);
        }
        for (auto slot:counter.indices) {
            auto index=operation(Op::Add,type,{temporary(state_.values.at(slot)),
                temporary(state_.values.at(counter.step))},s.span);
            state_.values.insert_or_assign(slot,state_.values.at(index));
            item=operation(Op::Tuple,*layers.back(),{index,item},s.span);
            layers.pop_back();
        }
        auto one=literal(Value::integer(type,llvm::APInt(64,1)),s.span);
        state_.values.insert_or_assign(counter.step,state_.values.at(one));
        remove(one);
        return item;
    }
    void iterator_statement(const Statement& s) {
        // Input.next writes back the original local, including on EOF.
        // Iterator.next instead returns a successor for a hidden cursor.
        auto cursor=s.iterator_cursor;
        if (cursor) {
            auto initial=expr(s.expressions[0]);
            state_.values.insert_or_assign(*cursor,state_.values.at(initial));remove(initial);
        }
        auto counter=enumeration(s);
        auto outer=state_;
        if (cursor) outer.values.erase(*cursor);
        counter.discard(outer);
        auto exit=block_like(outer,s.span),header=block_like(state_,s.span);
        jump(header,s.span);state_=header;
        auto next=expr(*s.iterator_next);
        auto payload=s.iterator_next->type.type_arguments[0];
        auto tagged=operation(Op::IsVariant,Type::boolean(),
            {temporary(state_.values.at(next))},s.span,{},1);
        auto cond=reg(tagged);remove(tagged);
        // The old cursor is no longer needed, but its slot is restored
        // from the successor before taking the backedge.
        if (cursor) remove(*cursor);
        auto body=block_like(state_,s.span);
        branch(cond,body,exit,s.span);state_=body;
        auto item=operation(Op::VariantProject,payload,{next},s.span,{},0,1);
        if (cursor) {
            auto pair=item;
            item=operation(Op::Project,payload.elements[0],{temporary(state_.values.at(pair))},s.span,{},0);
            auto successor=operation(Op::Project,payload.elements[1],{pair},s.span,{},1);
            state_.values.insert_or_assign(*cursor,state_.values.at(successor));remove(successor);
        }
        destructure(*s.pattern,numbered_item(s,counter,item));
        loops_.push_back({header,exit,cleanup_.size()});
        std::vector<Slot> binders;pattern_slots(*s.pattern,binders);
        scope(s.body,std::move(binders));
        if (state_.open) jump(loops_.back().header,s.span);
        loops_.pop_back();state_=exit;
    }
    Slot stream_pull(bool lines,const Type& type,std::optional<Slot> limit,const Span& at,
                     std::optional<std::uint32_t> distance) {
        std::vector<Slot> args;
        if (limit && *limit<input_.locals.size() && input_.locals[*limit].type.is_reader())
            return operation(Op::ReaderNext,type,{temporary(state_.values.at(*limit))},at);
        if (lines && limit && *limit>=input_.locals.size())
            args.push_back(temporary(state_.values.at(*limit)));
        return operation(lines?Op::StreamLineNext:Op::StreamNext,type,args,at,{},distance);
    }
    void stream_statement(const Statement& s) {
        const auto& input=s.expressions[0];
        if (s.kind==StmtKind::Scope && input.type.is_reader()) {
            auto token=expr(input);
            state_.values.emplace(*s.local,state_.values.at(token));
            remove(token);
            cleanup_.push_back({{*s.local},{},true});
            scope(s.body,{},s.scope_result);
            if (state_.open) emit_cleanup(cleanup_.size()-1,s.span);
            cleanup_.pop_back();
            return;
        }
        std::vector<Slot> args;
        std::optional<Slot> line_limit;
        for (std::size_t i=0;i<input.args.size();++i) {
            auto slot=expr(input.args[i]);
            if (input.line_limit_arg==i) line_limit=slot;
            else args.push_back(slot);
        }
        // Preserve source evaluation order before placing size ahead of timeout.
        if (stdin_chunks(input.kind) && args.size()==2 && input.args[1].type==Type::natural(64))
            std::swap(args[0],args[1]);
        // The shared open operation checks a minimum request size. A line
        // reader works even with a one-byte value limit and buffers internally.
        if (!input.local && line_stream(input.kind)) {
            auto minimum=literal(Value::integer(Type::natural(64),llvm::APInt(64,1)),input.span);
            args.insert(args.begin()+(stdin_chunks(input.kind)?0:1),minimum);
        }
        auto counter=enumeration(s);
        if (!input.local) {
            remove(operation(stdin_chunks(input.kind)?Op::StdinBegin:Op::StreamBegin,Type::unit(),args,input.span));
            cleanup_.push_back({{},{},true});
        } else line_limit=input.local;
        if (s.kind==StmtKind::Scope) {
            std::vector<Slot> options;
            if (line_limit) options.push_back(*line_limit);
            auto token=operation(Op::StreamBind,input_.locals.at(*s.local).type,options,input.span,{},
                                 line_stream(input.kind)?2u:binary_chunks(input.kind)?0u:1u);
            state_.values.emplace(*s.local,state_.values.at(token));
            remove(token);
            cleanup_.back().locals.push_back(*s.local);
            scope(s.body,{},s.scope_result);
            if (state_.open) emit_cleanup(cleanup_.size()-1,s.span);
            cleanup_.pop_back();
            return;
        }
        auto exit=block_like(state_,s.span),header=block_like(state_,s.span);
        jump(header,s.span);state_=header;
        auto item_type=Type::result(binary_chunks(input.kind)?Type::bytes():Type::text(),Type::file_error());
        auto next=stream_pull(line_stream(input.kind),Type::option(item_type),line_limit,input.span,input.index);
        auto present=operation(Op::IsVariant,Type::boolean(),{temporary(state_.values.at(next))},input.span,{},1);
        auto cond=reg(present);remove(present);
        auto body=block_like(state_,s.span);
        branch(cond,body,exit,s.span);state_=body;
        auto item=operation(Op::VariantProject,item_type,{next},input.span,{},0,1);
        auto ok=operation(Op::IsVariant,Type::boolean(),{temporary(state_.values.at(item))},input.span,{},0);
        item=numbered_item(s,counter,item);
        auto shape=state_;shape.values.erase(item);
        auto latch=block_like(shape,s.span);
        destructure(*s.pattern,item);
        loops_.push_back({latch,exit,cleanup_.size()});
        std::vector<Slot> binders;pattern_slots(*s.pattern,binders);
        scope(s.body,std::move(binders));
        if (state_.open) jump(latch,s.span);
        loops_.pop_back();state_=latch;
        branch(reg(ok),header,exit,s.span);
        state_=exit;
        counter.discard(state_);
        if (input.local) return; // the enclosing with owns this reader
        if (line_limit) remove(*line_limit);
        emit_cleanup(cleanup_.size()-1,s.span);
        cleanup_.pop_back();
    }
    void for_statement(const Statement& s) {
        if (stream_chunks(s.expressions[0].kind)) {stream_statement(s);return;}
        if (s.iterator_next) {iterator_statement(s);return;}
        // Snapshot the whole value before introducing the binder. A var
        // reassignment or append in the body does not alter this traversal.
        auto source=expr(s.expressions[0]);
        const auto& type=s.expressions[0].type;
        auto counter=enumeration(s);
        if (type.is_array() && !type.extent) {
            // Source evaluation still happens; HIR checked the body, but
            // the statically empty storage cannot produce an element.
            counter.discard(state_);
            remove(source);return;
        }
        auto outer=state_;outer.values.erase(source);
        counter.discard(outer);
        auto exit=block_like(outer,s.span);
        auto u64=Type::natural(64);
        auto length_op=type.is_array()?Op::ArrayLength:type.is_list()?Op::ListLength:Op::ByteLength;
        auto view=view_of(s.expressions[0]);
        auto length=view?operation(Op::Add,u64,{temporary(state_.values.at(view->begin)),temporary(state_.values.at(view->length))},s.span):
            operation(length_op,u64,{temporary(state_.values.at(source))},s.span);
        auto cursor=view?temporary(state_.values.at(view->begin)):literal(Value::integer(u64,llvm::APInt(64,0)),s.span);
        auto header=block_like(state_,s.span);
        jump(header,s.span);state_=header;
        auto test=operation(Op::Less,Type::boolean(),
            {temporary(state_.values.at(cursor)),temporary(state_.values.at(length))},s.span);
        auto cond=reg(test);remove(test);
        auto body=block_like(state_,s.span);
        branch(cond,body,exit,s.span);state_=std::move(body);
        Slot item,next;
        if (type.is_text()) {
            // UTF-8 byte cursor, not scalar index: exactly one bounded
            // decode per scalar and no rescanning the preceding bytes.
            auto pair=operation(Op::TextNext,Type::tuple({Type::character(),u64}),
                {temporary(state_.values.at(source)),temporary(state_.values.at(cursor))},s.span);
            item=operation(Op::Project,Type::character(),{temporary(state_.values.at(pair))},s.span,{},0);
            next=operation(Op::Project,u64,{pair},s.span,{},1);
        } else {
            item=operation(Op::Index,type.sequence_element(),
                {temporary(state_.values.at(source)),temporary(state_.values.at(cursor))},s.span);
            auto one=literal(Value::integer(u64,llvm::APInt(64,1)),s.span);
            next=operation(Op::Add,u64,{temporary(state_.values.at(cursor)),one},s.span);
        }
        // Advance before executing the body so continue and normal
        // completion share the same backedge. Break drops hidden slots.
        state_.values.insert_or_assign(cursor,state_.values.at(next));remove(next);
        destructure(*s.pattern,numbered_item(s,counter,item));
        loops_.push_back({header,exit,cleanup_.size()});
        std::vector<Slot> binders;pattern_slots(*s.pattern,binders);
        scope(s.body,std::move(binders));
        if (state_.open) jump(loops_.back().header,s.span);
        loops_.pop_back();state_=std::move(exit);
    }
    struct PreparedStep {
        std::optional<std::uint32_t> field;
        std::optional<Slot> index; // normalized, checked exactly once
        std::optional<std::uint64_t> constant;
        Span span;
    };
    struct PreparedPlace {
        LocalId root;
        std::vector<PreparedStep> path;
        std::optional<Slot> leaf;
        Type type;
        Span span;
    };
    PreparedPlace prepare_place(const Place& place,bool read) {
        auto type=input_.locals.at(place.root).type;
        auto current=temporary(state_.values.at(place.root));
        PreparedPlace prepared{place.root,{}, {},type,place.span};
        for (std::size_t i=0;i<place.path.size();++i) {
            const auto& step=place.path[i];
            const bool project=i+1<place.path.size() || read;
            if (step.index) {
                auto supplied=type.is_array()?unsigned_operand(*step.index):expr(*step.index);
                auto checked=operation(Op::CheckIndex,Type::natural(64),{temporary(state_.values.at(current)),supplied},step.span);
                prepared.path.push_back({{},checked,literal_index(*step.index),step.span});
                Type child=type.sequence_element();
                if (project) current=operation(Op::Index,child,{current,temporary(state_.values.at(checked))},step.span);
                type=std::move(child);
            } else {
                prepared.path.push_back({step.field,{}, {},step.span});
                Type child=type.elements.at(*step.field);
                if (project) current=operation(Op::Project,child,{current},step.span,{},step.field);
                type=std::move(child);
            }
        }
        if (read) prepared.leaf=current;
        else remove(current);
        prepared.type=std::move(type);
        return prepared;
    }
    struct Update {PreparedPlace place;Slot value;};
    struct PendingWrite {Update* update;Slot active;};
    // Emit one loop per collection in the path tree, not one branch per
    // partition of the indices. Each iteration consumes all pending writes
    // to the first remaining row. Nested loops see only that row's writes,
    // so an index checked on one ragged list is never used on another.
    Slot grouped_writeback(Slot source,const Type& type,const std::vector<PendingWrite>& writes,
                           std::size_t depth,const Span& at) {
        auto copy=[&](Slot slot){return temporary(state_.values.at(slot));};
        auto set=[&](Slot slot,Slot value) {
            state_.values.insert_or_assign(slot,state_.values.at(value));
            remove(value);
        };
        auto flag=[&](bool value){return literal(Value::boolean(value),at);};
        auto when=[&](Slot active,auto body) {
            auto yes=block_like(state_,at),join=block_like(state_,at);
            branch(reg(active),yes,join,at);
            state_=std::move(yes);
            body();
            jump(join,at);
            state_=std::move(join);
        };
        std::vector<PendingWrite> children;
        for (auto write:writes) {
            if (write.update->place.path.size()==depth)
                when(write.active,[&]{set(source,copy(write.update->value));});
            else children.push_back(write);
        }
        if (children.empty()) return source;
        if (type.is_collection()) {
            auto index=[&](PendingWrite w){return *w.update->place.path[depth].index;};
            // If all writes initially share an activity flag, every equal
            // index is consumed in the same iteration. An already consumed
            // index can never match the next row. Nested ragged lists may
            // instead inherit a different mask for each write.
            const bool together=std::all_of(children.begin(),children.end(),[&](auto w) {
                return w.active==children.front().active;
            });
            for (auto& w:children) w.active=copy(w.active);
            auto header=block_like(state_,at);
            jump(header,at);
            state_=header;
            // Each true edge feeds the shared body directly. Only the false
            // edge continues the search for the first pending index.
            auto row=copy(index(children.front()));
            auto body=block_like(state_,at);
            remove(row);
            auto done=state_;
            for (auto w:children) done.values.erase(w.active);
            for (std::size_t i=0;i<children.size();++i) {
                auto w=children[i];
                auto skip=block_like(i+1==children.size()?done:state_,at);
                state_.values.emplace(row,state_.values.at(index(w)));
                branch(reg(w.active),body,skip,at);
                state_=std::move(skip);
            }
            auto exit=std::move(state_);
            state_=std::move(body);
            std::vector<PendingWrite> selected;
            for (auto w:children) {
                auto matches=[&]{return operation(Op::Equal,Type::boolean(),{copy(row),copy(index(w))},at);};
                if (together) {
                    auto match=matches();
                    // Toggle only matching flags, all of which are still set.
                    set(w.active,operation(Op::NotEqual,Type::boolean(),{copy(w.active),copy(match)},at));
                    selected.push_back({w.update,match});
                } else {
                    auto match=flag(false);
                    when(w.active,[&]{
                        set(match,matches());
                        set(w.active,operation(Op::Not,Type::boolean(),{copy(match)},at));
                    });
                    selected.push_back({w.update,match});
                }
            }
            auto child=operation(Op::Index,type.sequence_element(),{copy(source),copy(row)},at);
            auto value=grouped_writeback(child,type.elements[0],selected,depth+1,at);
            set(source,operation(Op::ReplaceIndex,type,{source,row,value},at));
            jump(header,at);
            state_=std::move(exit);
            return source;
        }
        std::map<std::uint32_t,std::vector<PendingWrite>> fields;
        for (auto w:children) fields[*w.update->place.path[depth].field].push_back(w);
        std::vector<Slot> values;
        for (std::uint32_t field=0;field<type.elements.size();++field) {
            auto value=operation(Op::Project,type.elements[field],{copy(source)},at,{},field);
            if (auto it=fields.find(field);it!=fields.end())
                value=grouped_writeback(value,type.elements[field],it->second,depth+1,at);
            values.push_back(value);
        }
        remove(source);
        return operation(Op::Product,type,values,at);
    }
    // Reconstruct from the *current* root, not a frozen pre-RHS parent.
    // A nested call may have modified a proven disjoint sibling. Group
    // sibling writes before validating the enclosing nominal invariant.
    Slot rebuild(Slot source,const Type& type,const std::vector<Update*>& changes,std::size_t depth,const Span& span) {
        if (changes.front()->place.path.size()==depth) {
            remove(source);return changes.front()->value;
        }
        if (type.is_collection()) {
            std::vector<std::vector<Update*>> groups;
            for (auto* change:changes) {
                auto constant=change->place.path[depth].constant;
                auto at=constant?std::find_if(groups.begin(),groups.end(),[&](const auto& group) {
                    return group.front()->place.path[depth].constant==constant;
                }):groups.end();
                if (at==groups.end()) groups.push_back({change});else at->push_back(change);
            }
            auto apply=[&](Slot source,const std::vector<Update*>& group) {
                auto& step=group.front()->place.path[depth];
                Slot value;
                if (group.size()==1 && group.front()->place.path.size()==depth+1) value=group.front()->value;
                else {
                    auto child=operation(Op::Index,type.sequence_element(),
                       {temporary(state_.values.at(source)),temporary(state_.values.at(*step.index))},step.span);
                    value=rebuild(child,type.sequence_element(),group,depth+1,span);
                }
                source=operation(Op::ReplaceIndex,type,{source,*step.index,value},step.span);
                for (std::size_t i=1;i<group.size();++i) remove(*group[i]->place.path[depth].index);
                return source;
            };
            if (changes.size()>2 && groups.size()>1 &&
                std::any_of(changes.begin(),changes.end(),[&](auto* c){return !c->place.path[depth].constant;}) &&
                needs_joint_writeback(type)) {
                auto active=literal(Value::boolean(true),span);
                std::vector<PendingWrite> writes;
                for (auto* change:changes) writes.push_back({change,active});
                auto result=grouped_writeback(source,type,writes,depth,span);
                remove(active);
                for (auto* change:changes) {
                    remove(change->value);
                    for (auto i=depth;i<change->place.path.size();++i)
                        if (auto index=change->place.path[i].index) remove(*index);
                }
                return result;
            }
            // Keep the small two-write case loop-free.
            // Compare captured, bounds-checked indices, never their expressions.
            if (groups.size()==2 && changes.size()==2 &&
                (!changes[0]->place.path[depth].constant || !changes[1]->place.path[depth].constant) &&
                needs_joint_writeback(type)) {
                auto index=[&](Update* change) {
                    return temporary(state_.values.at(*change->place.path[depth].index));
                };
                auto equal=operation(Op::Equal,Type::boolean(),{index(changes[0]),index(changes[1])},span);
                auto cond=reg(equal);
                remove(equal);
                auto same=block_like(state_,span),apart=block_like(state_,span);
                branch(cond,same,apart,span);
                state_=std::move(same);
                auto result=apply(source,changes);
                auto join=block_like(state_,span);
                jump(join,span);
                state_=std::move(apart);
                auto separate=apply(apply(source,groups[0]),groups[1]);
                state_.values.emplace(result,state_.values.at(separate));
                remove(separate);
                jump(join,span);
                state_=std::move(join);
                return result;
            }
            for (const auto& group:groups) source=apply(source,group);
            return source;
        }
        std::map<std::uint32_t,std::vector<Update*>> fields;
        for (auto* change:changes) fields[*change->place.path[depth].field].push_back(change);
        auto replacement=[&](const std::vector<Update*>& group,std::uint32_t field) {
            if (group.size()==1 && group.front()->place.path.size()==depth+1) return group.front()->value;
            auto child=operation(Op::Project,type.elements[field],{temporary(state_.values.at(source))},span,{},field);
            return rebuild(child,type.elements[field],group,depth+1,span);
        };
        if (fields.size()==1) {
            auto& [field,group]=*fields.begin();
            const auto& at=group.front()->place.path[depth].span;
            if (type.elements[field].is_list() && has_list_payload(type)) {
                // Capture metadata from the current root after RHS evaluation.
                // Project the list last so its owner can move into ReplaceIndex.
                auto values=list_metadata(source,type,field,span);
                values[field]=replacement(group,field);
                remove(source);
                return operation(Op::Product,type,values,at);
            }
            auto value=replacement(group,field);
            return operation(Op::ReplaceField,type,{source,value},at,{},field);
        }
        std::vector<Slot> values;
        for (std::uint32_t field=0;field<type.elements.size();++field) {
            auto at=fields.find(field);
            values.push_back(at!=fields.end()?replacement(at->second,field):
                operation(Op::Project,type.elements[field],{temporary(state_.values.at(source))},span,{},field));
        }
        remove(source);
        return operation(Op::Product,type,values,span);
    }
    void write_back(std::vector<Update>& changes,const Span& span) {
        std::map<LocalId,std::vector<Update*>> roots;
        for (auto& change:changes) roots[change.place.root].push_back(&change);
        for (auto& [root,group]:roots) {
            auto value=rebuild(temporary(state_.values.at(root)),input_.locals.at(root).type,group,0,span);
            state_.values.insert_or_assign(root,state_.values.at(value));remove(value);
        }
    }
    LocalId range_owner(const Expression& arg) const {
        if (arg.kind==ExprKind::Construct && arg.args.size()==3 && arg.args[0].local)
            return *arg.args[0].local;
        if (arg.kind==ExprKind::Name)
            for (auto [carrier,owner]:input_.range_parameters)
                if (arg.local==carrier) return owner;
        throw Diagnostic("E_HIR","missing borrowed byte range owner",arg.span);
    }
    void append_bounds(const Expression& arg,std::vector<Slot>& args) {
        const auto& view=input_.locals.at(range_owner(arg)).view.value();
        for (auto slot:{view.begin,view.length}) args.push_back(temporary(state_.values.at(slot)));
    }
    Slot argument_value(const Expression& arg,const std::vector<Slot>& evaluated,const Expression* call=nullptr) {
        if (arg.initializer_inputs.empty()) return expr(arg);
        // Borrow earlier slots, including evaluated defaults. Re-emitting a
        // source expression here would repeat its side effects.
        std::vector<Slot> inputs;
        for (auto index:arg.initializer_inputs)
            inputs.push_back(temporary(state_.values.at(evaluated.at(index))));
        // Default initializers also receive borrowed dependencies directly.
        if (call) for (auto index:arg.initializer_inputs)
            if (is_byte_range(call->args.at(index).type)) append_bounds(call->args[index],inputs);
        return operation(Op::Call,arg.type,inputs,arg.span,arg.callee);
    }
    Slot call(const Expression& e) {
        stack_.check();
        std::vector<Slot> evaluated;
        std::vector<std::optional<PreparedPlace>> places(e.args.size());
        bool mutates=false;
        for (std::size_t i=0;i<e.args.size();++i) {
            if (e.mode(i)==ParameterMode::Inout) {
                mutates=true;
                auto place=expression_place(e.args[i]);
                auto prepared=prepare_place(*place,true);
                evaluated.push_back(*prepared.leaf);
                places[i]=std::move(prepared);
            } else if (is_byte_range(e.args[i].type))
                evaluated.push_back(temporary(state_.values.at(range_owner(e.args[i]))));
            else evaluated.push_back(argument_value(e.args[i],evaluated,&e));
        }
        std::vector<Slot> args;
        std::vector<std::size_t> order;
        if (e.order.empty()) {for (std::size_t i=0;i<evaluated.size();++i) order.push_back(i);}
        else order.assign(e.order.begin(),e.order.end());
        for (auto i:order) args.push_back(evaluated[i]);
        // Bounds are immutable locals. Read them in formal order even when
        // named arguments were evaluated in a different order.
        for (auto i:order) if (is_byte_range(e.args[i].type)) append_bounds(e.args[i],args);
        auto invoke=[&](Type type) {
            auto value=operation(e.kind==ExprKind::IndirectCall?Op::CallIndirect:Op::Call,std::move(type),args,e.span,e.callee);
            auto& inst=output_.blocks.at(state_.block).instructions.back();
            const auto first=order.begin()+call_argument_offset(inst.op);
            inst.multiple_lists=std::count_if(first,order.end(),[&](auto i){return e.args[i].type.is_list();})>1;
            if (inst.multiple_lists || std::any_of(first,order.end(),[&](auto i){return e.args[i].type.is_integer();})) {
                inst.argument_sites.reserve(order.end()-first);
                for (auto it=first;it!=order.end();++it) inst.argument_sites.push_back(e.args[*it].span);
            }
            // Value parameters already own their input. Reuse an existing owner
            // only if the liveness pass proves this occurrence is the last one.
            for (std::uint32_t position=call_argument_offset(inst.op);position<order.size();++position) {
                auto source=order[position];
                auto mode=e.mode(source);
                const auto& t=e.args[source].type;
                if (mode==ParameterMode::Take || owned_inout(mode,t) || (mode==ParameterMode::Value && !t.contains_reader() &&
                    (t.blob_leaves() || t.bigint_leaves() || t.list_leaves()))) {
                    inst.transferred.push_back(position);has_call_transfer_=true;
                }
            }
            return value;
        };
        if (!mutates) return invoke(e.type);
        std::vector<Type> types{e.type};
        for (auto i:order) if (places[i]) types.push_back(places[i]->type);
        // A post-call ReplaceField would keep the entire parent alive during
        // mutation. Save only untouched siblings, after all argument effects.
        std::map<LocalId,std::vector<const PreparedPlace*>> groups;
        for (const auto& place:places) if (place && !place->path.empty())
            groups[place->root].push_back(&*place);
        std::map<LocalId,std::vector<Slot>> siblings;
        for (const auto& [root,group]:groups) {
            const auto& type=input_.locals.at(root).type;
            if (!type.is_named_product() || !owned_inout(ParameterMode::Inout,type)) continue;
            std::vector<bool> changed(type.elements.size());
            bool direct=true, transferable=false;
            for (const auto* place:group) {
                if (place->path.size()!=1 || !place->path.front().field) { direct=false; break; }
                changed[*place->path.front().field]=true;
                transferable|=list_carrier(place->type);
            }
            if (!direct || !transferable) continue;
            auto& saved=siblings[root];
            saved.resize(type.elements.size());
            for (std::uint32_t j=0;j<saved.size();++j) if (!changed[j])
                saved[j]=operation(Op::Project,type.elements[j],{temporary(state_.values.at(root))},e.span,{},j);
        }
        auto output=invoke(Type::tuple(std::move(types)));
        std::vector<Update> updates;
        std::uint32_t field=1;
        for (auto i:order) if (places[i]) {
            auto value=operation(Op::Project,places[i]->type,{temporary(state_.values.at(output))},e.span,{},field++);
            auto saved=siblings.find(places[i]->root);
            if (saved!=siblings.end()) saved->second[*places[i]->path.front().field]=value;
            else updates.push_back({std::move(*places[i]),value});
        }
        for (auto& [root,fields]:siblings) {
            const auto& group=groups.at(root);
            const auto& at=group.size()==1 ? group.front()->path.front().span : e.span;
            auto rebuilt=operation(Op::Product,input_.locals.at(root).type,fields,at);
            state_.values.insert_or_assign(root,state_.values.at(rebuilt));
            remove(rebuilt);
        }
        write_back(updates,e.span);
        return operation(Op::Project,e.type,{output},e.span,{},0);
    }
    void assign_place(const Statement& s) {
        auto compound=compound_operation(s.kind);
        if (!compound && s.target_path.empty()) {
            auto rhs=expr(s.expressions[0]);
            state_.values.insert_or_assign(*s.local,state_.values.at(rhs));remove(rhs);
            return;
        }
        auto prepared=prepare_place(statement_place(s),compound.has_value());
        const auto& rhs=s.expressions[0];
        Slot value;
        if (compound && literal_arithmetic(*compound,prepared.type,rhs))
            value=arithmetic_constant(*compound,*prepared.leaf,rhs,s.span);
        else {
            value=compound?binary_rhs(*compound,prepared.type,rhs):expr(rhs);
            if (compound) value=compound_value(*compound,prepared.type,*prepared.leaf,value,s.span);
        }
        std::vector<Update> updates{{std::move(prepared),value}};
        write_back(updates,s.span);
    }
    void test_pattern(Slot condition,const State& failure,const Span& span) {
        auto cond=reg(condition);
        remove(condition);
        auto success=block_like(state_,span);
        branch(cond,success,failure,span);
        state_=std::move(success);
    }
    void match_pattern(const TypedPattern& p,Slot subject,const State& failure,const ViewBounds* view=nullptr) {
        using K=PatternKind;
        if (p.kind==K::Wildcard || p.discard_all_tags) return;
        if (p.kind==K::Capture) {
            state_.values.insert_or_assign(*p.local,state_.values.at(subject));
            return;
        }
        if (p.kind==K::Literal || p.kind==K::Value) {
            auto copy=temporary(state_.values.at(subject));
            if (p.kind==K::Literal && (p.literal->type.is_blob() || p.literal->type.is_big_integer())) {
                auto result=operation(Op::Equal,Type::boolean(),{copy},p.span);
                output_.blocks.at(state_.block).instructions.back().literal=p.literal;
                test_pattern(result,failure,p.span);
                return;
            }
            auto expected=p.kind==K::Literal?literal(*p.literal,p.span):temporary(state_.values.at(*p.local));
            test_pattern(operation(Op::Equal,Type::boolean(),{copy,expected},p.span),failure,p.span);
            return;
        }
        if (p.kind==K::Alternative) {
            std::optional<State> join;
            for (std::size_t i=0;i<p.children.size();++i) {
                auto next=i+1<p.children.size()?block_like(state_,p.children[i].span):failure;
                match_pattern(p.children[i],subject,next,view);
                if (!join) join=block_like(state_,p.span);
                jump(*join,p.span);
                if (i+1<p.children.size()) state_=std::move(next);
            }
            state_=std::move(*join);
            return;
        }
        if (p.kind==K::Sequence) {
            const auto u64=Type::natural(64);
            auto number=[&](std::size_t n){return literal(Value::integer(u64,llvm::APInt(64,n)),p.span);};
            auto copy=[&](Slot slot){return temporary(state_.values.at(slot));};
            auto length=view?copy(view->length):operation(p.type.is_array()?Op::ArrayLength:Op::ListLength,u64,{copy(subject)},p.span);
            // The length guard below proves that all relative positions,
            // including the start of an empty rest, fit in the parent.
            auto absolute=[&](Slot offset) {
                return view?operation(Op::Add,u64,{copy(view->begin),offset},p.span):offset;
            };
            test_pattern(operation(p.gap?Op::GreaterEqual:Op::Equal,Type::boolean(),
                                   {copy(length),number(p.children.size())},p.span),failure,p.span);
            for (std::size_t i=0;i<p.children.size();++i) {
                const auto& child=p.children[i];
                if (child.kind==K::Wildcard || child.discard_all_tags) continue;
                auto index=p.gap && i>=*p.gap?
                    operation(Op::Sub,u64,{copy(length),number(p.children.size()-i)},child.span):number(i);
                auto value=operation(Op::Index,child.type,{copy(subject),absolute(index)},child.span);
                match_pattern(child,value,failure);
                remove(value);
            }
            if (p.local) {
                const auto& bounds=*input_.locals.at(*p.local).view;
                auto start=absolute(number(*p.gap));
                auto size=operation(Op::Sub,u64,{copy(length),number(p.children.size())},p.span);
                state_.values.insert_or_assign(*p.local,state_.values.at(subject));
                state_.values.insert_or_assign(bounds.begin,state_.values.at(start));
                state_.values.insert_or_assign(bounds.length,state_.values.at(size));
                remove(start);remove(size);
            }
            remove(length);
            return;
        }
        if (p.kind==K::Constructor) {
            auto copy=temporary(state_.values.at(subject));
            test_pattern(operation(Op::IsVariant,Type::boolean(),{copy},p.span,{},p.variant),failure,p.span);
        }
        for (std::size_t i=0;i<p.children.size();++i) {
            const auto& child=p.children[i];
            if (child.kind==K::Wildcard || child.discard_all_tags) continue;
            auto copy=temporary(state_.values.at(subject));
            auto value=operation(p.kind==K::Constructor?Op::VariantProject:Op::Project,child.type,{copy},child.span,{},p.indices[i],p.variant);
            match_pattern(child,value,failure);
            remove(value);
        }
    }
    void match_statement(const Statement& s) {
        // Check the destination before evaluating the subject. Checked index
        // slots flow through guards and arms until a normal path reaches the join.
        std::optional<PreparedPlace> destination;
        if (s.match_compound || !s.target_path.empty())
            destination=prepare_place(statement_place(s),s.match_compound.has_value());
        auto subject=expr(s.expressions[0]);
        bool retain=s.match_mode==MatchMode::Val || s.match_mode==MatchMode::Var ||
                    s.match_mode==MatchMode::Assign || s.match_mode==MatchMode::Assert;
        if (next_slot_==std::numeric_limits<Slot>::max()) throw Diagnostic("E_LIMIT","too many lowering slots",s.span);
        auto result_slot=next_slot_++;
        std::vector<State> normal;
        for (const auto& arm:s.cases) {
            auto failure=block_like(state_,arm.span);
            match_pattern(arm.pattern,subject,failure,view_of(s.expressions[0]));
            // Tentative captures belong to the arm even during its guard.
            // A guard '?' must release these before outer defer actions.
            std::vector<Slot> captures(arm.captures.begin(),arm.captures.end());
            // The stream frame encloses the arm so defers still see the reader.
            const bool owns=arm.pattern.type.is_reader_wrapper() && arm.pattern.variant==arm.pattern.type.reader_tag();
            if (owns) {
                cleanup_.push_back({{},{},true});
                if (auto local=arm.pattern.children.at(0).local)
                    cleanup_.back().locals.push_back(*local);
            }
            enter_scope(arm.body,std::move(captures));
            if (arm.guard) test_pattern(expr(*arm.guard),failure,arm.guard->span);
            sequence(arm.body);
            if (state_.open && arm.value) {
                auto value=expr(*arm.value);
                if (s.match_mode==MatchMode::Return) return_value(value,arm.value->span);
                else if (retain) state_.values.emplace(result_slot,state_.values.at(value));
                remove(value);
            }
            if (state_.open) emit_cleanup(cleanup_.size()-1,arm.span);
            cleanup_.pop_back();
            if (owns) {
                if (state_.open) emit_cleanup(cleanup_.size()-1,arm.span);
                cleanup_.pop_back();
            }
            remove(subject);
            if (state_.open) normal.push_back(std::move(state_));
            state_=std::move(failure);
        }
        remove(subject);
        if (s.exhaustive) finish({ExitKind::MatchFailure,{}, {},s.span});
        else normal.push_back(std::move(state_));
        if (normal.empty()) return;
        auto join=block_like(normal[0],s.span);
        for (auto& end:normal) { state_=std::move(end); jump(join,s.span); }
        state_=std::move(join);
        if (s.match_mode==MatchMode::Assert) {
            // Assert once, after the selected arm's cleanup and result join.
            remove(operation(Op::Assert,Type::unit(),{result_slot},s.span));
        } else if (retain) {
            if (destination) {
                auto value=result_slot;
                if (s.match_compound)
                    value=compound_value(*s.match_compound,destination->type,*destination->leaf,result_slot,s.span);
                std::vector<Update> changes{{std::move(*destination),value}};
                write_back(changes,s.span);
            } else if (s.pattern) destructure(*s.pattern,result_slot);
            else { state_.values.insert_or_assign(*s.local,state_.values.at(result_slot)); remove(result_slot); }
        }
    }
    void statement(const Statement& s) {
        stack_.check();
        cleanup_tick(s.span);
        if (s.kind==StmtKind::Match) { match_statement(s); return; }
        if (s.kind==StmtKind::For) {for_statement(s);return;}
        if (s.pattern) { destructure(*s.pattern,expr(s.expressions[0])); return; }
        if (s.kind==StmtKind::Assign || compound_operation(s.kind)) {assign_place(s);return;}
        switch (s.kind) {
        case StmtKind::Val: case StmtKind::Var: {
            auto rhs=expr(s.expressions[0]);
            state_.values.insert_or_assign(*s.local,state_.values.at(rhs));
            remove(rhs);break;
        }
        case StmtKind::Assign: case StmtKind::AddAssign: case StmtKind::SubAssign: case StmtKind::MulAssign: case StmtKind::PowerAssign:
        case StmtKind::FloatDivAssign: case StmtKind::FloorDivAssign: case StmtKind::ModAssign: case StmtKind::BitAndAssign:
        case StmtKind::BitOrAssign: case StmtKind::BitXorAssign: case StmtKind::ShlAssign: case StmtKind::ShrAssign:
            throw Diagnostic("E_INTERNAL","unexpected assignment lowering dispatch",s.span);
        case StmtKind::Return: {
            auto value = s.expressions.empty() ? literal(Value::unit(),s.span) : expr(s.expressions[0]);
            std::optional<Slot> owner;
            if (!s.expressions.empty()) {
                const auto& e=s.expressions[0];
                if (e.type.is_reader()) owner=e.local;
                if (e.type.is_reader_wrapper() && e.kind==ExprKind::VariantConstruct && e.index==e.type.reader_tag())
                    owner=e.args.at(0).local;
            }
            return_value(value,s.span,owner);
            break;
        }
        case StmtKind::If: if_statement(s); break;
        case StmtKind::While: while_statement(s); break;
        case StmtKind::LocalBlock: local_block(s); break;
        case StmtKind::Scope:
            if (s.local) stream_statement(s);
            else scope(s.body,{},s.scope_result);
            break;
        case StmtKind::Defer: cleanup_.back().defers.push_back(&s); break;
        case StmtKind::Break: loop_exit(false,s.span); break;
        case StmtKind::Continue: loop_exit(true,s.span); break;
        case StmtKind::Assert: check(Op::Assert,s.expressions[0],s.span,s.diagnostic); break;
        case StmtKind::Evaluate: case StmtKind::Ignore:
            // A discarded removal still checks its index but needs no extra
            // owner for the removed element.
            if (s.expressions[0].kind==ExprKind::ListAppendInout || s.expressions[0].kind==ExprKind::ListInsertInout ||
                s.expressions[0].kind==ExprKind::ListRemoveInout) resize_list_inout(s.expressions[0]);
            else remove(expr(s.expressions[0]));
            break;
        case StmtKind::Match: case StmtKind::For: throw Diagnostic("E_INTERNAL","unexpected statement lowering dispatch",s.span);
        }
    }
};
} // namespace
Function lower(const ResolvedFunction& f,std::size_t cleanup_expansion) {
    return compiler_stack::run([&]{return Lowering(f,cleanup_expansion).run();});
}
void lower_bundle(const ResolvedFunction& f,std::vector<Function>& output,std::size_t cleanup_expansion) {
    output.push_back(lower(f,cleanup_expansion));
    for (const auto& nested:f.nested) lower_bundle(nested,output,cleanup_expansion);
}
} // namespace lang::hir
