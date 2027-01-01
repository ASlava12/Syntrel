#include "data_cost.hpp"
#include "lang/decimal.hpp"
#include "lang/tcp.hpp"
#include "inferred_errors.hpp"
#include "lang/call_trace.hpp"
#include "iteration_site.hpp"
#include "lang/interpreter.hpp"
#include "lang/native_status.hpp"
#include "task_reads.hpp"
#include "lang/files.hpp"
#include "lang/task_runtime.h"
#include <tuple>
#include <exception>
#include "lang/child_process.hpp"
#include "lang/console_runtime.h"
#include "lang/numeric.hpp"
#include "lang/utf8.hpp"
#include "lang/sequence.hpp"
#include "lang/json_string.hpp"
#include <algorithm>
#include <deque>
#include <limits>
#include <new>
#include <unordered_map>

namespace lang {
namespace detail {
// Only the interpreter may extend storage, after MIR ownership verification.
// Value::list allocates a non-const ListStorage behind a read-only handle.
class ListWriter {
public:
    static ListStorage& unique(Value& list) {
        if (list.list_storage.use_count()!=1)
            throw Diagnostic("E_INTERNAL","exclusive list update has shared backing");
        return const_cast<ListStorage&>(*list.list_storage);
    }
    static bool written(const Value& list,const std::shared_ptr<const void>& domain) {
        return list.list_storage->write_domain_==domain;
    }
    static void mark_written(Value& list,const std::shared_ptr<const void>& domain) {
        unique(list).write_domain_=domain;
    }
    static void extend(Value& list,std::span<const Value> items,std::size_t slot) {
        auto& storage=unique(list);
        auto& values=storage.values_;
        auto& total=storage.resources_;
        values.insert(values.end(),items.begin(),items.end());
        for (const auto& item:items) {
            auto child=item.resources();
            child.list+=slot;
            total+=child;
        }
        total.max_list=std::max(total.max_list,values.size());
    }
    static void insert(Value& list,std::size_t index,const Value& item,std::size_t slot) {
        auto& storage=unique(list);
        auto& values=storage.values_;
        values.insert(values.begin()+index,item);
        auto child=item.resources();
        child.list+=slot;
        storage.resources_+=child;
        storage.resources_.max_list=std::max(storage.resources_.max_list,values.size());
        storage.summary_.indexed=std::min(storage.summary_.indexed,index);
    }
    static void erase(Value& list,std::size_t index) {
        auto& storage=unique(list);
        auto& values=storage.values_;
        const auto count=values.size();
        values.erase(values.begin()+index);
        auto& summary=storage.summary_;
        summary.indexed=std::min(summary.indexed,index);
        // Repair the old extent with an empty last slot, including when
        // removal empties a chunk. Future appends start at the new length.
        auto& total=storage.resources_;
        total=summary.replace(count,index,[&](auto i){
            return i<values.size()?values[i].resources():ValueResources{};
        });
        summary.indexed=values.size();
        total.list+=list_base_charge(storage.element_,values.size());
        total.max_list=std::max(total.max_list,values.size());
        ValueResources header{};header.wire_bytes=8;total+=header;
    }
    static void replace(Value& list,std::size_t index,const Value& item) {
        auto& storage=unique(list);
        auto& values=storage.values_;
        auto& total=storage.resources_;
        auto old=values[index].resources(),next=item.resources();
        values[index]=item;
        if (!storage.summary_.nodes.empty() || total.wire_bytes==SIZE_MAX ||
            (old.max_bits==total.max_bits && next.max_bits<old.max_bits) ||
            (old.max_blob==total.max_blob && next.max_blob<old.max_blob) ||
            (old.max_list==total.max_list && next.max_list<old.max_list)) {
            total=storage.summary_.replace(values.size(),index,[&](auto i){return values[i].resources();});
            total.list+=list_base_charge(storage.element_,values.size());
            total.max_list=std::max(total.max_list,values.size());
            ValueResources header{};header.wire_bytes=8;total+=header;
        } else {
            total.list-=old.list;total.blob-=old.blob;total.bigint-=old.bigint;
            total.wire_bytes-=old.wire_bytes;
            total+=next;
        }
    }
};
}
namespace {
std::optional<uint32_t> timeout_value(const Value& value) {
    if (!value.type.is_sum()) return value.bits.getZExtValue();
    if (value.bits.isZero()) return std::nullopt;
    return value.elements[0].bits.getZExtValue();
}
struct Charge {
    std::size_t bigint{},blob{},list{};
    Charge& operator+=(Charge x) {auto add=[](auto a,auto b){return b>SIZE_MAX-a?SIZE_MAX:a+b;};bigint=add(bigint,x.bigint);blob=add(blob,x.blob);list=add(list,x.list);return *this;}
    Charge& operator-=(Charge x) {bigint-=x.bigint;blob-=x.blob;list-=x.list;return *this;}
    friend Charge operator-(Charge a,Charge b) {return a-=b;}
};
struct RegisterValue {
    Value value;
    Charge charge;
    const Value* loan{};
    bool local_list{};
    const Value& get() const {return loan?*loan:value;}
};
using Registers = std::unordered_map<Reg, RegisterValue>;
struct CodeContext {
    const VerifiedModule* current;
    const CellModules* retained;
    std::uint32_t slot;
    bool constant{};
    const VerifiedModule& resolve(std::uint32_t id) const {
        if (id==slot) return *current;
        if (retained) {
            auto it=retained->find(id);
            if (it!=retained->end()) return *it->second;
        }
        throw Diagnostic("E_REPL_STATE","missing module for function value");
    }
};
bool library_site(const Span& span) {
    return span.file.starts_with("<std.") || span.file==detail::iteration_file;
}
struct Frame {
    const Function* function;
    BlockId block{};
    std::size_t pc{};
    Registers locals;
    std::optional<Reg> destination;
    Charge retained{};
    std::uint32_t slot{};
    std::size_t release_index{};
    const Span* cost_caller{};
    const Frame* parent{}; // active frames live in a deque
    const Instruction* incoming{};
    const Span* origin(std::size_t arg,std::size_t depth=detail::cost_call_depth,bool argument_only=false) const {
        auto* frame=this;
        for (std::size_t i=1;i<depth && frame->parent && frame->incoming;++i) {
            auto* outer=frame->parent;
            auto next=detail::forwarded_parameter(*outer->function,*frame->incoming,arg);
            if (!outer->incoming || !next) break;
            arg=next;
            frame=outer;
        }
        if (argument_only && (!frame->incoming || !frame->incoming->multiple_lists || arg>frame->incoming->argument_sites.size())) return nullptr;
        if (frame->incoming) return &frame->incoming->argument_site(arg);
        return frame->cost_caller;
    }
    Charge root_loans{}; // host-owned inputs kept alive through root return
};
Charge charge(const Value& value) {
    auto r=value.resources();
    return {r.bigint,r.blob,r.list};
}
struct Budget {
    unsigned bits;
    std::size_t blob_bytes,list_elements,list_work;
    [[noreturn]] void deny_blob(std::uint64_t needed,const Span& at,bool minimum=false) const {
        throw Diagnostic("E_LIMIT","Text/Bytes value exceeds byte budget",at,
                         {{detail::blob_detail(needed,blob_bytes,minimum),at,RelatedSpan::Kind::RuntimeDetail}});
    }
    Charge limit,used{};
    ExecutionMetrics* metrics;
    DataCosts* costs;
    bool trace_calls{};
    const Span* cost_caller{};
    // Only populated for profiled operations. Analyze each function or
    // update once even if a hot loop records the same operation repeatedly.
    std::unordered_map<const Function*,detail::ListOwners> profile_owners{};
    std::unordered_map<const Instruction*,std::vector<RelatedSpan>> profile_reads{};
    void record(const Span& at,std::string_view operation,std::string_view mode,std::size_t bytes) {
        costs->record(at,operation,mode,bytes,cost_caller);
    }
    void verify_bits(const Value& v,const Span& span) const {
        auto r=v.resources();
        if (r.max_list>list_elements) throw Diagnostic("E_LIMIT","List exceeds element budget",span);
        if (r.max_bits>bits)
            throw Diagnostic("E_LIMIT","arbitrary Int exceeds bit budget",span);
        if (r.max_blob>blob_bytes)
            deny_blob(r.max_blob,span);

    }
    void ensure(Charge amount,Charge remaining,const Span& span,
                detail::LiveCharge reason=detail::LiveCharge::Value) const {
        auto check=[&](std::size_t needed,std::size_t charged,std::size_t cap,const char* message,detail::LiveCharge kind) {
            if (needed==SIZE_MAX) throw Diagnostic("E_LIMIT",message,span);
            if (needed>cap-charged)
                throw Diagnostic("E_LIMIT",message,span,
                    {{detail::live_detail(needed,charged,cap,kind),span,RelatedSpan::Kind::RuntimeDetail}});
        };
        check(amount.bigint,remaining.bigint,limit.bigint,"arbitrary Int live payload budget exhausted",
              amount.list?detail::LiveCharge::ListBigInt:detail::LiveCharge::BigInt);
        check(amount.blob,remaining.blob,limit.blob,"Text/Bytes live payload budget exhausted",
              amount.list?detail::LiveCharge::List:reason);
        check(amount.list,remaining.list,limit.list,"List live payload budget exhausted",detail::LiveCharge::ListStorage);
    }
    // Bound linear materialization/comparison work separately from scalar
    // instruction steps. Count logical bytes, not allocator implementation.
    void spend_list(Charge amount,const Instruction& inst,std::string_view mode="materialize",
                    const Frame* frame=nullptr,const CodeContext* code=nullptr) {
        if (!amount.list) return;
        auto remaining=list_work;
        for (auto n:{amount.list,amount.bigint,amount.blob}) {
            if (n==SIZE_MAX || n>remaining) {
                auto total=amount.list;
                total+=std::min(amount.bigint,SIZE_MAX-total);
                total+=std::min(amount.blob,SIZE_MAX-total);
                auto explanation=detail::work_error(detail::work_operation(inst.op),mode,total,list_work,total==SIZE_MAX);
                std::vector<RelatedSpan> notes{{std::move(explanation),inst.span,RelatedSpan::Kind::RuntimeDetail}};
                if (frame && (mode=="detach shared" || mode=="detach nonlocal")) {
                    auto owners=detail::list_owners(code->resolve(frame->slot),*frame->function);
                    if (auto it=owners.find(inst.result.id);it!=owners.end()) {
                        const auto& hints=it->second.for_detach(mode=="detach nonlocal");
                        notes.insert(notes.end(),hints.begin(),hints.end());
                        if (mode=="detach nonlocal" && it->second.parameter)
                            if (auto* at=frame->origin(it->second.parameter,SIZE_MAX,trace_calls))
                                notes.push_back({"argument passed here",*at});
                    }
                }
                throw Diagnostic("E_LIMIT","List work budget exhausted",inst.span,std::move(notes));
            }
            remaining-=n;
        }
        if (costs) {
            const detail::ListOwner* source=nullptr;
            if (frame && (mode=="detach shared" || mode=="detach nonlocal")) {
                auto [it,fresh]=profile_owners.try_emplace(frame->function);
                if (fresh) it->second=detail::list_owners(code->resolve(frame->slot),*frame->function);
                auto owner=it->second.find(inst.result.id);
                if (owner!=it->second.end()) source=&owner->second;
            }
            bool parameter=source && source->parameter && mode=="detach nonlocal";
            auto* origin=parameter?frame->origin(source->parameter):cost_caller;
            auto& row=costs->record(inst.span,detail::list_operation(inst.op),mode,list_work-remaining,origin,parameter);
            if (source) row.explain(source->for_detach(mode=="detach nonlocal"));
            else if (frame && inst.transferred.empty() && detail::collection_update(inst)) {
                auto [it,fresh]=profile_reads.try_emplace(&inst);
                if (fresh) it->second=detail::previous_value_uses(code->resolve(frame->slot),*frame->function,
                                                                 frame->block,frame->pc-1);
                row.explain(it->second);
            } else row.notes.clear();
        }
        if (metrics) metrics->list_work_bytes+=list_work-remaining;
        list_work=remaining;
    }
    // Literal/input materialization follows leaf order; copies of existing
    // values are transactional, with bigint then blob resource priority.
    void preflight(const Value& v,Charge& post,const Span& span) const {
        if ((v.type.is_storage_product() && !v.type.indirect_array()) || v.type.is_sum()) { for (const auto& e:v.elements) preflight(e,post,span); return; }
        verify_bits(v,span);
        auto n=charge(v); ensure(n,post,span); post+=n;
    }
    void add(Charge amount,const Span& span) {
        ensure(amount,used,span);
        used+=amount;
        if (metrics) {
            metrics->peak_bigint_bytes=std::max(metrics->peak_bigint_bytes,used.bigint);
            metrics->peak_blob_bytes=std::max(metrics->peak_blob_bytes,used.blob);
            metrics->peak_list_bytes=std::max(metrics->peak_list_bytes,used.list);
        }
    }
};
std::int64_t normalized_index(const Value& value) {
    constexpr auto maximum=std::numeric_limits<std::int64_t>::max();
    if (value.type.is_signed() && value.bits.isNegative()) {
        if (value.bits.getSignificantBits()>64) return -maximum;
        auto v=value.bits.getSExtValue();
        return std::max(v,-maximum);
    }
    return static_cast<std::int64_t>(value.bits.getLimitedValue(maximum));
}
Diagnostic index_error(const Value& index,std::size_t length,const Span& at,bool text=false,bool insert=false) {
    // Don't expand a very large arbitrary Int just to explain a bad index.
    const auto width=index.type.is_signed()?index.bits.getSignificantBits():index.bits.getActiveBits();
    auto position=width<=128?numeric::format_integer(index):std::string("<more than 128 bits>");
    return Diagnostic("E_INDEX",sequence_bounds_message(false,text),at,
                      {{detail::index_detail(position,length,text,insert),at,RelatedSpan::Kind::RuntimeDetail}});
}
// A task cannot acquire a pin on its parent's list storage. Otherwise a
// list returned unchanged by a worker would force the parent to detach,
// unlike native workers which own an isolated payload domain. Clone each
// backing once per worker, even with repeated nested lists.
void isolate_task_lists(Frame& frame) {
    std::unordered_map<const ListStorage*,Value> copies;
    auto isolate=[&](auto&& self,Value& value)->void {
        if (!value.type.heap_sequence()) {
            for (auto& field:value.elements) self(self,field);
            return;
        }
        auto* key=value.list_storage.get();
        if (auto it=copies.find(key);it!=copies.end()) {
            value=it->second;
            return;
        }
        auto source=value.items();
        std::vector<Value> items(source.begin(),source.end());
        for (auto& item:items) self(self,item);
        value=value.type.is_array()?Value::array(value.type,std::move(items)):Value::list(value.type,std::move(items));
        copies.emplace(key,value);
    };
    for (auto& [_,input]:frame.locals)
        if (input.charge.list) isolate(isolate,input.value);
}
using Arguments=std::vector<const Value*>;
Frame make_frame(const Function& f,std::span<const Value* const> args,std::optional<Reg> dest,Budget& budget,
                 Frame* caller=nullptr,const Instruction* call=nullptr,const Span* task_site=nullptr) {
    if (args.size()!=f.parameters.size()) throw Diagnostic("E_ARGUMENT","wrong argument count for "+f.name,f.span);
    Frame frame{&f,0,0,{},dest,{}};
    if (caller) frame.slot=caller->slot;
    if (caller && call && (budget.costs || budget.list_work!=SIZE_MAX)) {
        frame.cost_caller=budget.costs && library_site(call->span)?caller->cost_caller:&call->span;
        if (!library_site(call->span)) {
            frame.parent=caller;
            frame.incoming=call;
        }
    }
    const auto offset=call?call_argument_offset(call->op):0u;
    std::vector<bool> transferred;
    if (call && !call->transferred.empty()) {
        // Appended captures are always loans, outside the visible argument range.
        transferred.resize(args.size());
        for (auto position:call->transferred) transferred.at(position-offset)=true;
    }
    auto moves=[&](std::size_t i){return !transferred.empty() && transferred[i];};
    if (dest) {
        Charge total;
        for (std::size_t i=0;i<args.size();++i) if (!f.borrowed(i) && !moves(i)) total+=charge(*args[i]);
        budget.ensure(total,budget.used,f.span);
    }
    for (std::size_t i=0;i<args.size();++i) {
        const auto& v=*args[i];
        Type expected=f.parameters[i].type;
        if (v.type!=expected || ((!dest || !f.borrowed(i)) && !v.well_formed()))
            throw Diagnostic("E_ARGUMENT","invalid value for parameter "+std::to_string(i+1)+" of "+f.name+"; expected "+expected.str(),f.span);
        if (moves(i)) {
            // The verified register is owned and has no
            // further uses. Transfer its existing charge and storage;
            // no temporary duplicate Value or account increment.
            auto moved=caller->locals.extract(call->operands[i+offset]);
            if (moved.empty() || moved.mapped().loan)
                throw Diagnostic("E_INTERNAL","invalid verified call register transfer",call->span);
            moved.mapped().local_list=false;
            auto bytes=moved.mapped().charge;
            caller->retained-=bytes;frame.retained+=bytes;
            frame.locals.emplace(f.parameters[i].id,std::move(moved.mapped()));
            continue;
        }
        if (dest && f.borrowed(i)) {
            // The suspended caller owns the stable register backing this
            // input. No physical copy or duplicate logical charge.
            frame.locals.emplace(f.parameters[i].id,RegisterValue{Value::unit(),{},&v});
            continue;
        }
        auto post=budget.used;
        const auto& input_site=task_site?*task_site:f.span;
        budget.preflight(v,post,input_site);
        auto bytes=charge(v);
        budget.add(bytes,input_site);
        frame.retained+=bytes;
        if (!dest && f.borrowed(i)) frame.root_loans+=bytes;
        frame.locals.emplace(f.parameters[i].id,RegisterValue{v,bytes});
    }
    return frame;
}
Arguments read(const Frame& frame,const std::vector<Reg>& registers) {
    Arguments values;
    values.reserve(registers.size());
    for (Reg r : registers) values.push_back(&frame.locals.at(r).get());
    return values;
}
void bind_register(Frame& frame,Reg reg,RegisterValue value,Budget& budget,const Span& span) {
    budget.add(value.charge,span);
    frame.retained+=value.charge;
    frame.locals.emplace(reg,std::move(value));
}
void bind(Frame& frame,Reg reg,Value value,Budget& budget,const Span& span) {
    budget.verify_bits(value,span);
    auto bytes=charge(value);
    bind_register(frame,reg,{std::move(value),bytes},budget,span);
}
}

// Estimate wide arithmetic in blocks of eight 64-bit limbs. The normal
// instruction step already pays for the first block. Account for pairs
// before invoking APInt on two wide operands, including lowered powers.
static std::uint64_t extra_integer_steps(Op op,const Arguments& args) {
    auto blocks=[](const Value& v) -> std::uint64_t {
        return v.type.is_big_integer()?1+(v.bits.getBitWidth()-1)/512:1;
    };
    auto left=blocks(*args[0]);
    auto right=args.size()>1?blocks(*args[1]):1;
    if (op==Op::Shl && !args[0]->bits.isZero()) {
        // A short shift expression can produce a very wide result. Let
        // numeric::evaluate diagnose negative and unrepresentable counts.
        const auto& count=*args[1];
        auto n=count.bits.getLimitedValue(maximum_bigint_bits+1ULL);
        if (n<=maximum_bigint_bits && !(count.type.is_signed() && count.bits.isNegative()))
            left=1+(args[0]->bits.getBitWidth()-1+n)/512;
    }
    if (op==Op::FloorDiv || op==Op::Mod) return left*right-1;
    if (op==Op::Mul && left>1 && right>1 &&
        !args[0]->bits.isPowerOf2() && !args[1]->bits.isPowerOf2())
        return left*right-1;
    return std::max(left,right)-1;
}

static Value execute(CodeContext code,std::uint32_t entry_slot,const Function& entry,
                const std::vector<Value>& arguments,ExecutionLimits limits,ExecutionMetrics* metrics,const syntrel_console_sink* sink,FileAccess file_access,ProcessAccess process_access,ExecutionLimits* unused=nullptr,const Arguments* task_inputs=nullptr,bool allow_client=false,DataCosts* costs=nullptr,
                const Span* task_site=nullptr) {
    syntrel_console_context console;
    syntrel_console_init(&console,sink,limits.io_bytes,metrics?&metrics->io_written_bytes:nullptr);
    if (!limits.call_depth) throw Diagnostic("E_LIMIT","call depth limit exceeded");
    if (limits.bigint_bits>maximum_bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int bit budget exceeds implementation ceiling");
    if (limits.blob_bytes>maximum_blob_bytes)
        throw Diagnostic("E_LIMIT","Text/Bytes byte budget exceeds implementation ceiling");
    if (limits.list_elements>maximum_list_elements) throw Diagnostic("E_LIMIT","List element budget exceeds implementation ceiling");
    Budget budget{limits.bigint_bits,limits.blob_bytes,limits.list_elements,limits.list_work_bytes,{limits.bigint_live_bytes,limits.blob_live_bytes,limits.list_live_bytes},{},metrics,costs,limits.trace_calls};
    // A new execution never treats a retained host value as local storage.
    const std::shared_ptr<const void> write_domain=std::make_shared<char>();
    auto file_remaining=limits.file_io_bytes;
    child_process::Context children;
    tcp::Context sockets;
    files::Streams streams;
    Arguments initial;
    initial.reserve(arguments.size());
    for (const auto& arg : arguments) initial.push_back(&arg);
    std::deque<Frame> stack;
    stack.push_back(make_frame(entry,task_inputs?*task_inputs:initial,std::nullopt,budget,nullptr,nullptr,task_site));
    stack.back().cost_caller=task_site;
    stack.back().slot=entry_slot;
    if (task_inputs) isolate_task_lists(stack.back());
    auto consume=[&](const Span& span) {
        if (limits.steps==UINT64_MAX) return;
        if (!limits.steps) throw Diagnostic("E_LIMIT","execution step budget exhausted",span);
        --limits.steps;
    };
    try {
    while (!stack.empty()) {
        Frame& frame=stack.back();
        const Block& block=frame.function->blocks[frame.block];
        if (unused && !frame.pc && syntrel_task_cancelled())
            throw Diagnostic("E_LIMIT","task cancelled",block.exit.span);
        if (frame.pc<block.instructions.size()) {
            // The caller resumes here only after a borrowed argument is no longer in use.
            while (frame.release_index<block.releases.size() && block.releases[frame.release_index].first==frame.pc) {
                auto r=block.releases[frame.release_index++].second;
                auto owned=frame.locals.extract(r);
                frame.retained-=owned.mapped().charge;
                budget.used-=owned.mapped().charge;
            }
            const Instruction& inst=block.instructions[frame.pc++];
            consume(inst.span);
            if (atomic_arity(inst.op))
                throw Diagnostic("E_TARGET","shared atomic words require riscv64-none or riscv64-virt",inst.span);
            if (is_virt_io(inst.op))
                throw Diagnostic("E_TARGET","device access requires riscv64-virt",inst.span);
            if (inst.op==Op::Constant) {
                // Check before copying a potentially large compile-time value.
                auto post=budget.used;
                budget.preflight(*inst.literal,post,inst.span);
                bind(frame,inst.result.id,*inst.literal,budget,inst.span);
                continue;
            }
            // Borrow the operands for scalar computation; do not clone wide
            // values just to read them. Value-mode calls own copies; loan parameters retain their caller backing.
            auto args=read(frame,inst.operands);
            if (inst.index && (inst.op==Op::List || inst.op==Op::Array)) {
                if (*inst.index>budget.list_elements)
                    throw Diagnostic("E_LIMIT","List exceeds element budget",inst.span);
                const auto& element=inst.result.type.elements[0];
                std::size_t remaining=*inst.index;
                for (auto arg:args) {
                    const auto n=arg->type==element?1:arg->items().size();
                    if (n>remaining) throw Diagnostic("E_INTERNAL","invalid packed sequence length",inst.span);
                    remaining-=n;
                }
                if (remaining) throw Diagnostic("E_INTERNAL","invalid packed sequence length",inst.span);
                Arguments expanded;
                expanded.reserve(*inst.index);
                for (auto arg:args) {
                    if (arg->type==element) expanded.push_back(arg);
                    else for (const auto& item:arg->items()) expanded.push_back(&item);
                }
                args=std::move(expanded);
            }
            const bool local_source=forwards_local_list(inst.op,inst.result.type) &&
                frame.locals.at(inst.operands[0]).local_list;
            auto array_budget=[&](Charge total) {
                const auto& type=inst.result.type;
                if (type.indirect_array()) {
                    if (type.extent>budget.list_elements) throw Diagnostic("E_LIMIT","List exceeds element budget",inst.span);
                    total+=Charge{0,0,list_base_charge(type.elements.front(),type.extent)};
                }
                budget.ensure(total,budget.used,inst.span);
                if (type.indirect_array()) budget.spend_list(total,inst);
            };
            if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
                const auto& module=code.resolve(frame.slot);
                const auto& target=module.function(inst.callee);
                auto id=(std::uint64_t(frame.slot)<<32) | static_cast<std::uint64_t>(&target-module.get().functions.data());
                if (inst.op==Op::FunctionRef) bind(frame,inst.result.id,Value::callable(inst.result.type,id),budget,inst.span);
                else {
                    auto env=target.capture_type();
                    Charge total{0,0,list_base_charge(env,1)};
                    for (auto v:args) total+=charge(*v);
                    budget.ensure(total,budget.used,inst.span);
                    std::vector<Value> values;
                    for (auto v:args) values.push_back(*v);
                    auto tuple=Value::product(env,std::move(values));
                    auto box=Value::shared(Type::shared(env),std::move(tuple));
                    bind(frame,inst.result.id,Value::closure(inst.result.type,id,std::move(box)),budget,inst.span);
                }
            } else if (inst.op==Op::FunctionWiden) {
                budget.ensure(charge(*args[0]),budget.used,inst.span);
                auto value=*args[0];value.type=inst.result.type;
                bind(frame,inst.result.id,std::move(value),budget,inst.span);
            } else if (inst.op==Op::Call || inst.op==Op::CallIndirect) {
                if (stack.size()>=limits.call_depth) throw Diagnostic("E_LIMIT","call depth limit exceeded",inst.span);
                if (inst.op==Op::Call)
                    stack.push_back(make_frame(code.resolve(frame.slot).function(inst.callee),args,inst.result.id,budget,&frame,&inst));
                else {
                    const auto id=args[0]->bits.getZExtValue();
                    const auto slot=static_cast<std::uint32_t>(id>>32);
                    const auto& target=code.resolve(slot).get().functions.at(static_cast<std::uint32_t>(id));
                    auto* callback=args[0];
                    Arguments actual(args.begin()+1,args.end());
                    if (target.capture_count)
                        for (const auto& field:callback->elements[0].shared_value().elements) actual.push_back(&field);
                    stack.push_back(make_frame(target,actual,inst.result.id,budget,&frame,&inst));
                    stack.back().slot=slot;
                }
                if (costs) budget.cost_caller=stack.back().cost_caller;
            } else if (inst.op==Op::TryConvert) {
                const auto& target=inst.result.type.type_arguments[0];
                const auto& base=target.is_distinct()?target.elements[0]:target;
                std::optional<Value> converted;
                unsigned error=0;
                if (target.is_char()) {
                    auto scalar=normalized_index(*args[0]);
                    if (scalar>=0 && scalar<=0x10ffff && utf8::scalar(static_cast<std::uint32_t>(scalar)))
                        converted=Value::character(static_cast<std::uint32_t>(scalar));
                } else if (numeric::representable(*args[0],base)) {
                    if (numeric::satisfies_range(*args[0],target))
                        converted=numeric::convert_exact(*args[0],base,inst.span);
                    else error=1;
                }
                if (converted) {
                    auto post=budget.used;
                    budget.preflight(*converted,post,inst.span);
                    auto value=target.is_distinct()?Value::distinct(target,std::move(*converted)):std::move(*converted);
                    bind(frame,inst.result.id,Value::variant(inst.result.type,0,{std::move(value)}),budget,inst.span);
                } else bind(frame,inst.result.id,Value::variant(inst.result.type,1,{Value::variant(Type::conversion_error(),error,{})}),budget,inst.span);
            } else if (inst.op==Op::WrapDistinct || inst.op==Op::UnwrapDistinct) {
                const bool wrap=inst.op==Op::WrapDistinct;
                if (wrap && !inst.result.type.accepts_range(args[0]->bits))
                    throw Diagnostic("E_CONSTRAINT","value violates distinct type constraint",inst.span);
                if (inst.transferred.empty()) {
                    const auto& value=wrap?*args[0]:args[0]->elements[0];
                    budget.ensure(charge(value),budget.used,inst.span);
                    bind(frame,inst.result.id,wrap?Value::distinct(inst.result.type,value):value,budget,inst.span);
                } else {
                    auto node=frame.locals.extract(inst.operands[0]);
                    auto& owned=node.mapped();
                    Value payload=wrap?std::move(owned.value):std::move(owned.value.elements[0]);
                    owned.value=wrap?Value::distinct(inst.result.type,std::move(payload)):std::move(payload);
                    owned.local_list=false;
                    node.key()=inst.result.id;
                    frame.locals.insert(std::move(node));
                }
            } else if (inst.op==Op::Require || inst.op==Op::Ensure || inst.op==Op::Assert) {
                if (args[0]->bits.isZero()) {
                    if (metrics && inst.op==Op::Require) metrics->entry_precondition_failed=stack.size()==1;
                    contract_failure(inst.op,inst.span,inst.diagnostic);
                }
                bind(frame,inst.result.id,Value::unit(),budget,inst.span);
            } else if (inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::Array || inst.op==Op::MakeVariant || inst.op==Op::TryConstruct) {
                const bool checked=inst.op==Op::TryConstruct;
                const auto& target=checked?inst.result.type.type_arguments[0]:inst.result.type;
                const bool valid=target.is_distinct()?target.accepts_range(args[0]->bits):invariants_hold(target,args);
                if (!valid) {
                    if (!checked) throw Diagnostic("E_INVARIANT","structure invariant failed",inst.span);
                    for (auto i:inst.transferred) {
                        auto source=frame.locals.extract(inst.operands[i]);
                        frame.retained-=source.mapped().charge;
                        budget.used-=source.mapped().charge;
                    }
                    auto error=Value::variant(Type::construction_error(),target.is_distinct()?0u:1u,{});
                    bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(error)}),budget,inst.span);
                    continue;
                }
                // Moved fields keep their existing frame charge. Preflight
                // only the remaining copies before consuming any register.
                Charge copied,moved;
                auto next=inst.transferred.begin();
                for (std::size_t i=0;i<args.size();++i) {
                    if (next!=inst.transferred.end() && *next==i) {
                        moved+=frame.locals.at(inst.operands[i]).charge;
                        ++next;
                    } else copied+=charge(*args[i]);
                }
                if (inst.op==Op::Array) array_budget(copied);
                else budget.ensure(copied,budget.used,inst.span);
                std::vector<Value> elements;
                elements.reserve(args.size());
                next=inst.transferred.begin();
                for (std::size_t i=0;i<args.size();++i) {
                    if (next!=inst.transferred.end() && *next==i) {
                        auto source=frame.locals.extract(inst.operands[i]);
                        elements.push_back(std::move(source.mapped().value));
                        ++next;
                    } else elements.push_back(*args[i]);
                }
                auto value=inst.op==Op::MakeVariant?Value::variant(inst.result.type,*inst.index,std::move(elements)):
                    inst.op==Op::Array?Value::array(target,std::move(elements)):
                    target.is_distinct()?Value::distinct(target,std::move(elements[0])):Value::product(target,std::move(elements));
                if (checked) {
                    std::vector<Value> payload;
                    payload.push_back(std::move(value));
                    value=Value::variant(inst.result.type,0,std::move(payload));
                }
                if (inst.transferred.empty()) bind(frame,inst.result.id,std::move(value),budget,inst.span);
                else {
                    budget.add(copied,inst.span);
                    frame.retained+=copied;
                    moved+=copied;
                    frame.locals.emplace(inst.result.id,RegisterValue{std::move(value),moved});
                }
            } else if (inst.op==Op::IsVariant) {
                bind(frame,inst.result.id,Value::boolean(args[0]->bits.getZExtValue()==*inst.index),budget,inst.span);
            } else if (inst.op==Op::VariantProject || inst.op==Op::Project) {
                if (inst.op==Op::VariantProject && args[0]->bits.getZExtValue()!=*inst.variant)
                    throw Diagnostic("E_VARIANT","enum payload does not belong to the active variant",inst.span);
                if (!inst.transferred.empty()) {
                    auto source=frame.locals.extract(inst.operands[0]);
                    auto& owned=source.mapped();
                    // Aggregate shells and tags are uncharged. Only the
                    // selected field stays in the frame after this instruction.
                    Value payload=std::move(owned.value.elements[*inst.index]);
                    auto kept=owned.value.elements.size()==1?owned.charge:charge(payload);
                    auto released=owned.charge-kept;
                    frame.retained-=released;
                    budget.used-=released;
                    frame.locals.emplace(inst.result.id,RegisterValue{std::move(payload),kept});
                } else {
                    auto& v=args[0]->elements[*inst.index];
                    budget.ensure(charge(v),budget.used,inst.span);
                    bind(frame,inst.result.id,v,budget,inst.span);
                }
            } else if (inst.op==Op::ReplaceField) {
                const auto& product=*args[0];
                if (!inst.result.type.invariants.empty()) {
                    std::vector<const Value*> fields;
                    for (std::size_t i=0;i<product.elements.size();++i)
                        fields.push_back(i==*inst.index?args[1]:&product.elements[i]);
                    if (!invariants_hold(inst.result.type,fields))
                        throw Diagnostic("E_INVARIANT","structure invariant failed",inst.span);
                }
                const auto field=*inst.index;
                const bool move_base=!inst.transferred.empty() && inst.transferred.front()==0;
                const bool move_field=!inst.transferred.empty() && inst.transferred.back()==1;
                Charge copied,kept,released;
                if (move_base) {
                    released=charge(product.elements[field]);
                    kept=frame.locals.at(inst.operands[0]).charge-released;
                } else {
                    for (std::size_t i=0;i<product.elements.size();++i)
                        if (i!=field) copied+=charge(product.elements[i]);
                }
                if (move_field) kept+=frame.locals.at(inst.operands[1]).charge;
                else copied+=charge(*args[1]);
                // Replace a single owner transactionally, even when the new
                // value and the displaced field share the same storage.
                budget.ensure(copied,budget.used-released,inst.span);
                Value replacement=move_field?std::move(frame.locals.at(inst.operands[1]).value):*args[1];
                std::vector<Value> elements;
                if (move_base) {
                    elements=std::move(frame.locals.at(inst.operands[0]).value.elements);
                    elements[field]=std::move(replacement);
                } else {
                    elements.reserve(product.elements.size());
                    for (std::size_t i=0;i<product.elements.size();++i)
                        if (i==field) elements.push_back(std::move(replacement));
                        else elements.push_back(product.elements[i]);
                }
                for (auto index:inst.transferred) frame.locals.erase(inst.operands[index]);
                budget.used-=released;
                budget.add(copied,inst.span);
                frame.retained-=released;
                frame.retained+=copied;
                kept+=copied;
                auto result=Value::product(inst.result.type,std::move(elements));
                frame.locals.emplace(inst.result.id,RegisterValue{std::move(result),kept});
            } else if (inst.op==Op::SharedCreate) {
                auto total=charge(*args[0]);total+=Charge{0,0,list_base_charge(args[0]->type,1)};
                budget.ensure(total,budget.used,inst.span);
                bind(frame,inst.result.id,Value::shared(inst.result.type,*args[0]),budget,inst.span);
            } else if (inst.op==Op::SharedGet) {
                const auto& value=args[0]->shared_value();
                budget.ensure(charge(value),budget.used,inst.span);
                bind(frame,inst.result.id,value,budget,inst.span);
            } else if ((inst.op==Op::EncodeUtf8 || inst.op==Op::DecodeUtf8) && !inst.transferred.empty()) {
                // Both representations own the same bytes. Only failed
                // decoding drops the payload, after recording its offset.
                auto node=frame.locals.extract(inst.operands[0]);
                auto& owned=node.mapped();
                if (inst.op==Op::EncodeUtf8) owned.value.type=Type::bytes();
                else if (auto offset=owned.value.data.scan().error) {
                    auto at=Value::integer(Type::natural(64),llvm::APInt(64,*offset));
                    auto error=Value::variant(Type::encoding_error(),0,{std::move(at)});
                    owned.value=Value::variant(inst.result.type,1,{std::move(error)});
                    frame.retained-=owned.charge;
                    budget.used-=owned.charge;
                    owned.charge={};
                } else {
                    owned.value.type=Type::text();
                    std::vector<Value> fields;
                    fields.push_back(std::move(owned.value));
                    owned.value=Value::variant(inst.result.type,0,std::move(fields));
                }
                node.key()=inst.result.id;
                frame.locals.insert(std::move(node));
            } else if (inst.op!=Op::Call && !inst.transferred.empty()) {
                const bool replace=inst.op==Op::ReplaceIndex;
                const bool insert=inst.op==Op::ListInsert;
                const bool erase=inst.op==Op::ListRemove;
                const auto source=args[0]->items();
                const auto slot=list_base_charge(inst.result.type.sequence_element(),1)-list_logical_header_charge;
                auto added=inst.op==Op::Add?args[1]->items():std::span<const Value>(args.back(),erase?0:1);
                std::size_t index=0;
                Charge acquire{},release{};
                if (replace || insert || erase) {
                    auto offset=normalized_index(*args[1]);
                    if (offset<0 || static_cast<std::uint64_t>(offset)>source.size() ||
                        (!insert && static_cast<std::uint64_t>(offset)==source.size()))
                        throw index_error(*args[1],source.size(),inst.span,false,insert);
                    index=static_cast<std::size_t>(offset);
                    if (replace || erase) release=charge(source[index]);
                    if (erase) release+=Charge{0,0,slot};
                }
                if (!replace && !erase && added.size()>budget.list_elements-source.size())
                    throw Diagnostic("E_LIMIT","List exceeds element budget",inst.span);
                if (inst.op==Op::Add) {
                    acquire=charge(*args[1]);
                    acquire.list-=list_logical_header_charge;
                } else if (!erase) {
                    acquire=charge(added.front());
                    if (!replace) acquire+=Charge{0,0,slot};
                }
                budget.ensure(acquire,budget.used-release,inst.span);
                auto& input=frame.locals.at(inst.operands[0]);
                const bool local=input.local_list || detail::ListWriter::written(*args[0],write_domain);
                bool detach=inst.op!=Op::ListAppend && (!local || args[0]->list_storage.use_count()!=1);
                auto work=acquire;
                if (detach) work+=input.charge-release;
                else if (replace) work+=Charge{0,0,slot};
                else if (insert || erase) work+=Charge{0,0,slot*(source.size()-index)};
                budget.spend_list(work,inst,detach?(local?"detach shared":"detach nonlocal"):
                    (insert || erase) && source.size()>index?"shift":"reuse",
                    &frame,&code);
                auto node=frame.locals.extract(inst.operands[0]);
                auto& owned=node.mapped();
                if (detach) {
                    std::vector<Value> items;
                    items.reserve(erase?source.size()-1:source.size()+(replace?0:added.size()));
                    if (insert || erase) {
                        items.insert(items.end(),source.begin(),source.begin()+index);
                        if (insert) items.push_back(added.front());
                        items.insert(items.end(),source.begin()+index+erase,source.end());
                    } else {
                        items.insert(items.end(),source.begin(),source.end());
                        if (replace) items[index]=added.front();
                        else items.insert(items.end(),added.begin(),added.end());
                    }
                    owned.value=Value::list(inst.result.type,std::move(items));
                } else if (replace) detail::ListWriter::replace(owned.value,index,added.front());
                else if (erase) detail::ListWriter::erase(owned.value,index);
                else if (insert) detail::ListWriter::insert(owned.value,index,added.front(),slot);
                else detail::ListWriter::extend(owned.value,added,slot);
                detail::ListWriter::mark_written(owned.value,write_domain);
                owned.charge-=release;owned.charge+=acquire;
                frame.retained-=release;frame.retained+=acquire;
                budget.used-=release;
                budget.add(acquire,inst.span);
                node.key()=inst.result.id;
                frame.locals.insert(std::move(node));
            } else if (inst.op==Op::List || inst.op==Op::ListAppend || inst.op==Op::ListInsert || inst.op==Op::ListRemove ||
                       (inst.op==Op::Add && inst.result.type.is_list())) {
                std::size_t position=0;
                const bool erase=inst.op==Op::ListRemove;
                if (inst.op==Op::ListInsert || erase) {
                    auto offset=normalized_index(*args[1]);
                    if (offset<0 || static_cast<std::uint64_t>(offset)>args[0]->items().size() ||
                        (erase && static_cast<std::uint64_t>(offset)==args[0]->items().size()))
                        throw index_error(*args[1],args[0]->items().size(),inst.span,false,!erase);
                    position=static_cast<std::size_t>(offset);
                }
                std::size_t count=inst.op==Op::List?args.size():erase?args[0]->items().size()-1:args[0]->items().size()+
                    (inst.op==Op::Add?args[1]->items().size():1);
                if (count>budget.list_elements) throw Diagnostic("E_LIMIT","List exceeds element budget",inst.span);
                auto visit=[&](auto&& f) {
                    if (inst.op==Op::List) {for (auto v:args) f(*v);}
                    else if (inst.op==Op::ListInsert || erase) {
                        auto items=args[0]->items();
                        for (const auto& v:items.first(position)) f(v);
                        if (!erase) f(*args[2]);
                        for (const auto& v:items.subspan(position+erase)) f(v);
                    } else {for (const auto& v:args[0]->items()) f(v);
                        if (inst.op==Op::ListAppend) f(*args[1]);
                        else for (const auto& v:args[1]->items()) f(v);}
                };
                Charge total{0,0,list_base_charge(inst.result.type.sequence_element(),count)};
                visit([&](const Value& v){total+=charge(v);});
                budget.ensure(total,budget.used,inst.span);
                budget.spend_list(total,inst,"materialize",&frame,&code);
                std::vector<Value> values;values.reserve(count);
                visit([&](const Value& v){values.push_back(v);});
                bind(frame,inst.result.id,Value::list(inst.result.type,std::move(values)),budget,inst.span);
            } else if (inst.op==Op::ReadLE || inst.op==Op::ReadBE) {
                const auto& target=inst.result.type.type_arguments.front();
                const auto& data=args[0]->data;
                unsigned count=(target.bits+7)/8;
                auto result=Value::variant(inst.result.type,0,{});
                auto offset=args.size()==2?args[1]->bits.getZExtValue():0;
                if (args.size()==1?data.size()==count:(offset<=data.size() && count<=data.size()-offset)) {
                    llvm::APInt bits(count*8,0);
                    for (unsigned i=0;i<count;++i)
                        bits.insertBits(static_cast<unsigned char>(data.bytes()[offset+(inst.op==Op::ReadLE?i:count-1-i)]),i*8,8);
                    // Binary transport preserves NaN payloads, including signaling bits.
                    if (target.is_float())
                        result=Value::variant(inst.result.type,1,{Value::floating(target,std::move(bits))});
                    else if (target.is_signed()?bits.isSignedIntN(target.bits):bits.isIntN(target.bits))
                        result=Value::variant(inst.result.type,1,{Value::integer(target,bits.zextOrTrunc(target.bits))});
                }
                bind(frame,inst.result.id,std::move(result),budget,inst.span);
            } else if (inst.op==Op::WriteLE || inst.op==Op::WriteBE) {
                const auto& value=*args[0];
                unsigned count=(value.type.bits+7)/8;
                if (count>budget.blob_bytes) budget.deny_blob(count,inst.span);
                budget.ensure({0,count},budget.used,inst.span);
                if (costs) budget.record(inst.span,inst.op==Op::WriteBE?"Bytes big endian":"Bytes little endian","output",count);
                auto bits=value.type.is_signed()?value.bits.sextOrTrunc(count*8):value.bits.zextOrTrunc(count*8);
                std::string bytes(count,0);
                for (unsigned i=0;i<count;++i)
                    bytes[inst.op==Op::WriteLE?i:count-1-i]=static_cast<char>(bits.extractBitsAsZExtValue(8,i*8));
                bind(frame,inst.result.id,Value::blob(Type::bytes(),std::move(bytes)),budget,inst.span);
            } else if (inst.op==Op::ArrayToBytes) {
                const auto& items=args[0]->items();
                const auto count=args.size()==2?args[1]->bits.getZExtValue():items.size();
                if (count>items.size())
                    throw Diagnostic("E_INDEX","sequence index is out of bounds",inst.span);
                if (count>budget.blob_bytes) budget.deny_blob(count,inst.span);
                budget.ensure({0,std::max<std::size_t>(1,count)},budget.used,inst.span);
                std::string bytes;
                bytes.reserve(count);
                if (costs) budget.record(inst.span,"Bytes from array","output",count);
                for (std::size_t i=0;i<count;++i) bytes.push_back(static_cast<char>(items[i].bits.getZExtValue()));
                bind(frame,inst.result.id,Value::blob(Type::bytes(),std::move(bytes)),budget,inst.span);
            } else if (inst.op==Op::BytesToArray) {
                const auto& data=args[0]->data;
                if (data.size()!=inst.result.type.extent)
                    throw Diagnostic("E_INDEX","sequence index is out of bounds",inst.span);
                std::vector<Value> items;
                array_budget({});
                items.reserve(data.size());
                for (unsigned char byte:data) items.push_back(Value::integer(Type::natural(8),llvm::APInt(8,byte)));
                bind(frame,inst.result.id,Value::array(inst.result.type,std::move(items)),budget,inst.span);
            } else if (inst.op==Op::ListToArray) {
                auto items=args[0]->items();
                if (items.size()!=inst.result.type.extent)
                    throw Diagnostic("E_INDEX","sequence index is out of bounds",inst.span);
                Charge total;
                for (const auto& item:items) total+=charge(item);
                array_budget(total);
                bind(frame,inst.result.id,Value::array(inst.result.type,{items.begin(),items.end()}),budget,inst.span);
            } else if (inst.op==Op::ListLength) {
                bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,args[0]->items().size())),budget,inst.span);
            } else if ((inst.op==Op::Slice || inst.op==Op::TrySlice) && args[0]->type.is_collection()) {
                auto items=args[0]->items();
                std::int64_t bounds[3]{};std::size_t arg=1;
                for (unsigned i=0;i<3;++i) if (*inst.index&(1u<<i)) bounds[i]=normalized_index(*args[arg++]);
                auto p=sequence::plan(items.size(),*inst.index,bounds[0],bounds[1],bounds[2]);
                if (p.error!=sequence::Error::None) {
                    bool b=p.error==sequence::Error::Bounds;
                    if (inst.op==Op::Slice) throw Diagnostic(b?"E_INDEX":"E_SLICE",b?"slice bound is out of bounds":"slice step must not be zero",inst.span);
                    bind(frame,inst.result.id,Value::variant(inst.result.type,1,{Value::variant(Type::sequence_error(),b?0u:1u,{})}),budget,inst.span);
                } else {
                    auto visit=[&](auto&& f) {
                        auto index=p.first;
                        for (std::uint64_t i=0;i<p.count;++i) {f(items[static_cast<std::size_t>(index)]);if(i+1<p.count) index+=p.stride;}
                    };
                    if (p.count>budget.list_elements) throw Diagnostic("E_LIMIT","List exceeds element budget",inst.span);
                    Charge total{0,0,list_base_charge(args[0]->type.sequence_element(),p.count)};
                    visit([&](const Value& v){total+=charge(v);});
                    budget.ensure(total,budget.used,inst.span);
                    budget.spend_list(total,inst);
                    std::vector<Value> values;values.reserve(p.count);
                    visit([&](const Value& v){values.push_back(v);});
                    auto value=Value::list(args[0]->type.slice_type(),std::move(values));
                    if (inst.op==Op::TrySlice) value=Value::variant(inst.result.type,0,{std::move(value)});
                    bind(frame,inst.result.id,std::move(value),budget,inst.span);
                }
            } else if (inst.op==Op::ArrayFill) {
                auto count=inst.result.type.extent;
                auto payload=charge(*args[0]);
                auto repeat=[count](std::size_t n){return count && n>SIZE_MAX/count?SIZE_MAX:n*count;};
                array_budget({repeat(payload.bigint),repeat(payload.blob),repeat(payload.list)});
                bind(frame,inst.result.id,Value::array(inst.result.type,std::vector<Value>(count,*args[0])),budget,inst.span);
            } else if (inst.op==Op::ArrayLength) {
                bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,args[0]->type.extent)),budget,inst.span);
            } else if (inst.op==Op::SearchBound) {
                auto base=args[0]->bits.getZExtValue(),length=args[1]->bits.getZExtValue(),offset=args[2]->bits.getZExtValue();
                auto absolute=offset<=length && offset<=UINT64_MAX-base?base+offset:UINT64_MAX;
                bind(frame,inst.result.id,Value::integer(inst.result.type,llvm::APInt(64,absolute)),budget,inst.span);
            } else if (inst.op==Op::RelativeHit) {
                auto hit=*args[0];
                if (!hit.bits.isZero()) {
                    auto& offset=hit.elements[0].bits;
                    if (offset.ult(args[1]->bits)) hit=Value::variant(inst.result.type,0,{});
                    else offset-=args[1]->bits;
                }
                bind(frame,inst.result.id,std::move(hit),budget,inst.span);
            } else if (inst.op==Op::ClampOffset) {
                auto offset=std::min(args[0]->bits.getZExtValue(),args[1]->bits.getZExtValue());
                bind(frame,inst.result.id,Value::integer(inst.result.type,llvm::APInt(64,offset)),budget,inst.span);
            } else if (inst.op==Op::ViewIndex || inst.op==Op::CheckedViewIndex) {
                auto start=args[0]->bits.getZExtValue(),length=args[1]->bits.getZExtValue();
                auto index=static_cast<uint64_t>(normalized_index(*args[2]));
                const bool valid=index<length && index<=UINT64_MAX-start;
                if (!valid && inst.op==Op::CheckedViewIndex) throw index_error(*args[2],length,inst.span);
                auto absolute=valid?start+index:UINT64_MAX;
                bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,absolute)),budget,inst.span);
            } else if (inst.op==Op::CheckIndex || inst.op==Op::ReplaceIndex) {
                const auto& array=*args[0];
                auto normalized=normalized_index(*args[1]);
                if (normalized<0 || static_cast<std::uint64_t>(normalized)>=array.items().size())
                    throw index_error(*args[1],array.items().size(),inst.span);
                if (inst.op==Op::CheckIndex)
                    bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,normalized)),budget,inst.span);
                else {
                    auto index=static_cast<std::size_t>(normalized);
                    Charge total{0,0,array.type.heap_sequence()?list_base_charge(array.type.sequence_element(),array.items().size()):0};
                    for (std::size_t i=0;i<array.items().size();++i) {
                        const auto& item=i==index?*args[2]:array.items()[i];
                        total+=charge(item);
                    }
                    budget.ensure(total,budget.used,inst.span);
                    if (array.type.heap_sequence()) budget.spend_list(total,inst,"materialize",&frame,&code);
                    std::vector<Value> elements;
                    elements.reserve(array.items().size());
                    for (std::size_t i=0;i<array.items().size();++i)
                        elements.push_back(i==index?*args[2]:array.items()[i]);
                    bind(frame,inst.result.id,(array.type.is_list()?Value::list(inst.result.type,std::move(elements)):Value::array(inst.result.type,std::move(elements))),budget,inst.span);
                }
            } else if ((inst.op==Op::Index || inst.op==Op::GetIndex) && args[0]->type.is_collection()) {
                const auto& array=*args[0];
                auto index=normalized_index(*args[1]);
                if (index<0 || static_cast<std::uint64_t>(index)>=array.items().size()) {
                    if (inst.op==Op::Index) throw index_error(*args[1],array.items().size(),inst.span);
                    bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                } else {
                    const auto& element=array.items()[static_cast<std::size_t>(index)];
                    budget.ensure(charge(element),budget.used,inst.span);
                    auto value=inst.op==Op::Index?element:Value::variant(inst.result.type,1,{element});
                    bind(frame,inst.result.id,std::move(value),budget,inst.span);
                }
            } else if (inst.op==Op::CodePoint) {
                bind(frame,inst.result.id,Value::integer(Type::natural(32),args[0]->bits.zext(32)),budget,inst.span);
            } else if (inst.op==Op::ParseInt) {
                const auto& result=inst.result.type;
                const auto& target=result.type_arguments[0];
                try {
                    unsigned code;
                    llvm::APInt bits;
                    if (target.bits<=64) {
                        std::uint64_t word;
                        code=decimal::parse_word(args[0]->data,target.bits,target.is_signed(),word);
                        bits=llvm::APInt(target.bits,word);
                    } else {
                        const unsigned count=(target.bits+7)/8;
                        std::vector<std::uint8_t> bytes(count);
                        code=decimal::parse_fixed(args[0]->data,target.bits,target.is_signed(),bytes.data());
                        if (!code) {
                            bits=llvm::APInt(count*8,0);
                            for (unsigned i=0;i<count;++i) bits.insertBits(bytes[i],i*8,8);
                            bits=bits.zextOrTrunc(target.bits);
                        }
                    }
                    if (code) {
                        auto error=Value::variant(result.type_arguments[1],code-1,{});
                        bind(frame,inst.result.id,Value::variant(result,1,{std::move(error)}),budget,inst.span);
                    } else {
                        auto n=Value::integer(target,std::move(bits));
                        bind(frame,inst.result.id,Value::variant(result,0,{std::move(n)}),budget,inst.span);
                    }
                } catch (const std::bad_alloc&) {
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                }
            } else if (inst.op==Op::ParseFloat) {
                auto value=numeric::parse_float_text(args[0]->data,inst.result.type.type_arguments[0],inst.span);
                bind(frame,inst.result.id,std::move(value),budget,inst.span);
            } else if (inst.op==Op::FloatText) {
                std::string text;
                try {text=numeric::format_float(*args[0],inst.span);}
                catch (const std::bad_alloc&) {
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                }
                if (text.size()>budget.blob_bytes) budget.deny_blob(text.size(),inst.span);
                budget.ensure({0,text.size()},budget.used,inst.span);
                bind(frame,inst.result.id,Value::blob(Type::text(),std::move(text)),budget,inst.span);
            } else if (inst.op==Op::IntegerText) {
                const auto& number=*args[0];
                std::string text;
                try {
                    text=numeric::format_integer(number);
                } catch (const std::bad_alloc&) {
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                }
                if (text.size()>budget.blob_bytes) budget.deny_blob(text.size(),inst.span);
                budget.ensure({0,text.size()},budget.used,inst.span);
                bind(frame,inst.result.id,Value::blob(Type::text(),std::move(text)),budget,inst.span);
            } else if (inst.op==Op::VariantText) {
                const auto& name=args[0]->type.fields.at(args[0]->bits.getZExtValue());
                if (name.size()>budget.blob_bytes) budget.deny_blob(name.size(),inst.span);
                budget.ensure({0,name.size()},budget.used,inst.span);
                bind(frame,inst.result.id,Value::blob(Type::text(),name),budget,inst.span);
            } else if (inst.op==Op::CharText) {
                auto scalar=static_cast<std::uint32_t>(args[0]->bits.getZExtValue());
                auto size=scalar<0x80?1u:scalar<0x800?2u:scalar<0x10000?3u:4u;
                if (size>budget.blob_bytes) budget.deny_blob(size,inst.span);
                budget.ensure({0,size},budget.used,inst.span);
                std::string text;utf8::append_scalar(text,scalar);
                bind(frame,inst.result.id,Value::blob(Type::text(),std::move(text)),budget,inst.span);
            } else if (inst.op==Op::TaskGroup) {
                if (stack.size()>=limits.call_depth) throw Diagnostic("E_LIMIT","call depth limit exceeded",inst.span);
                const auto& module=code.resolve(frame.slot);
                struct Job {
                    CodeContext code;
                    std::uint32_t slot;
                    const Function* target;
                    ExecutionLimits limits;
                    Arguments inputs{};
                    ExecutionMetrics metrics{};
                    std::optional<Value> output{};
                    std::exception_ptr failure{};
                    bool propagate{};
                    FileAccess access{FileAccess::Unavailable};
                    bool client{};
                    const Span* site{};
                };
                const auto n=inst.task_callees.size();
                detail::TaskReads reads(inst,[&](const auto& name)->const Function& {return module.function(name);});
                std::vector<Job> jobs;
                jobs.reserve(n);
                unsigned offset=0;
                for (unsigned i=0;i<n;++i) {
                    auto& target=module.function(inst.task_callees[i]);
                    auto child=limits;
                    auto share=[&](auto total){return tasks::share(total,i,n);};
                    if (limits.steps!=UINT64_MAX) child.steps=share(limits.steps);
                    child.file_io_bytes=reads.share(file_remaining,i);
                    child.bigint_live_bytes=share(budget.limit.bigint-budget.used.bigint);
                    child.blob_live_bytes=share(budget.limit.blob-budget.used.blob);
                    child.list_live_bytes=share(budget.limit.list-budget.used.list);
                    if (limits.list_work_bytes!=SIZE_MAX) child.list_work_bytes=share(budget.list_work);
                    child.call_depth-=stack.size();
                    Job job{code,frame.slot,&target,child};
                    job.site=i<inst.argument_sites.size()?&inst.argument_sites[i]:&inst.span;
                    job.propagate=inst.joins.propagates(i);
                    job.client=process_access==ProcessAccess::Local;
                    if (reads.enabled(i) && file_access!=FileAccess::Unavailable) job.access=FileAccess::Local;
                    for (std::size_t j=0;j<target.parameters.size();++j) job.inputs.push_back(args[offset++]);
                    jobs.push_back(std::move(job));
                }
                auto worker=[](void* context,uint32_t index) {
                    auto& job=static_cast<Job*>(context)[index];
                    try {
                        job.output=execute(job.code,job.slot,*job.target,{},job.limits,&job.metrics,nullptr,
                                           job.access,ProcessAccess::Unavailable,&job.limits,&job.inputs,job.client,nullptr,job.site);
                    } catch (...) {job.failure=std::current_exception();}
                    return uint32_t(job.failure || (job.propagate && !job.output->bits.isZero()));
                };
                if (syntrel_tasks_run(worker,jobs.data(),n)!=SYNTREL_OK)
                    throw Diagnostic("E_LIMIT","cannot start scoped workers",inst.span);
                const bool count_steps=limits.steps!=UINT64_MAX;
                const bool count_files=reads.mask && file_remaining!=UINT64_MAX;
                if (count_steps) limits.steps=0;
                if (count_files) file_remaining=0;
                std::vector<Value> outputs;
                outputs.reserve(n);
                Charge peaks=budget.used;
                std::exception_ptr worker_failure;
                bool propagated=false;
                for (std::size_t i=0;i<n;++i) {
                    auto& job=jobs[i];
                    peaks+={job.metrics.peak_bigint_bytes,job.metrics.peak_blob_bytes,job.metrics.peak_list_bytes};
                    auto spent=propagated?(limits.list_work_bytes==SIZE_MAX?0:job.limits.list_work_bytes)
                                         :job.metrics.list_work_bytes;
                    budget.list_work-=std::min(budget.list_work,spent);
                    if (costs && spent) budget.record(inst.span,"task group","worker budget",spent);
                    if (metrics) metrics->list_work_bytes+=spent;
                    if (propagated) continue;
                    if (job.failure) {
                        // Settle all reserved shares and peaks before reporting
                        // the first observed failure, as in the managed runtime.
                        worker_failure=job.failure;
                        propagated=true;
                        continue;
                    }
                    if (count_steps) limits.steps+=job.limits.steps;
                    if (count_files) file_remaining+=job.limits.file_io_bytes;
                    if (job.propagate && !job.output->bits.isZero()) {
                        propagated=true;
                        outputs.clear();
                        const auto& target=inst.result.type.type_arguments[1];
                        auto& error=job.output->elements.at(0);
                        if (error.type!=target) {
                            auto cause=inferred_errors(error.type)?std::move(error.elements.at(0)):std::move(error);
                            auto tag=error_tag(target,cause.type).value();
                            std::vector<Value> fields;
                            fields.push_back(std::move(cause));
                            error=Value::variant(target,tag,std::move(fields));
                        }
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,std::move(job.output->elements)),budget,inst.span);
                        continue;
                    }
                    outputs.push_back(job.propagate?std::move(job.output->elements[0]):std::move(*job.output));
                }
                if (metrics) {
                    metrics->peak_bigint_bytes=std::max(metrics->peak_bigint_bytes,peaks.bigint);
                    metrics->peak_blob_bytes=std::max(metrics->peak_blob_bytes,peaks.blob);
                    metrics->peak_list_bytes=std::max(metrics->peak_list_bytes,peaks.list);
                }
                if (worker_failure) std::rethrow_exception(worker_failure);
                if (outputs.size()==n) {
                    auto tuple=Value::tuple(std::move(outputs));
                    if (inst.result.type.is_result()) {
                        std::vector<Value> fields;
                        fields.push_back(std::move(tuple));
                        tuple=Value::variant(inst.result.type,0,std::move(fields));
                    }
                    bind(frame,inst.result.id,std::move(tuple),budget,inst.span);
                }
            } else if (opens_stream(inst.op)) {
                const bool standard=inst.op==Op::StdinBegin;
                const auto index=standard?0u:1u;
                const bool sized=args.size()>index && args[index]->type==Type::natural(64);
                auto size=sized?args[index]->bits.getZExtValue():files::automatic_chunk_size(budget.blob_bytes);
                std::optional<uint32_t> timeout;
                if (standard && args.size()>std::size_t(sized)) timeout=timeout_value(*args.back());
                if (sized && !size) throw Diagnostic("E_ARGUMENT","file chunk size must be positive",inst.span);
                auto opened=file_access==FileAccess::Unavailable || (inst.op==Op::StdinBegin?
                    files::begin_stdin(streams,size,budget.blob_bytes,file_access==FileAccess::LocalWithStdin,timeout):
                    files::begin(streams,args[0]->data,size,budget.blob_bytes));
                if (!opened)
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                bind(frame,inst.result.id,Value::unit(),budget,inst.span);
            } else if (inst.op==Op::StreamBind) {
                auto token=files::bind_reader(streams,*inst.index,args.empty()?UINT64_MAX:args[0]->bits.getZExtValue());
                auto value=Value::integer(Type::natural(64),llvm::APInt(64,token));
                bind(frame,inst.result.id,Value::distinct(inst.result.type,std::move(value)),budget,inst.span);
            } else if (inst.op==Op::StreamEnd || inst.op==Op::StreamEndParent) {
                if (inst.op==Op::StreamEndParent) files::end_parent(streams);
                else files::end(streams);
                bind(frame,inst.result.id,Value::unit(),budget,inst.span);
            } else if (inst.op==Op::StreamNext || inst.op==Op::StreamLineNext || inst.op==Op::ReaderNext) {
                const auto& payload_type=inst.result.type.type_arguments[0].type_arguments[0];
                const auto space=budget.limit.blob-budget.used.blob;
                auto mode=inst.op==Op::StreamLineNext?SYNTREL_READ_LINE:
                    payload_type.is_text()?SYNTREL_READ_TEXT:SYNTREL_READ_BYTES;
                auto chunk=inst.op==Op::ReaderNext?
                    files::read_bound(streams,space,file_remaining,args[0]->elements[0].bits.getZExtValue(),payload_type.is_text()):
                    files::pull(streams,space,file_remaining,inst.index.value_or(0),mode,
                    args.empty()?UINT64_MAX:args[0]->bits.getZExtValue());
                if (chunk.status==SYNTREL_FILE_BUDGET)
                    throw Diagnostic("E_LIMIT","file I/O byte budget exhausted",inst.span);
                if (chunk.status==SYNTREL_FILE_MEMORY)
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                const auto& option=inst.result.type;
                const auto& item=option.type_arguments[0];
                std::vector<Value> fields;
                if (chunk.status!=SYNTREL_FILE_OK || chunk.empty_line || !chunk.bytes.empty()) {
                    std::vector<Value> payload;
                    if (chunk.status==SYNTREL_FILE_OK) payload.push_back(Value::blob(payload_type,std::move(chunk.bytes)));
                    else {
                        std::vector<Value> detail;
                        if (chunk.status==SYNTREL_FILE_INVALID_UTF8)
                            detail.push_back(Value::integer(Type::natural(64),llvm::APInt(64,chunk.offset)));
                        payload.push_back(Value::variant(Type::file_error(),chunk.status==SYNTREL_FILE_TIMED_OUT?SYNTREL_FILE_TIMEOUT_TAG:chunk.status-1,std::move(detail)));
                    }
                    fields.push_back(Value::variant(item,chunk.status==SYNTREL_FILE_OK?0:1,std::move(payload)));
                }
                auto tag=fields.empty()?0:1;
                bind(frame,inst.result.id,Value::variant(option,tag,std::move(fields)),budget,inst.span);
            } else if (inst.op==Op::ReadGroup) {
                const auto& result=inst.result.type;
                const bool propagate=result.is_result();
                const auto& tuple=propagate?result.type_arguments[0]:result;
                std::string_view paths[16];
                files::ReadResult outcomes[16]{};
                uint32_t mask=0;
                for (unsigned i=0;i<args.size();++i) {
                    paths[i]=args[i]->data;
                    const auto& field=tuple.elements[i];
                    if ((inst.joins.propagates(i)?field:field.type_arguments[0]).is_text()) mask|=1u<<i;
                    outcomes[i].status=SYNTREL_FILE_UNAVAILABLE;
                }
                if (file_access!=FileAccess::Unavailable)
                    files::read_group_masked(paths,args.size(),mask,inst.joins.checked,budget.blob_bytes,
                                      budget.limit.blob-budget.used.blob,file_remaining,outcomes);
                // Move potentially large byte buffers into the variant. An
                // initializer_list would copy the payload through const Value.
                auto wrap=[](const Type& type,uint32_t tag,Value value) {
                    std::vector<Value> payload;
                    payload.push_back(std::move(value));
                    return Value::variant(type,tag,std::move(payload));
                };
                std::vector<Value> fields;
                fields.reserve(args.size());
                for (unsigned i=0;i<args.size();++i) {
                    auto& outcome=outcomes[i];
                    const auto& field=tuple.elements[i];
                    if (outcome.status>=SYNTREL_FILE_BUDGET)
                        throw Diagnostic("E_LIMIT",outcome.status==SYNTREL_FILE_BUDGET?
                            "file I/O byte budget exhausted":"file task resources exhausted",inst.span);
                    if (outcome.status==SYNTREL_FILE_OK) {
                        auto blob=Value::blob(inst.joins.propagates(i)?field:field.type_arguments[0],std::move(outcome.bytes));
                        if (inst.joins.propagates(i)) fields.push_back(std::move(blob));
                        else fields.push_back(wrap(field,0,std::move(blob)));
                    } else {
                        std::vector<Value> payload;
                        if (outcome.status==SYNTREL_FILE_INVALID_UTF8)
                            payload.push_back(Value::integer(Type::natural(64),llvm::APInt(64,outcome.offset)));
                        auto error=Value::variant(Type::file_error(),outcome.status-1,std::move(payload));
                        if (inst.joins.propagates(i)) {
                            bind(frame,inst.result.id,wrap(result,1,std::move(error)),budget,inst.span);
                            break;
                        }
                        fields.push_back(wrap(field,1,std::move(error)));
                    }
                }
                if (fields.size()==args.size()) {
                    auto value=Value::tuple(std::move(fields));
                    if (propagate) value=wrap(result,0,std::move(value));
                    bind(frame,inst.result.id,std::move(value),budget,inst.span);
                }
            } else if (inst.op==Op::Child) {
                const auto& a=*args[0];
                child_process::Reply reply;
                if (process_access==ProcessAccess::Local) {
                    if (args.size()==5) {
                        if (!limits.process_attempts)
                            throw Diagnostic("E_LIMIT","process capture attempt budget exhausted",inst.span);
                        --limits.process_attempts;
                        auto items=args[1]->items();
                        auto argument=[](const void* input,std::size_t i)->std::string_view {
                            return static_cast<const Value*>(input)[i].data;
                        };
                        auto input=args[3]->data.bytes();
                        std::shared_ptr<void> pin;
                        if (!input.empty()) {
                            auto bytes=charge(*args[3]);
                            budget.add(bytes,inst.span);
                            pin={&budget,[bytes](Budget* owner){owner->used-=bytes;}};
                        }
                        reply=child_process::start(children,{a.data.bytes(),items.data(),items.size(),argument},
                            input,timeout_value(*args[2]),args[4]->bits.getZExtValue(),std::move(pin));
                    } else if (args.size()==2) {
                        reply=child_process::pull(children,a.bits.getZExtValue(),timeout_value(*args[1]),budget.blob_bytes);
                    } else child_process::release(children,a.bits.getZExtValue());
                }
                if (reply.status==SYNTREL_CHILD_MEMORY)
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                auto number=[](uint64_t n){return Value::integer(Type::natural(64),llvm::APInt(64,n));};
                std::vector<Value> fields{number(reply.status),number(reply.value)};
                if (args.size()==2) fields.push_back(Value::blob(Type::bytes(),std::move(reply.bytes)));
                bind(frame,inst.result.id,Value::tuple(std::move(fields)),budget,inst.span);
            } else if (inst.op==Op::ProcessPipeline) {
                const auto& result=inst.result.type;
                const auto& error=result.type_arguments[1];
                auto fail_pipeline=[&](uint32_t tag,std::vector<Value> fields={}) {
                    auto cause=Value::variant(error,tag,std::move(fields));
                    bind(frame,inst.result.id,Value::variant(result,1,{std::move(cause)}),budget,inst.span);
                };
                if (process_access!=ProcessAccess::Local) {fail_pipeline(0);continue;}
                auto rows=args[0]->items();
                if (rows.empty()) {fail_pipeline(1);continue;}
                if (rows.size()>limits.process_attempts)
                    throw Diagnostic("E_LIMIT","process capture attempt budget exhausted",inst.span);
                limits.process_attempts-=rows.size();
                std::vector<child_process::Command> stages;
                stages.reserve(rows.size());
                auto argument=[](const void* row,std::size_t index)->std::string_view {
                    return static_cast<const Value*>(row)[index+1].data;
                };
                for (auto& row:rows) {
                    auto words=row.items();
                    stages.push_back({words.empty()?std::string_view{}:std::string_view(words.front().data),
                        words.data(),words.empty()?0:words.size()-1,argument});
                }
                auto outcome=child_process::pipeline(stages,timeout_value(*args[1]),
                    args.size()==4?std::min<uint64_t>(budget.blob_bytes,args[3]->bits.getZExtValue()):budget.blob_bytes,
                    budget.limit.blob-budget.used.blob,
                    args.size()>2?std::string_view(args[2]->data):std::string_view{});
                if (outcome.status==SYNTREL_CHILD_MEMORY)
                    throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                if (outcome.status==SYNTREL_CHILD_UNAVAILABLE) {fail_pipeline(0);continue;}
                if (outcome.status!=SYNTREL_CHILD_OK) {
                    std::vector<Value> fields;
                    if (outcome.status==SYNTREL_CHILD_INVALID_ARGUMENT)
                        fields.push_back(Value::integer(Type::natural(64),llvm::APInt(64,outcome.argument_index)));
                    auto cause=Value::variant(Type::process_error(),outcome.status-1,std::move(fields));
                    if (outcome.stage==UINT64_MAX) fail_pipeline(3,{std::move(cause)});
                    else fail_pipeline(2,{Value::integer(Type::natural(64),llvm::APInt(64,outcome.stage)),std::move(cause)});
                    continue;
                }
                std::vector<Value> statuses;
                for (auto& status:outcome.statuses) {
                    unsigned bits=status.signaled?32:8;
                    auto detail=status.signaled?status.signal:status.code;
                    statuses.push_back(Value::variant(Type::process_status(),status.signaled,
                        {Value::integer(Type::natural(bits),llvm::APInt(bits,detail))}));
                }
                const auto& output=result.type_arguments[0];
                auto list=Value::list(output.elements[0],std::move(statuses));
                budget.ensure(charge(list),budget.used,inst.span);
                budget.spend_list(charge(list),inst);
                std::vector<Value> fields;
                fields.push_back(std::move(list));
                fields.push_back(Value::blob(Type::bytes(),std::move(outcome.standard_output)));
                fields.push_back(Value::blob(Type::bytes(),std::move(outcome.standard_error)));
                std::vector<Value> payload;
                payload.push_back(Value::product(output,std::move(fields)));
                bind(frame,inst.result.id,Value::variant(result,0,std::move(payload)),budget,inst.span);
            } else if (!args.empty() && args[0]->type.is_blob()) {
                const auto& a=*args[0];
                switch (inst.op) {
                case Op::JoinList: case Op::TextJoin: {
                    bool from_list=inst.op==Op::JoinList;
                    auto items=from_list?args[1]->items():std::span<const Value>{};
                    auto count=from_list?items.size():args.size();
                    auto separator=from_list?std::string_view(a.data):std::string_view{};
                    auto part=[&](std::size_t i)->std::string_view {
                        return from_list?items[i].data:args[i]->data;
                    };
                    std::uint64_t needed=0;
                    bool minimum=false;
                    auto size=sequence::join_size(count,separator,budget.blob_bytes,part,&needed,&minimum);
                    if (!size) budget.deny_blob(needed,inst.span,minimum);
                    budget.ensure({0,std::max<std::size_t>(1,*size)},budget.used,inst.span,detail::LiveCharge::Join);
                    std::string output;
                    try {
                        sequence::append_join(output,*size,count,separator,part);
                    } catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    if (costs) budget.record(inst.span,inst.result.type.is_text()?"Text join":"Bytes join","output",output.size());
                    bind(frame,inst.result.id,Value::blob(inst.result.type,std::move(output)),budget,inst.span);
                    break;
                }
                case Op::Add: {
                    const auto& b=*args[1];
                    if (a.data.size()>budget.blob_bytes || b.data.size()>budget.blob_bytes-a.data.size())
                        budget.deny_blob(std::uint64_t(a.data.size())+b.data.size(),inst.span);
                    budget.ensure({0,std::max<std::size_t>(1,a.data.size()+b.data.size())},budget.used,inst.span,detail::LiveCharge::Concat);
                    if (costs) budget.record(inst.span,a.type.is_text()?"Text concat":"Bytes concat","output",a.data.size()+b.data.size());
                    bind(frame,inst.result.id,Value::blob(a.type,a.data.bytes()+b.data.bytes()),budget,inst.span);break;
                }
                case Op::Index: case Op::GetIndex: {
                    if (inst.literal) budget.verify_bits(*inst.literal,inst.span);
                    const auto& index=inst.literal?*inst.literal:*args[1];
                    auto element=sequence::index(a.data,a.type.is_text(),normalized_index(index));
                    if (!element) {
                        if (inst.op==Op::Index)
                            throw index_error(index,a.type.is_text()?a.data.scan().scalars:a.data.size(),inst.span,a.type.is_text());
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                    } else {
                        auto value=a.type.is_text()?Value::character(*element):Value::integer(Type::natural(8),llvm::APInt(8,*element));
                        if (inst.op==Op::GetIndex) value=Value::variant(inst.result.type,1,{std::move(value)});
                        bind(frame,inst.result.id,std::move(value),budget,inst.span);
                    }
                    break;
                }
                case Op::Slice: case Op::TrySlice: {
                    std::int64_t bounds[3]{};
                    std::size_t arg=1;
                    for (unsigned i=0;i<3;++i) if (*inst.index&(1u<<i)) bounds[i]=normalized_index(*args[arg++]);
                    auto units=a.type.is_text()?a.data.scan().scalars:a.data.size();
                    auto [p,unicode]=sequence::blob_plan(a.data,units,*inst.index,bounds[0],bounds[1],bounds[2]);
                    if (p.error!=sequence::Error::None) {
                        bool bounds_error=p.error==sequence::Error::Bounds;
                        if (inst.op==Op::Slice) throw Diagnostic(bounds_error?"E_INDEX":"E_SLICE",
                            bounds_error?sequence_bounds_message(true,a.type.is_text()):"slice step must not be zero",inst.span);
                        auto error=Value::variant(Type::sequence_error(),bounds_error?0:1,{});
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(error)}),budget,inst.span);
                    } else {
                        auto size=sequence::output_size(a.data,unicode,p);
                        if (size>budget.blob_bytes) budget.deny_blob(size,inst.span);
                        budget.ensure({0,std::max<std::size_t>(1,size)},budget.used,inst.span);
                        std::string data;data.reserve(size);
                        sequence::walk(a.data,unicode,p,[&](auto piece){data.append(piece);});
                        if (costs) budget.record(inst.span,a.type.is_text()?"Text slice":"Bytes slice","output",size);
                        auto value=Value::blob(a.type,std::move(data));
                        if (inst.op==Op::TrySlice) value=Value::variant(inst.result.type,0,{std::move(value)});
                        bind(frame,inst.result.id,std::move(value),budget,inst.span);
                    }
                    break;
                }
                case Op::StartsWith: case Op::EndsWith: case Op::ContainsText: {
                    const auto& part=inst.literal?inst.literal->data:args[1]->data;
                    bool found=inst.op==Op::ContainsText?
                        sequence::find_bytes(a.data,part,0).has_value():
                        sequence::matches_edge(a.data,part,inst.op==Op::EndsWith);
                    bind(frame,inst.result.id,Value::boolean(found),budget,inst.span);
                    break;
                }
                case Op::StripPrefix: case Op::StripSuffix: {
                    const bool suffix=inst.op==Op::StripSuffix;
                    const auto& part=inst.literal?inst.literal->data:args[1]->data;
                    if (!sequence::matches_edge(a.data,part,suffix)) {
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                        break;
                    }
                    const auto length=a.data.size()-part.size();
                    budget.ensure({0,std::max<std::size_t>(1,length)},budget.used,inst.span);
                    try {
                        auto data=part.empty()?a.data:BlobData(a.data.bytes().substr(suffix?0:part.size(),length));
                        auto rest=Value::blob(a.type,std::move(data));
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(rest)}),budget,inst.span);
                    } catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    break;
                }
                case Op::SplitOnce: case Op::RSplitOnce: {
                    const auto& sep=inst.literal?inst.literal->data:args[1]->data;
                    auto hit=sequence::split_once(a.data,sep,inst.op==Op::RSplitOnce);
                    if (!hit) {
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                        break;
                    }
                    const auto after=*hit+sep.size();
                    budget.ensure({0,std::max<std::size_t>(1,*hit)+std::max<std::size_t>(1,a.data.size()-after)},
                                  budget.used,inst.span);
                    try {
                        auto pair=Value::tuple({Value::blob(a.type,a.data.bytes().substr(0,*hit)),
                                                Value::blob(a.type,a.data.bytes().substr(after))});
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(pair)}),budget,inst.span);
                    } catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    break;
                }
                case Op::TextByteSlice: case Op::TrimText: {
                    bool slice=inst.op==Op::TextByteSlice;
                    std::uint64_t start,stop;
                    if (slice) {
                        start=args[1]->bits.getZExtValue();
                        stop=args[2]->bits.getZExtValue();
                        if (!sequence::text_byte_range(a.data,start,stop)) {
                            bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                            break;
                        }
                    } else std::tie(start,stop)=sequence::text_bounds(a.data,0,true);
                    budget.ensure({0,std::max<std::size_t>(1,stop-start)},budget.used,inst.span);
                    try {
                        auto data=stop-start==a.data.size()?a.data:BlobData(a.data.bytes().substr(start,stop-start));
                        auto field=Value::blob(Type::text(),std::move(data));
                        if (slice) field=Value::variant(inst.result.type,1,{std::move(field)});
                        bind(frame,inst.result.id,std::move(field),budget,inst.span);
                    } catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    break;
                }
                case Op::AsciiLower: {
                    budget.ensure({0,std::max<std::size_t>(1,a.data.size())},budget.used,inst.span);
                    std::string output;
                    try {output=a.data;}
                    catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    for (auto& ch:output) ch=sequence::ascii_lower(ch);
                    bind(frame,inst.result.id,Value::blob(Type::text(),std::move(output)),budget,inst.span);
                    break;
                }
                case Op::EqIgnoreAsciiCase: {
                    const auto& pattern=inst.literal?inst.literal->data:args[1]->data;
                    const auto pos=inst.literal?1u:2u;
                    bool equal=args.size()==pos?sequence::eq_ignore_ascii_case(a.data,pattern):
                        sequence::eq_ignore_ascii_case(a.data,pattern,args[pos]->bits.getZExtValue(),
                                                       args[pos+1]->bits.getZExtValue());
                    bind(frame,inst.result.id,Value::boolean(equal),budget,inst.span);
                    break;
                }
                case Op::PreviousField: case Op::TextBounds: {
                    bool trim=args.size()==1;
                    auto offset=trim?0:args[1]->bits.getZExtValue();
                    auto [start,stop]=inst.op==Op::PreviousField?sequence::previous_field(a.data,offset):
                        sequence::text_bounds(a.data,offset,trim);
                    auto index=[](auto n){return Value::integer(Type::natural(64),llvm::APInt(64,n));};
                    auto pair=Value::tuple({index(start),index(stop)});
                    if (!trim) pair=start==stop?Value::variant(inst.result.type,0,{}):
                        Value::variant(inst.result.type,1,{std::move(pair)});
                    bind(frame,inst.result.id,std::move(pair),budget,inst.span);
                    break;
                }
                case Op::TextNext: {
                    auto next=sequence::text_next(a.data,args[1]->bits.getZExtValue());
                    if (!next) throw Diagnostic("E_INDEX","invalid Text iteration cursor",inst.span);
                    bind(frame,inst.result.id,Value::tuple({Value::character(next->scalar),
                        Value::integer(Type::natural(64),llvm::APInt(64,next->next))}),budget,inst.span);
                    break;
                }
                case Op::SkipAnyByte:
                case Op::FindAnyByte:
                    if (inst.literal) {
                        auto start=args.size()>=2?args[1]->bits.getZExtValue():0;
                        auto end=args.size()==3?args[2]->bits.getZExtValue():a.data.size();
                        if (end>a.data.size()) end=inst.op==Op::SkipAnyByte?a.data.size():0;
                        auto offset=std::min<std::uint64_t>(start,end);
                        const auto& table=inst.literal->data.bytes();
                        const bool skip=inst.op==Op::SkipAnyByte;
                        const auto& bytes=a.data.bytes();
                        while (offset<end && table[static_cast<unsigned char>(bytes[offset])]==skip)
                            ++offset;
                        auto index=Value::integer(Type::natural(64),llvm::APInt(64,offset));
                        if (skip) bind(frame,inst.result.id,std::move(index),budget,inst.span);
                        else bind(frame,inst.result.id,offset==end?Value::variant(inst.result.type,0,{}):
                                  Value::variant(inst.result.type,1,{std::move(index)}),budget,inst.span);
                        break;
                    }
                    if (inst.op==Op::SkipAnyByte) {
                        auto start=args.size()>=3?args[2]->bits.getZExtValue():0;
                        auto stop=args.size()==4?args[3]->bits.getZExtValue():a.data.size();
                        auto end=sequence::skip_any_range(a.data,args[1]->data,start,stop);
                        bind(frame,inst.result.id,Value::integer(inst.result.type,llvm::APInt(64,end)),budget,inst.span);
                        break;
                    }
                    [[fallthrough]];
                case Op::FindBytes: case Op::RFindBytes: {
                    const bool reverse=inst.op==Op::RFindBytes;
                    const auto& pattern=inst.literal?inst.literal->data:args[1]->data;
                    const auto pos=inst.literal?1u:2u;
                    auto bound=args.size()>pos?args[pos]->bits.getZExtValue():(reverse?a.data.size():0);
                    auto search=reverse?sequence::rfind_bytes:inst.op==Op::FindBytes?sequence::find_bytes:sequence::find_any_byte;
                    auto hit=args.size()==pos+2?
                        (inst.op==Op::FindAnyByte?
                            sequence::find_any_range(a.data,pattern,bound,args[pos+1]->bits.getZExtValue()):
                            sequence::find_range(a.data,pattern,bound,args[pos+1]->bits.getZExtValue(),reverse)):
                        a.type.is_text()?sequence::find_text_offset(a.data,pattern,bound,reverse):
                                              search(a.data,pattern,bound);
                    auto result=hit?Value::variant(inst.result.type,1,{Value::integer(Type::natural(64),llvm::APInt(64,*hit))}):
                                    Value::variant(inst.result.type,0,{});
                    bind(frame,inst.result.id,std::move(result),budget,inst.span);
                    break;
                }
                case Op::JsonReadString: case Op::JsonQuote: {
                    const bool quote=inst.op==Op::JsonQuote;
                    auto start=quote?0:args[1]->bits.getZExtValue();
                    auto token=quote?std::optional<json_string::Token>{}:json_string::read(a.data,start);
                    if (!quote && !token) {
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,{}),budget,inst.span);
                        break;
                    }
                    auto size=quote?json_string::quote(a.data):token->bytes;
                    if (size>budget.blob_bytes) budget.deny_blob(size,inst.span);
                    budget.ensure({0,std::max<std::size_t>(1,size)},budget.used,inst.span);
                    std::string output;
                    try {
                        output.reserve(size);
                        if (quote) json_string::quote(a.data,&output);
                        else if (token->verbatim(start)) output.assign(a.data,start+1,size);
                        else json_string::read(a.data,start,&output);
                    } catch (const std::bad_alloc&) {
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    auto result=Value::blob(Type::text(),std::move(output));
                    if (!quote) {
                        std::vector<Value> fields;
                        fields.push_back(std::move(result));
                        fields.push_back(Value::integer(Type::natural(64),llvm::APInt(64,token->next)));
                        std::vector<Value> payload;
                        payload.push_back(Value::tuple(std::move(fields)));
                        result=Value::variant(inst.result.type,1,std::move(payload));
                    }
                    bind(frame,inst.result.id,std::move(result),budget,inst.span);
                    break;
                }
                case Op::CountByte: {
                    auto byte=static_cast<unsigned char>(args[1]->bits.getZExtValue());
                    auto count=std::count_if(a.data.begin(),a.data.end(),[byte](unsigned char c){return c==byte;});
                    bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,count)),budget,inst.span);
                    break;
                }
                case Op::ByteLength: case Op::ScalarLength: {
                    auto size=inst.op==Op::ByteLength?a.data.size():a.data.scan().scalars;
                    bind(frame,inst.result.id,Value::integer(Type::natural(64),llvm::APInt(64,size)),budget,inst.span);break;
                }
                case Op::EncodeUtf8:
                    budget.ensure(charge(a),budget.used,inst.span);
                    bind(frame,inst.result.id,Value::blob(Type::bytes(),a.data),budget,inst.span);break;
                case Op::ConsoleWrite: case Op::ConsoleWriteLine: case Op::ConsoleWriteBytes:
                case Op::StderrWrite: case Op::StderrWriteLine: case Op::StderrWriteBytes: {
                    uint64_t written=0;
                    auto code=syntrel_console_write_to(&console,writes_stderr(inst.op)?SYNTREL_CONSOLE_STDERR:SYNTREL_CONSOLE_STDOUT,
                        reinterpret_cast<const uint8_t*>(a.data.data()),
                        a.data.size(),writes_line(inst.op),&written);
                    Value value=Value::unit();
                    if (code==SYNTREL_CONSOLE_OK)
                        value=Value::variant(inst.result.type,0,{Value::unit()});
                    else if (code==SYNTREL_CONSOLE_UNAVAILABLE)
                        value=Value::variant(inst.result.type,1,{Value::variant(Type::console_error(),0,{})});
                    else if (code==SYNTREL_CONSOLE_FAILED)
                        value=Value::variant(inst.result.type,1,{Value::variant(Type::console_error(),1,{
                            Value::integer(Type::natural(64),llvm::APInt(64,written))})});
                    else if (code==SYNTREL_CONSOLE_BUDGET)
                        throw Diagnostic("E_LIMIT","console I/O byte budget exhausted",inst.span);
                    else throw Diagnostic("E_IO_PROTOCOL","console sink violated the invocation contract",inst.span);
                    bind(frame,inst.result.id,std::move(value),budget,inst.span);
                    break;
                }
                case Op::ProcessCapture: {
                    child_process::Capture outcome;
                    if (process_access==ProcessAccess::Local) {
                        if (!limits.process_attempts)
                            throw Diagnostic("E_LIMIT","process capture attempt budget exhausted",inst.span);
                        --limits.process_attempts;
                        auto items=args[1]->items();
                        auto argument_at=[](const void* input,std::size_t i)->std::string_view {
                            return static_cast<const Value*>(input)[i].data;
                        };
                        outcome=child_process::capture(a.data,items.data(),items.size(),argument_at,
                            timeout_value(*args[2]),args.size()==5?std::min<uint64_t>(budget.blob_bytes,args[4]->bits.getZExtValue()):budget.blob_bytes,
                            budget.limit.blob-budget.used.blob,
                            args.size()>3?std::string_view(args[3]->data):std::string_view{});
                    }
                    if (outcome.status==SYNTREL_CHILD_MEMORY)
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    std::vector<Value> payload;
                    const bool ok=outcome.status==SYNTREL_CHILD_OK;
                    if (ok) {
                        auto detail=outcome.signaled?32:8;
                        auto status=Value::variant(Type::process_status(),outcome.signaled,{
                            Value::integer(Type::natural(detail),llvm::APInt(detail,outcome.detail))});
                        std::vector<Value> fields;
                        fields.push_back(std::move(status));
                        fields.push_back(Value::blob(Type::bytes(),std::move(outcome.standard_output)));
                        fields.push_back(Value::blob(Type::bytes(),std::move(outcome.standard_error)));
                        payload.push_back(Value::product(Type::process_output(),std::move(fields)));
                    } else {
                        std::vector<Value> fields;
                        if (outcome.status==SYNTREL_CHILD_INVALID_ARGUMENT)
                            fields.push_back(Value::integer(Type::natural(64),llvm::APInt(64,outcome.argument_index)));
                        payload.push_back(Value::variant(Type::process_error(),outcome.status-1,std::move(fields)));
                    }
                    bind(frame,inst.result.id,Value::variant(inst.result.type,ok?0:1,std::move(payload)),budget,inst.span);
                    break;
                }
                case Op::TcpClient: case Op::Tcp: {
                    tcp::Reply reply;
                    if (process_access==ProcessAccess::Local || (allow_client && inst.op==Op::TcpClient)) {
                        struct Input {
                            Budget& budget;
                            const Value& value;
                            const Span& span;
                            const Value* tail;
                        } input{budget,a,inst.span,args.size()==4?args[3]:nullptr};
                        auto pin=[](void* state) -> std::shared_ptr<const char> {
                            auto& in=*static_cast<Input*>(state);
                            auto bytes=charge(in.value);
                            if (in.tail) bytes+=charge(*in.tail);
                            in.budget.add(bytes,in.span);
                            // The execution-local socket registry dies before budget.
                            return {in.value.data.data(),[data=in.value.data,tail=in.tail?in.tail->data:in.value.data,&budget=in.budget,bytes](const char*) {
                                (void)data;
                                (void)tail;
                                budget.used-=bytes;
                            }};
                        };
                        auto reserve=[](void* state,uint64_t size) -> std::shared_ptr<void> {
                            auto& in=*static_cast<Input*>(state);
                            in.budget.add({0,static_cast<size_t>(size),0},in.span);
                            return {&in.budget,[size](Budget* budget){budget->used.blob-=size;}};
                        };
                        tcp::ReadBudget read{budget.blob_bytes,file_access==FileAccess::Unavailable?nullptr:&file_remaining,
                                             &input,reserve};
                        if (args.size()==6) {
                            using Blob=decltype(a.data);
                            struct Write {
                                Budget& budget;
                                const Span& span;
                                std::vector<Blob> blobs;
                                Charge charge{};
                            } write{budget,inst.span,{}};
                            tcp::Commit commit;
                            commit.expected=args[3]->bits.getZExtValue();
                            auto retain=[&](const Value& part) {
                                write.blobs.push_back(part.data);
                                write.charge+=charge(part);
                            };
                            retain(a);
                            retain(*args[4]);
                            for (const auto& item:args[5]->items()) retain(item);
                            commit.prefix=write.blobs[1].bytes();
                            for (size_t i=2;i<write.blobs.size();++i) commit.blocks.push_back(write.blobs[i].bytes());
                            auto own=[](void* state)->std::shared_ptr<const char> {
                                auto& w=*static_cast<Write*>(state);
                                w.budget.add(w.charge,w.span);
                                const auto* path=w.blobs.front().data();
                                return {path,[blobs=std::move(w.blobs),&budget=w.budget,bytes=w.charge](const char*) {
                                    (void)blobs;
                                    budget.used-=bytes;
                                }};
                            };
                            reply=tcp::exchange(sockets,a.data.bytes(),args[1]->bits.getZExtValue(),
                                                args[2]->bits.getZExtValue(),{&write,own},{},read,&commit);
                        } else {
                            tcp::ReadRange range{};
                            if (args.size()==5) {
                                range={args[3]->bits.getZExtValue(),args[4]->bits.getZExtValue()};
                                read.range=&range;
                            }
                            reply=tcp::exchange(sockets,a.data.bytes(),args[1]->bits.getZExtValue(),
                                                args[2]->bits.getZExtValue(),{&input,pin},
                                                input.tail?input.tail->data.bytes():std::string_view{},read);
                        }
                        if (reply.status==17) throw Diagnostic("E_LIMIT","file I/O byte budget exhausted",inst.span);
                        if (reply.status==18) throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    }
                    auto number=[](uint64_t n){return Value::integer(Type::natural(64),llvm::APInt(64,n));};
                    bind(frame,inst.result.id,Value::tuple({number(reply.status),number(reply.value),
                        Value::blob(Type::bytes(),std::move(reply.bytes))}),budget,inst.span);
                    break;
                }
                case Op::FilesReadText: case Op::FilesReadBytes: case Op::FilesReadAt: case Op::FilesWriteText: case Op::FilesWriteBytes: case Op::FilesReplaceBytes: case Op::FilesAppendBytes: {
                    files::ReadResult outcome{SYNTREL_FILE_UNAVAILABLE};
                    if (file_access!=FileAccess::Unavailable) {
                        if (inst.op==Op::FilesReadAt)
                            outcome=files::read_at(a.data,args[1]->bits.getZExtValue(),args[2]->bits.getZExtValue(),
                                budget.blob_bytes,budget.limit.blob-budget.used.blob,file_remaining);
                        else if (is_file_read(inst.op))
                            outcome=files::read(a.data,args.size()==2?
                                std::min<uint64_t>(budget.blob_bytes,args[1]->bits.getZExtValue()):budget.blob_bytes,
                                budget.limit.blob-budget.used.blob,
                                file_remaining,inst.op==Op::FilesReadText);
                        else if (args[1]->type.is_list()) {
                            auto items=args[1]->items();
                            files::Blocks blocks{items.data(),items.size(),[](const void* src,std::size_t i)->std::string_view {
                                return static_cast<const Value*>(src)[i].data;
                            }};
                            if (inst.op==Op::FilesWriteBytes)
                                outcome.status=files::write_blocks(a.data,blocks,file_remaining,args.size()==3 && !args[2]->bits.isZero());
                            else
                                outcome.status=files::commit_blocks(a.data,blocks,file_remaining,args[2]->bits.getZExtValue(),
                                    args.size()==4?std::string_view(args[3]->data):std::string_view{},inst.op==Op::FilesReplaceBytes);
                        } else if (inst.op==Op::FilesAppendBytes || inst.op==Op::FilesReplaceBytes)
                            outcome.status=files::append(a.data,args[1]->data,file_remaining,args[2]->bits.getZExtValue(),
                                args.size()==4?std::string_view(args[3]->data):std::string_view{},inst.op==Op::FilesReplaceBytes);
                        else outcome.status=files::write(a.data,args[1]->data,file_remaining,
                            args.size()==3 && !args[2]->bits.isZero());
                    }
                    if (outcome.status==SYNTREL_FILE_BUDGET)
                        throw Diagnostic("E_LIMIT","file I/O byte budget exhausted",inst.span);
                    if (outcome.status==SYNTREL_FILE_MEMORY)
                        throw Diagnostic("E_LIMIT","Text/Bytes live payload budget exhausted",inst.span);
                    if (outcome.status==SYNTREL_FILE_OK || outcome.status==SYNTREL_FILE_SIZE_CHANGED) {
                        auto value=(inst.op==Op::FilesAppendBytes || inst.op==Op::FilesReplaceBytes)?Value::boolean(outcome.status==SYNTREL_FILE_OK):is_file_read(inst.op)?
                            Value::blob(inst.result.type.type_arguments[0],std::move(outcome.bytes)):Value::unit();
                        std::vector<Value> payload;
                        payload.push_back(std::move(value));
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,std::move(payload)),budget,inst.span);
                    } else {
                        std::vector<Value> payload;
                        if (outcome.status==SYNTREL_FILE_INVALID_UTF8)
                            payload.push_back(Value::integer(Type::natural(64),llvm::APInt(64,outcome.offset)));
                        auto tag=outcome.status==SYNTREL_FILE_NO_SPACE?SYNTREL_FILE_NO_SPACE_TAG:
                            outcome.status==SYNTREL_FILE_PUBLISHED_CLEANUP_ERROR?SYNTREL_FILE_PUBLISHED_CLEANUP_TAG:outcome.status-1;
                        auto error=Value::variant(Type::file_error(),tag,std::move(payload));
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(error)}),budget,inst.span);
                    }
                    break;
                }
                case Op::DecodeRange: case Op::DecodeUtf8: {
                    std::string_view bytes=a.data;
                    if (inst.op==Op::DecodeRange) {
                        auto start=args[1]->bits.getZExtValue(),size=args[2]->bits.getZExtValue();
                        if (start>bytes.size() || size>bytes.size()-start)
                            throw Diagnostic("E_INDEX","invalid UTF-8 byte range",inst.span);
                        bytes=bytes.substr(start,size);
                    }
                    const bool whole=bytes.size()==a.data.size();
                    auto scanned=whole?a.data.scan():utf8::scan(bytes);
                    if (!scanned.error) {
                        budget.ensure({0,std::max<std::size_t>(1,bytes.size())},budget.used,inst.span);
                        if (costs && inst.op==Op::DecodeRange) budget.record(inst.span,"Text decode","output",bytes.size());
                        auto text=Value::blob(Type::text(),whole?a.data:BlobData(std::string(bytes)));
                        bind(frame,inst.result.id,Value::variant(inst.result.type,0,{std::move(text)}),budget,inst.span);
                    } else {
                        auto offset=Value::integer(Type::natural(64),llvm::APInt(64,*scanned.error));
                        auto error=Value::variant(Type::encoding_error(),0,{std::move(offset)});
                        bind(frame,inst.result.id,Value::variant(inst.result.type,1,{std::move(error)}),budget,inst.span);
                    }
                    break;
                }
                case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual: case Op::Greater: case Op::GreaterEqual: {
                    int order=a.data.bytes().compare(inst.literal?inst.literal->data.bytes():args[1]->data.bytes());
                    bool equal=inst.op==Op::Equal?order==0:inst.op==Op::NotEqual?order!=0:inst.op==Op::Less?order<0:
                        inst.op==Op::LessEqual?order<=0:inst.op==Op::Greater?order>0:order>=0;
                    bind(frame,inst.result.id,Value::boolean(equal),budget,inst.span);break;
                }
                default:throw Diagnostic("E_INTERNAL","invalid verified Text/Bytes operation",inst.span);
                }
            } else if ((args[0]->type.is_storage_product() || args[0]->type.is_sum() || args[0]->type.is_heap_slots()) && (inst.op==Op::Equal || inst.op==Op::NotEqual)) {
                auto total=charge(*args[0]);total+=charge(*args[1]);
                if (args[0]->type.has_list_equality()) budget.spend_list(total,inst,"compare");
                bool equal=language_equal(*args[0],*args[1]);
                bind(frame,inst.result.id,Value::boolean(inst.op==Op::Equal?equal:!equal),budget,inst.span);
            } else {
                if (inst.literal && args[0]->type.is_big_integer()) {
                    budget.verify_bits(*inst.literal,inst.span);
                    args.push_back(&*inst.literal);
                }
                if (code.constant && args[0]->type.is_big_integer()) {
                    auto extra=extra_integer_steps(inst.op,args);
                    if (extra>limits.steps)
                        throw Diagnostic("E_LIMIT","execution step budget exhausted by wide Int arithmetic",inst.span);
                    limits.steps-=extra;
                }
                bind(frame,inst.result.id,numeric::evaluate(inst.op,inst.result.type,args,inst.span,budget.bits,
                    budget.limit.bigint-budget.used.bigint,budget.used.bigint),budget,inst.span);
            }
            if (local_source || (creates_local_list(inst.op) && inst.result.type.is_list()))
                frame.locals.at(inst.result.id).local_list=true;
            continue;
        }
        const Terminator& exit=block.exit;
        consume(exit.span);
        if (exit.kind==ExitKind::MatchFailure) throw Diagnostic("E_MATCH","no matching case",exit.span);
        if (exit.kind==ExitKind::Return) {
            auto& outgoing=frame.locals.at(*exit.value);
            auto destination=frame.destination;
            // The root wrapper (or suspended caller) still owns the
            // borrowed inputs while the result acquires its own value.
            auto remaining=budget.used-(frame.retained-frame.root_loans);
            auto payload=outgoing.loan?charge(*outgoing.loan):outgoing.charge;
            budget.ensure(payload,remaining,exit.span);
            RegisterValue value=outgoing.loan?RegisterValue{*outgoing.loan,payload}:std::move(outgoing);
            budget.used=remaining;
            auto root_loans=frame.root_loans;
            stack.pop_back();
            if (stack.empty()) {
                budget.add(payload,exit.span);budget.used-=root_loans;
                if (unused) {unused->steps=limits.steps;unused->file_io_bytes=file_remaining;}
                return std::move(value.value);
            }
            if (costs) budget.cost_caller=stack.back().cost_caller;
            value.local_list=false;
            bind_register(stack.back(),*destination,std::move(value),budget,exit.span);
        } else {
            const Edge& edge=exit.edges[exit.kind==ExitKind::Branch && frame.locals.at(*exit.value).get().bits.isZero()?1:0];
            // Calculate the post-edge retained payload before copying. Edge
            // arguments are simultaneous, including repeated arguments and
            // permutations. Only permanent parameters stay in the frame.
            Charge release;
            // Departing registers may be moved on their final outgoing
            // occurrence. Earlier duplicate occurrences and permanent
            // function parameters still require ordinary value copies.
            std::unordered_map<Reg,std::size_t> last;
            auto departing=[&](Reg reg) {
                auto value=frame.locals.find(reg);
                if (value==frame.locals.end()) return; // already transferred
                release+=value->second.charge;
                last.emplace(reg,SIZE_MAX);
            };
            if (frame.block==0) for (std::size_t i=0;i<frame.function->parameters.size();++i)
                if (frame.function->entry_local(i)) departing(frame.function->parameters[i].id);
            for (auto p:block.parameters) departing(p.id);
            for (const auto& inst:block.instructions) departing(inst.result.id);
            Charge acquire;
            for (std::size_t i=0;i<edge.arguments.size();++i) {
                auto reg=edge.arguments[i];
                const auto& v=frame.locals.at(reg);
                acquire+=v.loan?charge(*v.loan):v.charge;
                if (auto it=last.find(reg);it!=last.end()) it->second=i;
            }
            budget.ensure(acquire,budget.used-release,exit.span);
            std::vector<RegisterValue> values;
            values.reserve(edge.arguments.size());
            for (std::size_t i=0;i<edge.arguments.size();++i) {
                auto reg=edge.arguments[i];
                auto& value=frame.locals.at(reg);
                auto it=last.find(reg);
                if (!value.loan && it!=last.end() && it->second==i) values.push_back(std::move(value));
                else {
                    auto amount=value.loan?charge(*value.loan):value.charge;
                    if (metrics) {
                        // Diagnostic counter of logical payload transported
                        // by copies, not host allocator/RSS.
                        auto& total=metrics->interpreter_edge_copy_payload;
                        for (auto n:{amount.bigint,amount.blob,amount.list})
                            total=n>SIZE_MAX-total?SIZE_MAX:total+n;
                    }
                    if (value.loan) values.push_back({*value.loan,amount});
                    else values.push_back(value);
                }
            }
            for (const auto& [reg,_]:last) frame.locals.erase(reg);
            budget.used-=release;
            frame.retained-=release;
            frame.block=edge.target;
            frame.pc=0;frame.release_index=0;
            const auto& params=frame.function->blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                bind_register(frame,params[i].id,std::move(values[i]),budget,exit.span);
        }
    }
    } catch (const Diagnostic& failure) {
        bool core=failure.span.file==detail::iteration_file;
        if (!core && !limits.trace_calls && failure.code!="E_LIMIT" && failure.code!="E_INDEX") throw;
        auto primary=failure.span;
        auto related=failure.related;
        if (failure.code=="E_INDEX" && !stack.empty() && stack.back().pc) {
            const auto& leaf=stack.back();
            const auto& inst=leaf.function->blocks[leaf.block].instructions.at(leaf.pc-1);
            auto input=detail::index_operand(inst);
            auto source=input?detail::index_source(detail::index_origins(*leaf.function),*input):detail::IndexOrigin{};
            auto arg=source.parameter;
            const Span* calculation=source.calculation?&source.calculation->span:nullptr;
            const Span* origin=nullptr;
            for (auto it=std::next(stack.rbegin());arg && it!=stack.rend() && it->pc;++it) {
                const auto& call=it->function->blocks[it->block].instructions.at(it->pc-1);
                if (!is_call(call.op) || library_site(call.span)) break;
                origin=arg<=call.argument_sites.size()?&call.argument_site(arg,true):nullptr;
                auto operand=call_argument_offset(call.op)+arg-1;
                auto next=detail::forwarded_parameter(*it->function,call,arg);
                if (!next && operand<call.operands.size()) {
                    auto origins=detail::index_origins(*it->function);
                    next=detail::index_source(origins,call.operands[operand]).parameter;
                    calculation=detail::argument_calculation(origins,call,arg-1);
                }
                arg=next;
            }
            if (inst.span==primary) {
                if (origin) related.push_back({"index passed here",*origin});
                if (calculation) related.push_back({"index computed here",*calculation});
            }
        }
        if (failure.code=="E_LIMIT" && !stack.empty() && stack.back().pc) {
            const auto& frame=stack.back();
            const auto& instructions=frame.function->blocks[frame.block].instructions;
            const auto& site=instructions.at(frame.pc-1);
            if (site.span==primary) {
                auto uses=detail::previous_value_uses(code.resolve(frame.slot),*frame.function,frame.block,frame.pc-1);
                related.insert(related.end(),uses.begin(),uses.end());
            }
        }
        if (!core && !limits.trace_calls && !library_site(primary)) {
            if (related.size()!=failure.related.size())
                throw Diagnostic(failure.code,failure.what(),std::move(primary),std::move(related));
            throw;
        }
        // A suspended frame's pc points just past its active call. The top
        // frame itself has no suspended call except on callee setup failure.
        unsigned frames=0;
        // A selected worker may already have contributed its own frames.
        for (const auto& note:related)
            if (note.label==detail::CallTrace::label(false) || note.label==detail::CallTrace::label(true)) ++frames;
        for (auto it=stack.rbegin();it!=stack.rend();++it) {
            if (detail::iteration_core(*it->function) || !it->pc) continue;
            const auto& call=it->function->blocks[it->block].instructions.at(it->pc-1);
            if (call.op!=Op::Call && call.op!=Op::CallIndirect && call.op!=Op::TaskGroup) continue;
            if (core) {
                primary=call.span;
                core=false;
                if (!limits.trace_calls && !library_site(primary)) break;
                continue;
            }
            if (!limits.trace_calls) {
                if (library_site(call.span) || call.span.file.empty()) continue;
                related.push_back({"called from",call.span});
                break;
            }
            if (it==stack.rbegin() && primary==call.span) continue;
            if (frames==detail::CallTrace::limit) {
                related.back().label=detail::CallTrace::label(true);
                break;
            }
            related.push_back({detail::CallTrace::label(false),call.span});
            ++frames;
        }
        if (frames || primary!=failure.span || related.size()!=failure.related.size())
            throw Diagnostic(failure.code,failure.what(),std::move(primary),std::move(related));
        throw;
    }
    throw Diagnostic("E_INTERNAL","interpreter stack unexpectedly empty");
}
DataCosts::Row& DataCosts::record(const Span& span,std::string_view operation,std::string_view mode,std::size_t bytes,
                       const Span* caller,bool parameter) {
    const bool internal=caller && (parameter || library_site(span)) && !caller->file.empty();
    const auto& at=internal?*caller:span;
    auto& row=sites[{at.file,at.begin,at.end,std::string(operation),std::string(mode),
                     internal?span.file:std::string{},internal?span.begin:0,internal?span.end:0}];
    if (row.calls!=SIZE_MAX) ++row.calls;
    row.bytes+=std::min(bytes,SIZE_MAX-row.bytes);
    row.largest=std::max(row.largest,bytes);
    return row;
}
Value interpret(const VerifiedModule& module,std::string_view entry,const std::vector<Value>& arguments,
                ExecutionLimits limits,ExecutionMetrics* metrics,const syntrel_console_sink* sink,FileAccess file_access,ProcessAccess process_access,DataCosts* costs) {
    if (costs) costs->sites.clear();
    if (metrics) *metrics={};
    const auto& fn=module.function(entry);
    check_entry_identity(fn);
    return execute({&module,nullptr,0},0,fn,arguments,limits,metrics,sink,file_access,process_access,nullptr,nullptr,false,costs);
}
Value interpret_constant(const VerifiedModule& module,std::string_view entry,unsigned bit_limit) {
    const auto& fn=module.function(entry);
    check_entry_identity(fn);
    ExecutionLimits limits;
    limits.trace_calls=true;
    // A single value cannot exceed the available live payload. Keep the
    // caller's explicit verification limit and the representation ceiling.
    limits.bigint_bits=std::min(bit_limit,maximum_bigint_bits);
    if (limits.bigint_live_bytes<(limits.bigint_bits+7ULL)/8)
        limits.bigint_bits=static_cast<unsigned>(limits.bigint_live_bytes*8);
    return execute({&module,nullptr,0,true},0,fn,{},limits,nullptr,nullptr,
                   FileAccess::Unavailable,ProcessAccess::Unavailable);
}
Value interpret_cell(const VerifiedModule& module,const std::vector<Value>& bindings,
                     ExecutionLimits limits,const syntrel_console_sink* sink,
                     const CellModules* retained,std::uint32_t slot) {
    return execute({&module,retained,slot},slot,module.function(cell_function_name),bindings,limits,nullptr,sink,FileAccess::Unavailable,ProcessAccess::Unavailable);
}
}
