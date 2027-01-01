#include "data_cost.hpp"
#include "lang/numeric.hpp"
#include <memory>
#include "lang/list_runtime.h"
#include "lang/blob_runtime.h"
#include "loop_visits.hpp"
#include "list_ownership.hpp"
#include <llvm/ADT/SmallString.h>
#include "register_order.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace lang::detail {
// Only record guarantees that survive runtime limits and failed speculative
// reservations. A fresh constructor has at least length slots. Removing the
// last element preserves them unless the list becomes empty (list.cpp).
static std::unordered_map<Reg,SlotProof> slot_proofs(const Function& fn) {
    std::unordered_map<Reg,SlotProof> proven;
    std::unordered_set<Reg> empty;
    bool updates=false;
    for (const auto& block:fn.blocks) for (const auto& i:block.instructions) {
        if (!i.result.type.is_list()) continue;
        updates|=is_list_resize(i.op) || i.op==Op::ReplaceIndex;
        if ((i.op==Op::List && i.operands.empty()) ||
            (i.op==Op::Constant && i.literal->items().empty()))
            empty.insert(i.result.id);
    }
    if (!updates) return proven;

    struct Storage {std::uint64_t size,capacity;};
    struct Facts {
        std::unordered_map<Reg,Storage> owned;
        std::unordered_map<Reg,std::uint64_t> numbers;
    };
    auto evaluate=[&](const Block& block,Facts facts,bool publish) {
        auto& [owned,numbers]=facts;
        for (const auto& i:block.instructions) {
            const auto id=i.result.id;
            const auto& args=i.operands;
            if (i.op==Op::Constant && i.result.type.is_integer()) {
                const auto& bits=i.literal->bits;
                if ((!i.result.type.is_signed() || !bits.isNegative()) && bits.getActiveBits()<64)
                    numbers.emplace(id,bits.getZExtValue());
            } else if (i.op==Op::Sub && !i.literal && i.result.type.is_integer() &&
                       numbers.contains(args[0]) && numbers.contains(args[1])) {
                auto a=numbers.at(args[0]),b=numbers.at(args[1]);
                if (a>=b) numbers.emplace(id,a-b);
            }
            if (i.op==Op::List && !i.index)
                owned.emplace(id,Storage{args.size(),args.size()});
            const bool update=is_list_resize(i.op) || (i.op==Op::ReplaceIndex && i.result.type.is_list());
            if (update) {
                const auto source=args.front();
                const bool insert=i.op==Op::ListInsert,remove=i.op==Op::ListRemove;
                const bool grow=!remove && i.op!=Op::ReplaceIndex;
                if (publish && grow && empty.contains(source)) proven[id].no_copy=true;
                if (owned.contains(source) && !i.transferred.empty() && i.transferred.front()==0) {
                    auto state=owned.at(source);
                    if (grow && !state.size) {
                        // This includes growth after a removal freed the final slot.
                        if (publish) proven[id].no_copy=true;
                        owned.emplace(id,Storage{1,1});
                    } else if (!grow || state.size<state.capacity) {
                        bool end=true;
                        if (insert || remove)
                            end=state.size && numbers.contains(args[1]) &&
                                numbers.at(args[1])==state.size-(remove?1:0);
                        // An interior insertion/removal shifts slots even on reuse.
                        if (publish) proven[id]={end,true};
                        if (grow) ++state.size;
                        if (remove && state.size) {
                            --state.size;
                            if (!state.size) state.capacity=0;
                        }
                        owned.emplace(id,state);
                    }
                }
            }
            // Retaining a handle, including in an aggregate or another call,
            // invalidates this local proof. A last use alone cannot rule it out.
            if (i.op==Op::ListLength && owned.contains(args[0]))
                numbers.emplace(id,owned.at(args[0]).size);
            if (i.op!=Op::ListLength && i.op!=Op::Index && i.op!=Op::GetIndex && i.op!=Op::CheckIndex)
                for (auto operand:args) owned.erase(operand);
        }
        return facts;
    };

    // The first incoming edge seeds each parameter. Later edges can only
    // remove facts or reduce guaranteed capacity. Never publish a provisional
    // result: a loop backedge can invalidate even the very first iteration.
    std::unordered_map<BlockId,Facts> inputs;
    if (fn.blocks.size()>1) {
        inputs.try_emplace(0);
        std::deque<BlockId> pending{0};
        std::unordered_set<BlockId> queued{0};
        std::size_t fuel=1000000;
        auto spend=[&](std::size_t cost) {
            if (cost>fuel) return false;
            fuel-=cost;
            return true;
        };
        bool complete=true;
        while (!pending.empty() && complete) {
            auto id=pending.front();
            pending.pop_front();
            queued.erase(id);
            const auto& block=fn.blocks[id];
            if (!spend(1+block.parameters.size()+block.instructions.size())) {complete=false;break;}
            const auto out=evaluate(block,inputs.at(id),false);
            for (const auto& edge:block.exit.edges) {
                if (!spend(1+edge.arguments.size())) {complete=false;break;}
                auto [it,first]=inputs.try_emplace(edge.target);
                auto& target=it->second;
                bool changed=first;
                const auto& params=fn.blocks[edge.target].parameters;
                // Two parameters receiving the same handle on ONE edge
                // acquire two pins. Alternative edges do not share pins.
                std::unordered_map<Reg,unsigned> uses;
                for (auto r:edge.arguments) if (out.owned.contains(r)) ++uses[r];
                for (std::size_t j=0;j<params.size();++j) {
                    auto from=edge.arguments[j],to=params[j].id;
                    if (params[j].type.is_list()) {
                        auto incoming=out.owned.find(from);
                        bool unique=incoming!=out.owned.end() && uses.at(from)==1;
                        if (first) {
                            if (unique) target.owned.emplace(to,incoming->second);
                        } else if (auto old=target.owned.find(to);old!=target.owned.end()) {
                            if (!unique || old->second.size!=incoming->second.size) {
                                target.owned.erase(old);
                                changed=true;
                            } else if (incoming->second.capacity<old->second.capacity) {
                                old->second.capacity=incoming->second.capacity;
                                changed=true;
                            }
                        }
                    } else if (params[j].type.is_integer()) {
                        auto incoming=out.numbers.find(from);
                        if (first) {
                            if (incoming!=out.numbers.end()) target.numbers.emplace(to,incoming->second);
                        } else if (auto old=target.numbers.find(to);old!=target.numbers.end() &&
                                   (incoming==out.numbers.end() || old->second!=incoming->second)) {
                            target.numbers.erase(old);
                            changed=true;
                        }
                    }
                }
                if (changed && queued.insert(edge.target).second) pending.push_back(edge.target);
            }
        }
        // On budget exhaustion keep only the original block-local guarantees.
        if (!complete) inputs.clear();
    }
    for (BlockId id=0;id<fn.blocks.size();++id) {
        auto it=inputs.find(id);
        evaluate(fn.blocks[id],it==inputs.end()?Facts{}:std::move(it->second),true);
    }
    return proven;
}

// Only admit audited MIR operations. Native aggregates retain blob handles,
// and indexing reads a scalar or an element handle.
static const char* data_risk(const Instruction& inst,DataBound bound,const std::unordered_map<Reg,SlotProof>& proofs) {
    const bool buffers=bound==DataBound::ListBuffer;
    const bool slots=bound==DataBound::ListCopy;
    const bool blobs=bound==DataBound::BlobCopy;
    const auto& result=inst.result.type;
    if (auto proof=proofs.find(inst.result.id);proof!=proofs.end() &&
        ((slots && proof->second.no_copy) || (buffers && proof->second.no_buffer))) return nullptr;
    switch (inst.op) {
    case Op::Constant:
        // Includes lists embedded in tuples, enum payloads and indirect arrays.
        return buffers && inst.literal->resources().max_list?"constant needs a list slot buffer":nullptr;
    case Op::List: case Op::Array:
        if (!result.heap_sequence() || inst.operands.empty()) return nullptr;
        if (buffers) return "nonempty constructor needs a list slot buffer";
        return slots && inst.index?"packed constructor may copy existing list slots":nullptr;
    case Op::ArrayFill: case Op::BytesToArray:
        if (buffers && result.indirect_array()) return "indirect array needs a list slot buffer";
        return blobs && inst.op==Op::BytesToArray?"array conversion may copy a Bytes payload":nullptr;
    case Op::ListToArray:
        if (buffers && result.indirect_array()) return "array conversion may allocate a list slot buffer";
        return slots?"array conversion may copy existing list slots":nullptr;
    case Op::SharedCreate: case Op::ClosureCreate:
        return buffers?"shared storage or closure capture needs a slot buffer":nullptr;
    case Op::Add:
        if (blobs && result.is_blob()) return "concatenation may copy Text/Bytes payload";
        if (!result.is_list() || blobs) return nullptr;
        return buffers?"list concatenation may allocate a slot buffer":"list concatenation may copy existing slots";
    case Op::ListAppend: case Op::ListAppendCow: case Op::ListInsert:
        if (blobs) return nullptr;
        if (buffers) return "list growth or detachment may allocate a slot buffer";
        return inst.op==Op::ListInsert?"insertion may copy or shift existing slots":
                                       "append may copy existing slots on growth or detachment";
    case Op::ReplaceIndex: case Op::ListRemove:
        if (blobs || !result.heap_sequence()) return nullptr;
        if (buffers) return "list detachment may allocate a slot buffer";
        return inst.op==Op::ListRemove?"removal may copy or shift existing slots":
                                       "replacement may copy existing slots on detachment";
    case Op::Sub: case Op::Mul: case Op::Equal: case Op::Less: case Op::Not:
    case Op::Neg: case Op::FloorDiv: case Op::Mod: case Op::FloatDiv: case Op::FloatPower:
    case Op::BitNot: case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr:
    case Op::NotEqual: case Op::LessEqual: case Op::Greater: case Op::GreaterEqual:
    case Op::ConvertExact: case Op::TryConvert: case Op::Tuple: case Op::Project:
    case Op::Product: case Op::ReplaceField: case Op::MakeVariant: case Op::IsVariant:
    case Op::VariantProject: case Op::Require: case Op::Ensure: case Op::Assert:
    case Op::WrapDistinct: case Op::UnwrapDistinct: case Op::TryConstruct:
    // UTF-8 conversion validates or retags the same native handle.
    case Op::EncodeUtf8: case Op::DecodeUtf8: case Op::ViewIndex: case Op::CheckedViewIndex: case Op::PreviousField:
    case Op::ByteLength: case Op::ScalarLength: case Op::Index: case Op::GetIndex:
    case Op::CodePoint: case Op::ArrayLength:
    case Op::CheckIndex: case Op::ListLength:
    case Op::RangeAdvance: case Op::TextNext: case Op::TextBounds:
    case Op::FunctionRef: case Op::FunctionWiden:
    case Op::CountByte: case Op::FindAnyByte: case Op::FindBytes: case Op::RFindBytes:
    case Op::SearchBound: case Op::RelativeHit:
    case Op::ClampOffset: case Op::SkipAnyByte: case Op::EqIgnoreAsciiCase: case Op::StartsWith:
    case Op::EndsWith: case Op::ContainsText: case Op::ReadLE: case Op::ReadBE:
        return nullptr;
    case Op::DecodeRange:
        return blobs?"decoding a byte range may copy its contents into Text":nullptr;
    case Op::Slice: case Op::TrySlice: {
        const auto& type=inst.result.type;
        const auto& payload=inst.op==Op::TrySlice?type.type_arguments.front():type;
        // A collection slice copies slots, including handles, but not blob contents.
        if (payload.is_blob())
            return blobs?"slice may copy Text/Bytes payload; read the original range by index":nullptr;
        if (blobs) return nullptr;
        return buffers?"collection slice may allocate a slot buffer":"collection slice may copy existing slots";
    }
    case Op::TextByteSlice: case Op::TrimText: case Op::StripPrefix: case Op::StripSuffix:
    case Op::SplitOnce: case Op::RSplitOnce:
        return blobs?"substring may copy Text/Bytes payload":nullptr;
    case Op::AsciiLower: case Op::CharText: case Op::IntegerText: case Op::FloatText:
    case Op::VariantText: case Op::JsonQuote: case Op::JsonReadString: case Op::ArrayToBytes:
        if (slots && inst.op==Op::ArrayToBytes) return "byte conversion may copy indirect array slots";
        return blobs?"conversion may materialize Text/Bytes payload":nullptr;
    case Op::JoinList: case Op::TextJoin:
        return blobs?"join may copy Text/Bytes payload":nullptr;
    case Op::CallIndirect:
        return "indirect call has no verified data cost bound";
    case Op::TaskGroup:
        return "task group has no verified data cost bound";
    default:
        return "operation has no verified data cost bound";
    }
}

std::size_t check_data_bound(const VerifiedModule& module,const Function& root,const DataCheck& check) {
    // Breadth-first traversal gives a shortest call chain. Mark on enqueue so
    // recursion cannot exhaust the host stack or skip later blocks of a cycle.
    std::unordered_map<std::string_view,const Function*> functions;
    for (const auto& fn:module.get().functions) functions.emplace(fn.name,&fn);
    struct Step {const Function* fn;std::size_t parent;const Span* call;};
    std::vector<Step> work{{&root,0,nullptr}};
    std::unordered_set<const Function*> seen{&root};
    for (std::size_t i=0;i<work.size();++i) {
        const auto& fn=*work[i].fn;
        const auto proofs=check.bound==DataBound::BlobCopy?std::unordered_map<Reg,SlotProof>{}:slot_proofs(fn);
        for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
            if (inst.op==Op::Call) {
                const auto* target=functions.at(inst.callee);
                if (seen.insert(target).second) work.push_back({target,i,&inst.span});
                continue;
            }
            if (auto* cause=data_risk(inst,check.bound,proofs)) {
                std::vector<RelatedSpan> notes;
                for (auto j=i;j;j=work[j].parent)
                    notes.push_back({"called from "+work[work[j].parent].fn->name,*work[j].call});
                auto message=std::string("cannot verify ")+check.option+" for "+root.name;
                if (&fn!=&root) message+=" in "+fn.name;
                throw Diagnostic(check.code,message+": "+cause,inst.span,std::move(notes));
            }
        }
    }
    return work.size();
}

IndexOrigins index_origins(const Function& fn) {
    // A missing entry is unresolved. An empty origin is final: either the
    // input is opaque or two paths disagree. Never ignore a literal edge.
    std::unordered_set<Reg> inputs;
    for (const auto& block:fn.blocks)
        for (const auto& param:block.parameters)
            if (param.type.is_integer()) inputs.insert(param.id);

    IndexOrigins definitions,origins;
    for (std::size_t i=0;i<fn.visible_parameter_count();++i)
        if (fn.parameters[i].type.is_integer()) definitions.emplace(fn.parameters[i].id,IndexOrigin{nullptr,i+1});
    for (const auto& block:fn.blocks)
        for (const auto& inst:block.instructions)
            if (index_calculation(inst)) definitions.emplace(inst.result.id,IndexOrigin{&inst,0});

    if (inputs.empty()) return definitions;
    std::unordered_map<Reg,std::vector<Reg>> users;
    std::deque<Reg> pending;
    auto merge=[&](Reg target,IndexOrigin incoming) {
        auto [it,fresh]=origins.try_emplace(target,incoming);
        if (!fresh) {
            if (it->second==IndexOrigin{} || it->second==incoming) return;
            it->second={};
        }
        pending.push_back(target);
    };
    for (const auto& block:fn.blocks) for (const auto& edge:block.exit.edges) {
        const auto& params=fn.blocks[edge.target].parameters;
        for (std::size_t i=0;i<params.size();++i) {
            if (!params[i].type.is_integer()) continue;
            auto source=edge.arguments[i];
            if (inputs.contains(source)) users[source].push_back(params[i].id);
            else merge(params[i].id,index_source(definitions,source));
        }
    }
    // A loop may carry its initial definition unchanged. Each input can
    // change at most twice, including a late conflict on a backedge.
    while (!pending.empty()) {
        auto source=pending.front();
        pending.pop_front();
        auto origin=origins.at(source);
        if (auto it=users.find(source);it!=users.end())
            for (auto target:it->second) merge(target,origin);
    }
    definitions.merge(origins);
    return definitions;
}

LengthIndices::LengthIndices(const Function& fn) {
    for (const auto& block:fn.blocks)
        for (const auto& inst:block.instructions)
            if (inst.op==Op::ListLength || inst.op==Op::ArrayLength ||
                inst.op==Op::ScalarLength || inst.op==Op::ByteLength)
                lengths.emplace(inst.result.id,&inst);
    if (lengths.empty()) return;
    for (BlockId id=0;id<fn.blocks.size();++id) {
        const auto& block=fn.blocks[id];
        for (std::size_t i=0;i<block.parameters.size();++i)
            slots.emplace(block.parameters[i].id,std::pair{id,i});
        for (const auto& edge:block.exit.edges) incoming[edge.target].push_back(&edge);
    }
}

std::vector<const Instruction*> LengthIndices::failure_sources(const Instruction& inst) const {
    auto index=index_operand(inst);
    if (!index || inst.op==Op::ListInsert || lengths.empty()) return {};
    // Substitute the sequence and index together on each edge. A backedge
    // carrying an old length with a newly updated list breaks the proof.
    constexpr std::size_t limit=64;
    using Pair=std::pair<Reg,Reg>;
    std::vector<Pair> pending{{inst.operands.front(),*index}};
    std::vector<const Instruction*> result;
    for (std::size_t i=0;i<pending.size();++i) {
        const auto [seq,pos]=pending[i];
        if (auto it=lengths.find(pos);it!=lengths.end()) {
            auto length=it->second;
            // Each incoming path may use a different sequence and length.
            // One unmatched pair invalidates the entire warning.
            if (length->operands.front()!=seq) return {};
            result.push_back(length);
            continue;
        }
        auto param=slots.find(pos);
        if (param==slots.end()) return {};
        auto edges=incoming.find(param->second.first);
        if (edges==incoming.end() || edges->second.size()>limit) return {};
        for (auto edge:edges->second) {
            auto input=[&](Reg r) {
                auto slot=slots.find(r);
                return slot==slots.end()?r:edge->arguments[slot->second.second];
            };
            Pair next{input(seq),input(pos)};
            if (std::find(pending.begin(),pending.end(),next)!=pending.end()) continue;
            if (pending.size()>=limit) return {};
            pending.push_back(next);
        }
    }
    return result;
}

WorkOperation work_operation(Op op) {
    switch (op) {
    case Op::List: return WorkOperation::Literal;
    case Op::Add: return WorkOperation::Concat;
    case Op::ListAppend: case Op::ListAppendCow: return WorkOperation::Append;
    case Op::ListInsert: return WorkOperation::Insert;
    case Op::ListRemove: return WorkOperation::Remove;
    case Op::ReplaceIndex: return WorkOperation::Replace;
    case Op::Slice: case Op::TrySlice: return WorkOperation::Slice;
    case Op::Equal: case Op::NotEqual: return WorkOperation::Compare;
    case Op::ProcessPipeline: return WorkOperation::Pipeline;
    default: return WorkOperation::Array;
    }
}
std::string_view list_operation(Op op) {
    return work_name(work_operation(op));
}
bool collection_update(const Instruction& inst) {
    return inst.op==Op::ListAppend || inst.op==Op::ListAppendCow ||
        inst.op==Op::ListInsert || inst.op==Op::ListRemove ||
        (inst.op==Op::ReplaceIndex && inst.result.type.heap_sequence()) ||
        (inst.op==Op::Add && inst.result.type.is_list());
}

namespace {
// Keep only facts common to every incoming value. A missing map entry is
// unvisited, whereas an empty Shape has already lost all facts.
using Size=std::optional<std::size_t>;
struct Shape {
    Size count;
    Size payload; // Excludes slots and the outer header.
    Size uniform; // Payload of any one element, for removal/replacement.
    bool full=false; // Proven native slot capacity == count on every path.
    bool merge(Shape other) {
        bool changed=false;
        auto agree=[&](Size& a,Size b) {
            if (a && a!=b) {a.reset();changed=true;}
        };
        agree(count,other.count);
        agree(payload,other.payload);
        agree(uniform,other.uniform);
        if (full && !other.full) {full=false;changed=true;}
        return changed;
    }
};

struct ListAnalysis {
    const VerifiedModule& module;
    std::size_t& call_budget;
    const Function& fn;
    const ListAnalysis* parent=nullptr;
    std::unordered_map<Reg,Shape> lists{};
    std::unordered_map<Reg,const Value*> literals{};
    std::unordered_map<Reg,ListEstimate> costs{};
    std::unordered_map<Reg,std::size_t> range_payloads{};

    Shape run(unsigned depth);
    void evaluate(const Block& block,unsigned depth);

    bool active(const Function& callee) const {
        for (auto frame=this;frame;frame=frame->parent)
            if (&frame->fn==&callee) return true;
        return false;
    }
};

Shape ListAnalysis::run(unsigned depth) {
    // A large callee must not consume the budget for the caller's own CFG.
    std::size_t root_budget=1000000;
    auto& fuel=depth?call_budget:root_budget;
    std::deque<BlockId> pending{0};
    std::unordered_set<BlockId> reached{0},queued{0};
    std::optional<Shape> returned;
    while (!pending.empty()) {
        auto id=pending.front();
        pending.pop_front();
        queued.erase(id);
        const auto& block=fn.blocks[id];
        // Never publish speculative costs if the worklist cannot converge
        // within budget. The caller treats an incomplete result as unknown.
        auto spend=[&](std::size_t n) {
            if (n>fuel) {costs.clear();lists.clear();fuel=0;return false;}
            fuel-=n;
            return true;
        };
        if (!spend(1+block.instructions.size())) return {};
        for (const auto& inst:block.instructions)
            if (!spend(inst.operands.size())) return {};
        evaluate(block,depth);
        if (depth && block.exit.kind==ExitKind::Return) {
            auto result=lists[*block.exit.value];
            if (returned) returned->merge(result);
            else returned=result;
        }
        for (const auto& edge:block.exit.edges) {
            if (!spend(1+edge.arguments.size())) return {};
            bool changed=reached.insert(edge.target).second;
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t j=0;j<params.size();++j) {
                if (!params[j].type.is_list()) continue;
                auto input=lists[edge.arguments[j]];
                auto [it,fresh]=lists.try_emplace(params[j].id,input);
                if (fresh || it->second.merge(input)) changed=true;
            }
            if (changed && queued.insert(edge.target).second) pending.push_back(edge.target);
        }
    }
    return returned.value_or(Shape{});
}

// Per successful update, in the same logical bytes as Budget::spend_list.
void ListAnalysis::evaluate(const Block& block,unsigned depth) {
    auto add=[](Size a,Size b)->Size {
        if (!a || !b || *a>=SIZE_MAX-*b) return {};
        return *a+*b;
    };
    auto charge=[&](const Type& element,Shape s,bool header)->Size {
        if (!s.count) return {};
        auto base=list_base_charge(element,*s.count);
        if (base==SIZE_MAX) return {};
        return add(base-(header?0:list_logical_header_charge),s.payload);
    };
    auto shape=[&](Reg r) {
        auto it=lists.find(r);
        return it==lists.end()?Shape{}:it->second;
    };
    auto join=[&](Shape a,Shape b) {
        if (a.count==0) return b;
        if (b.count==0) return a;
        return Shape{add(a.count,b.count),add(a.payload,b.payload),a.uniform==b.uniform?a.uniform:Size{}};
    };
    for (const auto& inst:block.instructions) {
        const auto id=inst.result.id;
        const auto& type=inst.result.type;
        const auto& args=inst.operands;
        if (inst.op==Op::Constant) literals.emplace(id,&*inst.literal);
        if (!type.is_list()) continue;
        // A later incoming edge can invalidate the earlier estimate.
        lists.erase(id);
        costs.erase(id);
        if (inst.op==Op::Call) {
            const auto& callee=module.function(inst.callee);
            if (depth>=8 || !call_budget || callee.parameters.size()>call_budget || active(callee)) continue;
            call_budget-=callee.parameters.size();
            ListAnalysis child{module,call_budget,callee,this};
            for (std::size_t j=0;j<args.size();++j) {
                auto param=callee.parameters[j].id;
                if (callee.parameters[j].type.is_list()) child.lists.emplace(param,shape(args[j]));
                else if (auto it=literals.find(args[j]);it!=literals.end())
                    child.literals.emplace(param,it->second);
            }
            lists.emplace(id,child.run(depth+1));
            continue;
        }
        const auto& element=type.elements.front();
        auto flat=element.is_fixed_number() || element.is_char() || element.kind==TypeKind::Bool;
        auto one=[&](Reg r)->Shape {
            Size payload;
            if (flat) payload=0;
            else if (element.is_big_integer() && range_payloads.contains(r)) payload=range_payloads.at(r);
            else if (element.is_list()) payload=charge(element.elements.front(),shape(r),true);
            else if (auto it=literals.find(r);it!=literals.end()) {
                auto v=it->second->resources();
                payload=add(add(v.list,v.bigint),v.blob);
            }
            return {1,payload,payload};
        };
        if (inst.op==Op::List || inst.op==Op::Constant) {
            Shape result{0,0,{}};
            if (inst.op==Op::Constant || inst.index) {
                result.count=inst.index?*inst.index:inst.literal->items().size();
                if (*result.count && !flat) result.payload={};
                if (flat) result.uniform=0;
            } else {
                for (auto r:args) result=join(result,one(r));
            }
            result.full=true;
            lists.insert_or_assign(id,result);
            if (!depth && inst.op==Op::List) {
                auto bytes=charge(element,result,true);
                costs.emplace(id,ListEstimate{{},bytes,bytes});
            }
            continue;
        }
        if (!collection_update(inst)) continue;
        auto input=shape(args.front());
        const bool remove=inst.op==Op::ListRemove,insert=inst.op==Op::ListInsert;
        const bool replace=inst.op==Op::ReplaceIndex;
        auto extra=remove?Shape{0,0,{}}:inst.op==Op::Add?shape(args.back()):one(args.back());
        auto retained=input;
        if (remove || replace) {
            if (input.count==0) continue;
            if (retained.count) --*retained.count;
            if (retained.count==0) retained.payload=0;
            else if (retained.payload && retained.uniform) *retained.payload-=*retained.uniform;
            else retained.payload={};
        }
        auto result=join(retained,extra);
        const bool materialize=inst.transferred.empty();
        const bool can_detach=!materialize && inst.op!=Op::ListAppend;
        // A successful fresh build has no spare slots. A consuming extension
        // may keep its old buffer or grow to at most twice the old count
        // (or the required length, if larger). Runtime limits may cap growth.
        // Never inherit spare capacity from the right operand via join().
        result.full=materialize || (replace && input.full);
        std::optional<ListEstimate::Growth> growth;
        if (!remove && !replace && result.count && input.count) {
            auto n=*input.count,required=*result.count;
            auto upper=materialize?required:std::max(required,n>SIZE_MAX/2?SIZE_MAX:2*n);
            if (input.full && upper==required) result.full=true;
            if (!depth && required>n)
                growth=ListEstimate::Growth{n,required,upper,materialize || input.full,can_detach};
        }
        lists.insert_or_assign(id,result);
        if (depth) continue; // Only the root needs formatted update costs.
        auto full=charge(element,result,true);
        auto local=charge(element,extra,false);
        if (insert || remove) {
            auto pos=literals.find(args[1]);
            if (pos==literals.end() || !input.count) local={};
            else {
                auto index=pos->second->bits.getLimitedValue();
                if (index>*input.count || (remove && index==*input.count)) continue;
                // Shifting moves slots, not the payloads they reference.
                local=add(local,charge(element,{*input.count-index,0,{}},false));
            }
        }
        if (materialize ? !full : !local && !(can_detach && full)) {
            if (growth) costs.emplace(id,ListEstimate{{},{},{},{},growth});
            continue;
        }
        auto show=[](Size bytes) {return bytes?std::to_string(*bytes):std::string("unknown");};
        std::string text;
        if (materialize) text="materialize "+show(full);
        else {
            text=(insert || remove?"in place ":"reuse ")+show(local);
            if (can_detach) text+=" | detach "+show(full);
        }
        // Detaching includes the complete result. Removal is special:
        // shifting a wide slot can cost more than an empty result.
        Size minimum=materialize?full:local;
        if (can_detach && remove) minimum=local && full?std::min(local,full):Size{};
        auto maximum=minimum;
        if (can_detach) maximum=local && full?std::max(local,full):Size{};
        ListEstimate estimate{std::move(text),minimum,maximum,{},growth};
        if (materialize && local && *local<*full) estimate.after_length_snapshot=local;
        costs.emplace(id,std::move(estimate));
    }
}
}

namespace {
// A first read of length is not enough: any later observation of the
// elements still needs the old list. Propagate both kinds of use backwards
// across block arguments, including loop-carried snapshots.
void check_length_snapshots(const Function& fn,ListWorkPlan& plan) {
    if (std::none_of(plan.updates.begin(),plan.updates.end(),[](const auto& pair) {
        return pair.second.after_length_snapshot.has_value();
    })) return;
    enum Read : unsigned {Length=1,Other=2};
    std::unordered_map<Reg,unsigned> reads;
    std::unordered_map<Reg,std::vector<Reg>> inputs;
    // Only list block parameters can relay a use to another block.
    for (const auto& block:fn.blocks)
        for (const auto& param:block.parameters)
            if (param.type.is_list()) reads.emplace(param.id,0);
    std::deque<Reg> pending;
    auto mark=[&](Reg value,unsigned kind) {
        auto found=reads.find(value);
        if (found==reads.end()) return;
        auto& current=found->second;
        if ((current|kind)!=current) {
            current|=kind;
            pending.push_back(value);
        }
    };
    for (const auto& block:fn.blocks) {
        for (const auto& inst:block.instructions)
            for (auto r:inst.operands) mark(r,inst.op==Op::ListLength?Length:Other);
        if (block.exit.value) mark(*block.exit.value,Other);
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (params[i].type.is_list()) inputs[params[i].id].push_back(edge.arguments[i]);
        }
    }
    while (!pending.empty()) {
        auto reg=pending.front();
        pending.pop_front();
        if (auto it=inputs.find(reg);it!=inputs.end())
            for (auto input:it->second) mark(input,reads.at(reg));
    }

    auto exclusive=exclusive_lists(fn);
    for (const auto& block:fn.blocks) {
        // Also recognize fresh local operands of concatenation and index
        // replacement. The append optimizer treats these as escapes.
        std::unordered_set<Reg> fresh;
        std::unordered_set<Reg> eligible;
        for (const auto& inst:block.instructions) {
            if (collection_update(inst) && inst.transferred.empty()) {
                auto source=inst.operands.front();
                if ((exclusive.contains(source) || fresh.contains(source)) &&
                    std::count(inst.operands.begin(),inst.operands.end(),source)==1)
                    eligible.insert(inst.result.id);
            }
            if (inst.op!=Op::ListLength && inst.op!=Op::CheckIndex && inst.op!=Op::Index && inst.op!=Op::GetIndex)
                for (auto r:inst.operands) fresh.erase(r);
            if (inst.result.type.is_list() && creates_local_list(inst.op)) fresh.insert(inst.result.id);
        }
        std::unordered_map<Reg,unsigned> later;
        if (block.exit.value) later[*block.exit.value]=Other;
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (params[i].type.is_list()) later[edge.arguments[i]]|=reads[params[i].id];
        }
        for (auto it=block.instructions.rbegin();it!=block.instructions.rend();++it) {
            auto price=plan.updates.find(it->result.id);
            if (price!=plan.updates.end() && price->second.after_length_snapshot &&
                (!eligible.contains(it->result.id) || later[it->operands.front()]!=Length))
                price->second.after_length_snapshot.reset();
            for (auto r:it->operands) later[r]|=it->op==Op::ListLength?Length:Other;
        }
    }
}
}

namespace {
// Follow only chains of appends through a complete straight-line traversal.
// A reset, an opaque call producing a list, or a switch of ownership mode
// breaks the chain. Closing it at the same header parameter is essential.
void range_buffers(const Function& fn,const std::vector<StraightRange>& ranges,
                   const std::unordered_map<Reg,Shape>& lists,ListWorkPlan& plan) {
    if (ranges.empty()) return;
    std::unordered_map<BlockId,BlockId> back;
    for (const auto& range:ranges) back.emplace(range.header,range.body.back());
    std::unordered_map<Reg,Shape> initial;
    for (BlockId b=0;b<fn.blocks.size();++b) for (const auto& edge:fn.blocks[b].exit.edges) {
        auto loop=back.find(edge.target);
        if (loop==back.end() || loop->second==b) continue;
        const auto& params=fn.blocks[edge.target].parameters;
        for (std::size_t i=0;i<params.size();++i) if (params[i].type.is_list()) {
            auto it=lists.find(edge.arguments[i]);
            auto input=it==lists.end()?Shape{}:it->second;
            auto [entry,fresh]=initial.emplace(params[i].id,input);
            if (!fresh) entry->second.merge(input);
        }
    }
    struct Chain {
        Reg root;
        const Instruction* last=nullptr;
    };
    for (const auto& range:ranges) {
        const auto& header=fn.blocks[range.header];
        std::unordered_map<Reg,Chain> chains;
        std::unordered_map<const Instruction*,const Instruction*> previous;
        for (const auto& p:header.parameters)
            if (initial.contains(p.id) && initial.at(p.id).count) chains.emplace(p.id,Chain{p.id});
        if (chains.empty()) continue;
        const Edge* edge=&header.exit.edges.front();
        for (auto b:range.body) {
            const auto& block=fn.blocks[b];
            for (std::size_t i=0;i<block.parameters.size();++i)
                if (auto it=chains.find(edge->arguments[i]);it!=chains.end())
                    chains.emplace(block.parameters[i].id,it->second);
            for (const auto& inst:block.instructions) {
                if (inst.op!=Op::ListAppend) continue;
                auto it=chains.find(inst.operands.front());
                if (it==chains.end()) continue;
                auto chain=it->second;
                if (chain.last && chain.last->transferred.empty()!=inst.transferred.empty()) continue;
                previous.emplace(&inst,chain.last);
                chain.last=&inst;
                chains.emplace(inst.result.id,chain);
            }
            edge=&block.exit.edges.front();
        }
        for (std::size_t i=0;i<header.parameters.size();++i) {
            auto it=chains.find(edge->arguments[i]);
            if (it==chains.end()) continue;
            const auto& chain=it->second;
            if (!chain.last || chain.root!=header.parameters[i].id) continue;
            auto input=initial.at(chain.root);
            bool materialize=chain.last->transferred.empty();
            if (!materialize && !input.full) continue;
            ListWorkPlan::Buffers loop{*input.count,range.trips,materialize,{}};
            for (auto op=chain.last;op;op=previous.at(op)) loop.appends.push_back(op);
            std::reverse(loop.appends.begin(),loop.appends.end());
            auto first=loop.appends.front()->result.id;
            plan.buffers.emplace(first,std::move(loop));
        }
    }
}
}

std::uint64_t range_reservation(const ListWorkPlan::Buffers& loop) {
    const auto& [start,trips,materialize,appends]=loop;
    if (materialize || trips>(UINT64_MAX-start)/appends.size()) return 0;
    auto n=trips*appends.size();
    // Reject even before target layout if the minimum slot width rules
    // out a reservation. The backend still checks the exact ABI stride.
    const auto& element=appends.front()->result.type.elements.front();
    auto width=element.is_fixed_number()?(std::uint64_t(element.bits)+7)/8:1;
    if (start+n>SYNTREL_LIST_RESERVE_BYTES/std::max<std::uint64_t>(1,width)) return 0;
    // Only request space if ordinary doubling would grow more than once.
    return n>std::max<std::uint64_t>(1,start)?start+n:0;
}

RelatedSpan range_buffer_cost(const ListWorkPlan::Buffers& loop,std::optional<std::size_t> elements,bool reserve,
                              const ListWorkPlan::Buffers* candidate) {
    const auto& [start,trips,materialize,appends]=loop;
    const auto per_trip=appends.size();
    if (elements && start>*elements) return {};
    if (elements && trips>(*elements-start)/per_trip) {
        auto room=*elements-start;
        return {"range list exceeds --list-elements if reached: iteration "+std::to_string(room/per_trip+1)+
               ", append "+std::to_string(room%per_trip+1)+" of "+std::to_string(per_trip)+
               " | limit "+std::to_string(*elements),appends[room%per_trip]->span};
    }
    if (trips>(UINT64_MAX-start)/per_trip) return {};
    auto n=trips*per_trip;
    if (reserve && range_reservation(loop))
        return {"range appends: "+std::to_string(n)+" (if "+std::to_string(start+n)+
                " slots fit) | new slot buffers: 1 | old slots copied "+std::to_string(start),{}};
    auto buffers=n;
    llvm::APInt copied(128,0);
    if (materialize) {
        // Sum the old lengths start .. start+n-1, without unrolling.
        copied=llvm::APInt(128,start)*n;
        if (n) copied+=(llvm::APInt(128,n)*(n-1)).lshr(1);
    } else {
        buffers=0;
        for (auto capacity=start;capacity<start+n;) {
            ++buffers;
            copied+=capacity;
            if (capacity>UINT64_MAX/2) break;
            capacity=capacity?2*capacity:1;
        }
    }
    llvm::SmallString<48> digits;
    copied.toStringUnsigned(digits);
    std::string text="range appends: "+std::to_string(n);
    if (!materialize) text+=" (assuming doubling)";
    text+=" | new slot buffers: "+std::to_string(buffers)+" | old slots copied "+digits.str().str();
    // A rewritten loop must still describe the very same chain. A source
    // span alone is not unique after lowering or generic specialization.
    if (candidate && candidate->start==start && candidate->trips==trips &&
        range_reservation(*candidate) &&
        std::equal(appends.begin(),appends.end(),candidate->appends.begin(),candidate->appends.end(),
                   [](auto a,auto b){return a->result.id==b->result.id;})) {
        text+="\n    try --optimize-data: ";
        text+=materialize?"save the old length and reserve once":"reserve once instead of doubling";
        text+=" | with room for "+std::to_string(start+n)+" slots, buffer allocations "+std::to_string(buffers)+
              " -> 1, old slots copied "+digits.str().str()+" -> "+std::to_string(start);
    }
    return {std::move(text),{}};
}

ListWorkPlan list_work_plan(const VerifiedModule& module,const Function& fn,std::optional<std::size_t> budget) {
    std::size_t call_budget=1000000;
    ListAnalysis analysis{module,call_budget,fn};
    std::vector<StraightRange> ranges;
    if (fn.blocks.size()>=3) {
        std::unordered_map<std::string_view,const Function*> functions;
        for (const auto& f:module.get().functions) functions.emplace(f.name,&f);
        loop_visits(fn,functions,{},&ranges);
        for (const auto& range:ranges)
            if (range.integer_payload) analysis.range_payloads.insert(*range.integer_payload);
    }
    analysis.run(0);
    ListWorkPlan plan;
    plan.updates=std::move(analysis.costs);
    plan.native_slots=slot_proofs(fn);
    check_length_snapshots(fn,plan);
    range_buffers(fn,ranges,analysis.lists,plan);
    for (const auto& range:ranges) {
        plan.loops.emplace(range.header,ListWorkPlan::Loop{range.trips,range.body});
        // Up to 32 bits of instruction count and two 64-bit factors.
        llvm::APInt total(160,0);
        bool exact=true;
        bool has_updates=false;
        for (auto block:range.body) for (const auto& inst:fn.blocks[block].instructions) {
            if (!inst.result.type.is_list() || !collection_update(inst)) continue;
            has_updates=true;
            auto it=plan.updates.find(inst.result.id);
            if (it==plan.updates.end() || !it->second.minimum) {exact=false;continue;}
            total+=*it->second.minimum;
            exact&=it->second.minimum==it->second.maximum;
        }
        if (!has_updates || (!exact && total.isZero() && range.trips)) continue;
        total*=range.trips;
        llvm::SmallString<64> digits;
        total.toStringUnsigned(digits);
        auto text="completed range: "+std::to_string(range.trips)+" iterations | direct list updates: ";
        if (!exact && range.trips) text+="at least ";
        text+=digits.str().str()+" logical bytes";
        if (budget && total.ugt(*budget))
            text+=" | exceeds --list-work-bytes "+std::to_string(*budget);
        auto id=plan.summaries.size();
        plan.summaries.emplace(id,std::move(text));
        for (auto block:range.body) plan.range_ids.emplace(block,id);
    }
    return plan;
}

namespace {
// Byte sums and list lengths are nonnegative. Keep both endpoints through
// joins and discard an estimate if it cannot be represented without overflow.
struct PayloadBounds {
    std::uint64_t lo,hi;
    PayloadBounds(std::uint64_t value=0):lo(value),hi(value) {}
    PayloadBounds(std::uint64_t low,std::uint64_t high):lo(low),hi(high) {}
    bool exact() const { return lo==hi; }
    bool operator==(const PayloadBounds&) const=default;
    void include(PayloadBounds other) {
        lo=std::min(lo,other.lo);
        hi=std::max(hi,other.hi);
    }
    bool add(PayloadBounds value,PayloadBounds times=1) {
        if (times.hi && value.hi>(UINT64_MAX-hi)/times.hi) return false;
        lo+=value.lo*times.lo;
        hi+=value.hi*times.hi;
        return true;
    }
};

// Only retain a short, unambiguous chain of source expressions. Diagnostic
// metadata must never influence the numeric fixed point or the call budget.
using LengthPath=std::vector<const Instruction*>;
LengthPath length_step(const Instruction& inst,const LengthPath& tail={}) {
    LengthPath path{&inst};
    for (auto step:tail) {
        if (path.size()==6) break;
        path.push_back(step);
    }
    return path;
}

void explain_length(BlobNotes& notes,Reg id,const LengthPath& path) {
    for (auto step:path) {
        auto label=step->op==Op::ArrayToBytes?"prefix copied here":
                   step->op==Op::Call?"size depends on this call":"length computed here";
        notes.related[id].push_back({label,step->span});
    }
}

// Field totals describe output bytes, not the cost of constructing operands.
struct Contribution {
    enum Kind { Field, Items, Separators, Rest };
    PayloadBounds bytes;
    const Instruction* source;
    Kind kind;
    bool operator==(const Contribution&) const=default;
};

// A straight range may depend on one loop-carried value, once.
struct BlobSize {
    PayloadBounds bytes{},parts{1};
    std::optional<Reg> root{};
    LengthPath path{};
    const Instruction* source{};
    std::vector<Contribution> fields{};

    void include(const BlobSize& other) {
        if (path!=other.path) path.clear();
        if (source!=other.source) source=nullptr;
        if (fields!=other.fields) fields.clear();
        bytes.include(other.bytes);
        parts.include(other.parts);
    }
};
using BlobFacts=std::unordered_map<Reg,BlobSize>;

// Closed intervals for checked UInt[64] prefix counts. Facts describe values
// reaching a conversion, never a proof that preceding instructions succeed.
struct Alternative {
    const Span* value{};
    const Span* guard{};
};
struct BoundSource {
    const Instruction* condition{};
    const Instruction* formula{};
    Alternative alternative{};
};

struct PrefixRange {
    using U=std::uint64_t;
    U lo{},hi{UINT64_MAX};
    LengthPath path{};
    BoundSource lower{},upper{};
    // Empty means one interval [lo,hi]. Otherwise keep a sorted union
    // of disjoint closed intervals with the same outer endpoints.
    using Part=std::pair<U,U>;
    using Parts=std::vector<Part>;
    Parts parts{};
    // Each possible value has the same remainder as lo modulo step.
    // All endpoints (including disjoint parts) satisfy the congruence.
    U step=1;
    bool operator==(const PrefixRange& other) const {
        return lo==other.lo && hi==other.hi && parts==other.parts && step==other.step;
    }
    bool single() const { return lo==hi; }
    void each(const auto& visit) const {
        if (parts.empty()) visit(lo,hi);
        else for (auto [a,b]:parts) visit(a,b);
    }

    bool assign(Parts values) {
        if (values.empty()) return false;
        std::sort(values.begin(),values.end());
        std::size_t count=0;
        for (auto [a,b]:values) {
            if (!count || (a>values[count-1].second && a-values[count-1].second>1))
                values[count++]={a,b};
            else values[count-1].second=std::max(values[count-1].second,b);
        }
        lo=values[0].first;
        hi=values[count-1].second;
        // Bound both storage and the Cartesian product in arithmetic.
        // Fall back to the full hull, never drop an alternative.
        if (count==1 || count>4) parts.clear();
        else {
            values.resize(count);
            parts=std::move(values);
        }
        return true;
    }

    // Round inward without adding step-1 to a possibly maximal endpoint.
    bool align(U stride,U anchor) {
        step=1;
        if (stride<=1) return true;
        auto clip=[&](U& a,U& b) {
            U start=a%stride,want=anchor%stride;
            U delta=start<=want?want-start:stride-(start-want);
            if (delta>b-a) return false;
            a+=delta;
            b-=(b-a)%stride;
            return true;
        };
        if (parts.empty()) {
            if (!clip(lo,hi)) return false;
        } else {
            Parts rounded;
            for (auto [a,b]:parts)
                if (clip(a,b)) rounded.emplace_back(a,b);
            if (!assign(std::move(rounded))) return false;
        }
        if (!single()) step=stride;
        return true;
    }

    bool intersect(const PrefixRange& other) {
        if (lo>other.hi || hi<other.lo) return false;
        auto common=std::gcd(step,other.step);
        if (lo%common!=other.lo%common) return false;
        // When neither stride divides the other, retain the input stride
        // as a conservative approximation of the intersection.
        bool use_other=other.step%step==0;
        U stride=use_other?other.step:step,anchor=use_other?other.lo:lo;
        if (!intersect_parts(other)) return false;
        return align(stride,anchor);
    }

    bool intersect_parts(const PrefixRange& other) {
        if (parts.empty() && other.parts.empty()) {
            lo=std::max(lo,other.lo);
            hi=std::min(hi,other.hi);
            return true;
        }
        Parts result;
        each([&](U a,U b) {
            other.each([&](U c,U d) {
                if (a<=d && c<=b) result.emplace_back(std::max(a,c),std::min(b,d));
            });
        });
        // An intersection must never reintroduce a hole in the input.
        // If the exact result needs more slots, keep the old gaps.
        if (result.size()>4) return intersect_parts({result.front().first,result.back().second});
        return assign(std::move(result));
    }

    void include(const PrefixRange& other) {
        // A singleton contributes its offset, but imposes no stride.
        U offset=lo>=other.lo?lo-other.lo:other.lo-lo;
        step=std::max<U>(1,std::gcd(offset,std::gcd(single()?0:step,other.single()?0:other.step)));
        if (parts.empty() && other.parts.empty() &&
            (lo<=other.hi || lo-other.hi==1) && (other.lo<=hi || other.lo-hi==1)) {
            lo=std::min(lo,other.lo);
            hi=std::max(hi,other.hi);
            return;
        }
        Parts result;
        auto add=[&](U a,U b){result.emplace_back(a,b);};
        each(add);
        other.each(add);
        assign(std::move(result));
    }

    bool exclude(U n) {
        if (n<lo || n>hi || (n-lo)%step) return true;
        Parts result;
        each([&](U a,U b) {
            if (n<a || n>b) result.emplace_back(a,b);
            else {
                if (a<n) result.emplace_back(a,n-step);
                if (n<b) result.emplace_back(n+step,b);
            }
        });
        if (result.size()>4) return true;
        if (!assign(std::move(result))) return false;
        if (single()) step=1;
        return true;
    }

    // A progression covers all possible residues after one period. For
    // shorter inputs retain individual residues within a fixed work bound.
    std::optional<PrefixRange> remainders(U divisor) const {
        const U period=divisor/std::gcd(step,divisor);
        constexpr U limit=64;
        U count=0;
        each([&](U a,U b) {
            if (count>limit) return;
            U intervals=(b-a)/step;
            if (intervals>=period-1 || intervals>=limit-count) count=limit+1;
            else count+=intervals+1;
        });
        if (count>limit) return {};
        Parts values;
        values.reserve(count);
        U stride=0,base=lo%divisor;
        each([&](U a,U b) {
            for (U v=a;;v+=step) {
                U r=v%divisor;
                values.emplace_back(r,r);
                stride=std::gcd(stride,r>=base?r-base:base-r);
                if (b-v<step) break;
            }
        });
        PrefixRange result;
        result.assign(std::move(values));
        result.step=std::max<U>(1,stride);
        return result;
    }

    PrefixRange arithmetic(Op op,const PrefixRange& other) const {
        if (op==Op::Mod && other.single() && other.lo)
            if (auto result=remainders(other.lo)) return *result;
        auto result=arithmetic_parts(op,other);
        if (result.single()) return result;
        U stride=1,anchor=result.lo;
        if (op==Op::Add || op==Op::Sub) {
            stride=std::gcd(single()?0:step,other.single()?0:other.step);
            if (stride<=1) return result;
            if (op==Op::Add) {
                if (lo>UINT64_MAX-other.lo) return result;
                anchor=lo+other.lo;
            } else {
                U a=lo%stride,b=other.lo%stride;
                anchor=a>=b?a-b:stride-(b-a);
            }
        } else if (op==Op::Mul && (single() || other.single())) {
            U factor=single()?lo:other.lo;
            const auto& input=single()?other:*this;
            if (!factor || input.lo>UINT64_MAX/factor) return result;
            stride=input.step>UINT64_MAX/factor?factor:input.step*factor;
            anchor=input.lo*factor;
        } else if (op==Op::FloorDiv && other.single() && other.lo && step%other.lo==0) {
            stride=step/other.lo;
            anchor=lo/other.lo;
        } else if (op==Op::Mod && other.single() && other.lo) {
            stride=std::gcd(step,other.lo);
            anchor=lo%other.lo;
        }
        if (!result.align(stride,anchor)) return {};
        return result;
    }

    PrefixRange arithmetic_parts(Op op,const PrefixRange& other) const {
        if (parts.empty() && other.parts.empty()) return interval_op(op,other);
        Parts result;
        each([&](U a,U b) {
            other.each([&](U c,U d) {
                // Pairs for which checked arithmetic always fails cannot
                // contribute to a successful conversion.
                if ((op==Op::Add && a>UINT64_MAX-c) || (op==Op::Sub && b<c) ||
                    (op==Op::Mul && c && a>UINT64_MAX/c) ||
                    ((op==Op::FloorDiv || op==Op::Mod) && !d)) return;
                auto v=PrefixRange{a,b}.interval_op(op,{c,d});
                result.emplace_back(v.lo,v.hi);
            });
        });
        PrefixRange range;
        range.assign(std::move(result));
        return range;
    }

    PrefixRange interval_op(Op op,const PrefixRange& b) const {
        switch (op) {
        case Op::Add:
            if (lo>UINT64_MAX-b.lo) return {};
            return {lo+b.lo,hi>UINT64_MAX-b.hi?UINT64_MAX:hi+b.hi};
        case Op::Sub:
            if (hi<b.lo) return {};
            return {lo<b.hi?0:lo-b.hi,hi-b.lo};
        case Op::Mul:
            if (b.lo && lo>UINT64_MAX/b.lo) return {};
            return {lo*b.lo,b.hi && hi>UINT64_MAX/b.hi?UINT64_MAX:hi*b.hi};
        case Op::FloorDiv:
            if (b.hi) return {lo/b.hi,hi/std::max<U>(1,b.lo)};
            return {};
        case Op::Mod:
            if (!b.hi) return {};
            if (single() && b.single()) return {lo%b.lo,lo%b.lo};
            return {0,std::min(hi,b.hi-1)};
        case Op::BitAnd:
            if (single() && b.single()) return {lo&b.lo,lo&b.lo};
            return {0,std::min(hi,b.hi)};
        default:return {};
        }
    }
};
// Recognize two uses of one SSA value. This is a fact about successful
// evaluations only. Never rewrite the checked operations or their traps.
struct PrefixLinear {
    Reg root;
    std::uint64_t scale=1,offset=0;
    // Keep magnitudes unsigned: a coefficient may exceed INT64_MAX.
    enum Kind { Sum, MinusOffset, Decreasing } kind=Sum;
    bool operator==(const PrefixLinear&) const=default;

    // Combining two signed magnitudes needs room for a full product and
    // an offset. This arithmetic is confined to the analysis.
    llvm::APInt coefficient() const {
        llvm::APInt n(130,scale);
        return kind==Decreasing?-n:n;
    }
    llvm::APInt constant() const {
        llvm::APInt n(130,offset);
        return kind==MinusOffset?-n:n;
    }
    static std::optional<PrefixLinear> make(Reg r,llvm::APInt k,llvm::APInt c) {
        bool decreasing=k.isNegative(),minus=c.isNegative();
        if (minus && (decreasing || k.isZero())) return {};
        if (decreasing) k=-k;
        if (minus) c=-c;
        if (k.getActiveBits()>64 || c.getActiveBits()>64) return {};
        return PrefixLinear{r,k.getZExtValue(),c.getZExtValue(),decreasing?Decreasing:minus?MinusOffset:Sum};
    }

    bool substitute(const PrefixLinear& arg) {
        if (!scale || !arg.scale) return false;
        if (kind==Sum && arg.kind==Sum) {
            if (arg.scale>UINT64_MAX/scale || arg.offset>(UINT64_MAX-offset)/scale) return false;
            offset+=scale*arg.offset;
            scale*=arg.scale;
            root=arg.root;
            return true;
        }
        auto k=coefficient();
        auto form=make(arg.root,k*arg.coefficient(),k*arg.constant()+constant());
        if (!form) return false;
        *this=*form;
        return true;
    }

    // k*x-c = k*(x-pivot)+base. For every successful evaluation x is
    // at least pivot. Computing k*x first could overflow even on that path.
    auto rebase() const {
        auto rem=offset%scale;
        return std::pair{offset/scale+(rem!=0),rem?scale-rem:0};
    }

    // Intersect the input with the preimage of a successful result.
    // Consider every part separately before merging the alternatives.
    bool restrict_input(PrefixRange& input,const PrefixRange& output) const {
        if (!scale) {
            auto constant=PrefixRange{offset,offset};
            return constant.intersect(output);
        }
        std::uint64_t pivot=0,base=offset;
        if (kind==MinusOffset) {
            auto rebased=rebase();
            pivot=rebased.first;
            base=rebased.second;
        }
        PrefixRange::Parts intervals;
        output.each([&](auto lo,auto hi) {
            if (kind==Decreasing) {
                if (lo>base) return;
                std::swap(lo,hi);
                lo=lo>base?0:base-lo;
                hi=base-hi;
            } else {
                if (hi<base) return;
                lo=lo<base?0:lo-base;
                hi-=base;
            }
            auto first=lo/scale+(lo%scale!=0),last=hi/scale;
            if (first<=last && first<=UINT64_MAX-pivot)
                intervals.emplace_back(first+pivot,last>UINT64_MAX-pivot?UINT64_MAX:last+pivot);
        });
        PrefixRange allowed;
        return allowed.assign(std::move(intervals)) && input.intersect(allowed);
    }
};
using LinearFacts=std::unordered_map<Reg,PrefixLinear>;

PrefixLinear linear_term(Reg r,const LinearFacts& terms,const auto& defs,const auto& origin,const auto& get) {
    PrefixLinear t{r};
    // Peel a bounded chain of constant multipliers and offsets.
    for (unsigned i=0;i<12;++i) {
        if (terms.contains(t.root)) {
            if (!t.substitute(terms.at(t.root))) break;
            continue;
        }
        auto it=defs.find(t.root);
        if (it==defs.end()) break;
        const auto& inst=*it->second;
        if (inst.op!=Op::Mul && inst.op!=Op::Add && inst.op!=Op::Sub) break;
        auto next=origin(inst.operands[0]),constant=origin(inst.operands[1]);
        // A guard may also have fixed the argument (e.g. n == 0).
        // Prefer a literal coefficient so 2*n and n*2 retain the same root.
        bool reversed=!get(constant).single() || (defs.contains(next) && defs.at(next)->op==Op::Constant);
        if (reversed) std::swap(next,constant);
        auto value=get(constant);
        if (!value.single()) break;
        PrefixLinear inner{next,1,value.lo};
        if (inst.op==Op::Mul) inner={next,value.lo};
        if (inst.op==Op::Sub)
            inner.kind=reversed?PrefixLinear::Decreasing:value.lo?PrefixLinear::MinusOffset:PrefixLinear::Sum;
        if (!t.substitute(inner)) break;
    }
    return t;
}

std::optional<PrefixLinear> shared_linear(Op op,Reg x,Reg y,const LinearFacts& terms,const auto& defs,
                                          const auto& origin,const auto& get,PrefixRange& input) {
    if (op!=Op::Add && op!=Op::Sub) return {};
    if (x==y) {
        input=get(x);
        return PrefixLinear{x,op==Op::Add?2u:0u};
    }
    auto a=linear_term(x,terms,defs,origin,get);
    auto b=linear_term(y,terms,defs,origin,get);
    if (a.root!=b.root) return {};
    // The combined expression alone can hide a failed subtraction:
    // n+(n-7) requires n>=7 even though 2*n-7 fits from n=4.
    input=get(a.root);
    if (!a.restrict_input(input,get(x)) || !b.restrict_input(input,get(y))) return {};
    if (op==Op::Sub)
        return PrefixLinear::make(a.root,a.coefficient()-b.coefficient(),a.constant()-b.constant());
    return PrefixLinear::make(a.root,a.coefficient()+b.coefficient(),a.constant()+b.constant());
}

PrefixRange prefix_arithmetic(Op op,Reg x,Reg y,Reg result_id,LinearFacts& terms,const auto& defs,const auto& origin,const auto& get) {
    if (x==y && op==Op::Add) {
        terms.emplace(result_id,PrefixLinear{x,2});
        return get(x).arithmetic(Op::Mul,{2,2});
    }
    if (x==y && op==Op::Sub) return {0,0};
    auto result=get(x).arithmetic(op,get(y));
    PrefixRange input;
    if (auto form=shared_linear(op,x,y,terms,defs,origin,get,input)) {
        if (form->scale) terms.emplace(result_id,*form);
        auto k=form->scale,c=form->offset;
        auto kind=form->kind;
        if (kind==PrefixLinear::MinusOffset) {
            auto [pivot,base]=form->rebase();
            if (!input.intersect({pivot,UINT64_MAX})) return result;
            input=input.arithmetic(Op::Sub,{pivot,pivot});
            c=base;
        }
        auto correlated=input.arithmetic(Op::Mul,{k,k});
        if (kind==PrefixLinear::Decreasing)
            correlated=PrefixRange{c,c}.arithmetic(Op::Sub,correlated);
        else if (c)
            correlated=correlated.arithmetic(Op::Add,{c,c});
        // Keep tighter bounds already established on either operand.
        if (correlated.intersect(result)) return correlated;
    }
    return result;
}

// Only a unique extremum identifies an alternative. On a tie neither
// predecessor is a better explanation, regardless of iteration order.
void trace_alternative(PrefixRange& range,const PrefixRange& other,
                       Alternative first,Alternative next) {
    auto merge=[&](BoundSource& source,bool wins,bool tied) {
        Alternative site;
        if (!tied) site=wins?next:(first.value?first:source.alternative);
        source={nullptr,nullptr,site};
    };
    merge(range.lower,other.lo<range.lo,other.lo==range.lo);
    merge(range.upper,other.hi>range.hi,other.hi==range.hi);
    range.path.clear();
}

void include_alternative(PrefixRange& range,const PrefixRange& other,
                         Alternative first,Alternative next) {
    trace_alternative(range,other,first,next);
    range.include(other);
}

using PrefixFacts=std::unordered_map<Reg,PrefixRange>;
using RegisterTypes=std::unordered_map<Reg,const Type*>;

// Attribute only endpoints changed by this test. A later lower-bound
// check must not replace the source of a previous upper bound.
void trace_bounds(const Instruction& test,PrefixFacts& changes,const auto& get) {
    BoundSource source{&test};
    if (test.op!=Op::Call) {
        for (auto arg:test.operands) {
            auto value=get(arg);
            if (value.path.empty()) continue;
            auto last=value.path.back();
            if (last->op==Op::Constant || last->op==Op::Call) continue;
            if (source.formula && source.formula!=last) {
                source.formula=nullptr;
                break;
            }
            source.formula=last;
        }
    }
    for (auto& [r,v]:changes) {
        auto old=get(r);
        auto changed=[&](BoundSource nested) {
            if (test.op==Op::Call && nested.condition) return nested;
            auto result=source;
            result.alternative=nested.alternative;
            return result;
        };
        v.lower=v.lo>old.lo?changed(v.lower):old.lower;
        v.upper=v.hi<old.hi?changed(v.upper):old.upper;
    }
}

void explain_bound(BlobNotes& notes,Reg id,BoundSource source,bool lower,const LengthPath& path) {
    if (!source.condition && (lower || !source.alternative.value)) return;
    auto& related=notes.related[id];
    if (source.condition)
        related.push_back({lower?"lower bound from this condition":"upper bound from this condition",
                           source.condition->span});
    if (source.formula && std::find(path.begin(),path.end(),source.formula)==path.end())
        related.push_back({"calculation used by this condition",source.formula->span});
    const auto& branch=source.alternative;
    if (!lower && branch.value && !branch.value->file.empty()) {
        if (branch.guard && !branch.guard->file.empty() && *branch.guard!=*branch.value)
            related.push_back({"condition on this path",*branch.guard});
        related.push_back({"branch with the highest estimated size",*branch.value});
    }
}

bool byte_parts(const Type& type) {
    return type.is_blob() || (type.is_list() && type.elements.front().is_blob());
}

RegisterTypes register_types(const Function& fn) {
    RegisterTypes types;
    for (const auto& p:fn.parameters) types.emplace(p.id,&p.type);
    for (const auto& block:fn.blocks) {
        for (const auto& p:block.parameters) types.emplace(p.id,&p.type);
        for (const auto& inst:block.instructions) types.emplace(inst.result.id,&inst.result.type);
    }
    return types;
}

struct LoopSite {
    Reg id;
    PayloadBounds input,bytes;
    std::optional<Reg> root;
    LengthPath path{};
};

// A nested operation competes at its caller's position in the loop. Register
// numbers in a callee are local, so only the outer call ID is published.
struct CallTrace {
    std::vector<LoopSite>& sites;
    Reg caller;
    LengthPath path;
};

struct CallResult {
    std::optional<BlobSize> blob{};
    PrefixRange number{};
    std::optional<PrefixLinear> linear{};
};
// Size facts are specific to one call site. Only the shape of the control
// flow is reusable across invocations with different argument lengths.
struct BlobAnalysis {
    const VerifiedModule& module;
    std::unordered_map<std::string_view,const Function*> functions;
    std::unordered_map<const Function*,ListWorkPlan> loops;
    std::vector<const Function*> active;
    BlobNotes* notes{};
    std::size_t remaining=65536;

    explicit BlobAnalysis(const VerifiedModule& m):module(m) {}
    BlobPlan run(const Function&,const ListWorkPlan&,std::optional<std::size_t>,BlobReservations*,bool,
                 BlobFacts={},const PrefixFacts& ={},std::optional<BlobSize>* =nullptr,CallTrace* =nullptr);
    bool spend(std::size_t amount) {
        if (amount>remaining) {remaining=0;return false;}
        remaining-=amount;
        return true;
    }
    const Function* callee(const Instruction&);
    bool assume(const Instruction&,PrefixRange,const PrefixFacts&,PrefixFacts&);
    CallResult call(const Instruction&,const BlobFacts&,const PrefixFacts&,CallTrace* =nullptr);
};

// Both inline comparisons and predicates use identical endpoint rules.
bool refine_comparison(Op op,Reg x,Reg y,bool truth,const auto& get,PrefixFacts& out) {
    if (op==Op::Equal || op==Op::NotEqual) {
        if (truth!=(op==Op::Equal)) {
            if (get(x).single() && get(x)==get(y)) return false;
            auto exclude=[&](Reg r,const PrefixRange& other) {
                auto v=get(r);
                if (!other.single() || v.single()) return true;
                if (!v.exclude(other.lo)) return false;
                if (other.lo<v.lo) v.lower={};
                if (other.lo>v.hi) v.upper={};
                out[r]=std::move(v);
                return true;
            };
            return exclude(x,get(y)) && exclude(y,get(x));
        }
        auto both=get(x);
        if (!both.intersect(get(y))) return false;
        both.lower=both.upper={};
        out[x]=both;
        both.path=get(y).path;
        out[y]=std::move(both);
        return true;
    }
    if (!is_ordering(op)) return true;
    if ((op==Op::Greater || op==Op::GreaterEqual)==truth) std::swap(x,y);
    const unsigned delta=(op==Op::Less || op==Op::Greater)==truth;
    auto a=get(x),b=get(y);
    if (a.lo>b.hi || b.hi-a.lo<delta) return false;
    if (a.hi>b.hi-delta) a.upper={};
    if (b.lo<a.lo+delta) b.lower={};
    if (!a.intersect({0,b.hi-delta}) || !b.intersect({a.lo+delta,UINT64_MAX})) return false;
    out[x]=a;
    out[y]=b;
    return true;
}

// Project a bound on a checked UInt[64] expression back to its operands.
// Work on a private set of changes: an impossible guard must not leave
// partially updated facts in a block that continues to be inspected.
bool project_bounds(BlobAnalysis* analysis,PrefixFacts& changes,const LinearFacts& terms,
                    const auto& defs,const auto& origin,const auto& get) {
    std::vector<Reg> pending;
    for (const auto& [r,range]:changes) pending.push_back(r);
    std::unordered_set<Reg> expanded;
    auto read=[&](Reg r){return changes.contains(r)?changes.at(r):get(r);};
    auto restrict_range=[&](Reg r,const PrefixRange& allowed) {
        auto v=read(r);
        if (!v.intersect(allowed)) return false;
        if (v!=read(r)) {
            v.lower=v.upper={};
            changes[r]=std::move(v);
            pending.push_back(r);
        }
        return true;
    };
    auto narrow=[&](Reg r,std::uint64_t lo,std::uint64_t hi) {
        return lo<=hi && restrict_range(r,{lo,hi});
    };
    auto minus=[](std::uint64_t a,std::uint64_t b){return a>b?a-b:0;};
    auto plus=[](std::uint64_t a,std::uint64_t b){return a>UINT64_MAX-b?UINT64_MAX:a+b;};
    while (!pending.empty()) {
        auto r=pending.back();
        pending.pop_back();
        auto it=defs.find(r);
        if (it==defs.end() || !expanded.insert(r).second) continue;
        const auto& inst=*it->second;
        if (inst.result.type!=Type::natural(64)) continue;
        if (inst.op==Op::Call && analysis) {
            // Callee arguments use local register names, even when a
            // predecessor supplied their values through block parameters.
            PrefixFacts args,refined;
            for (auto arg:inst.operands) args[arg]=read(origin(arg));
            if (!analysis->assume(inst,read(r),args,refined)) return false;
            for (const auto& [arg,bound]:refined) {
                auto source=origin(arg);
                auto prior=read(source);
                if (!restrict_range(source,bound)) return false;
                if (bound.lo>prior.lo) changes.at(source).lower.alternative=bound.lower.alternative;
                if (bound.hi<prior.hi) changes.at(source).upper.alternative=bound.upper.alternative;
            }
            continue;
        }
        if (inst.operands.size()!=2) continue;
        if (inst.op!=Op::Add && inst.op!=Op::Sub && inst.op!=Op::Mul &&
            inst.op!=Op::FloorDiv && inst.op!=Op::Mod) continue;
        const auto x=origin(inst.operands[0]),y=origin(inst.operands[1]);
        const auto a=read(x),b=read(y),z=read(r);
        PrefixRange input;
        if (auto form=shared_linear(inst.op,x,y,terms,defs,origin,read,input)) {
            if (!form->restrict_input(input,z) || !restrict_range(form->root,input)) return false;
        }
        if (inst.op==Op::Mod) {
            // A known remainder fixes the residue of the dividend.
            if (b.single() && b.lo && z.single()) {
                PrefixRange allowed;
                if (z.lo>=b.lo || !allowed.align(b.lo,z.lo) || !restrict_range(x,allowed)) return false;
            }
            continue;
        }
        auto project=[&](const PrefixRange& z,const auto& narrow) {
            auto factor=[&](Reg arg,const PrefixRange& other) {
                if (!other.hi) return z.lo==0;
                // ceil(lo / hi) without forming lo + hi - 1. A zero factor
                // puts no upper bound on the other operand if zero is allowed.
                auto lo=z.lo/other.hi+(z.lo%other.hi!=0);
                auto hi=other.lo?z.hi/other.lo:(z.lo?z.hi:UINT64_MAX);
                return narrow(arg,lo,hi);
            };
            switch (inst.op) {
            case Op::Add:
                if (x==y) {
                    if (!factor(x,{2,2})) return false;
                } else if (z.hi<b.lo || z.hi<a.lo ||
                           !narrow(x,minus(z.lo,b.hi),z.hi-b.lo) ||
                           !narrow(y,minus(z.lo,a.hi),z.hi-a.lo)) return false;
                break;
            case Op::Sub:
                if (z.lo>UINT64_MAX-b.lo || a.hi<z.lo ||
                    !narrow(x,z.lo+b.lo,plus(z.hi,b.hi)) ||
                    !narrow(y,minus(a.lo,z.hi),a.hi-z.lo)) return false;
                break;
            case Op::Mul:
                if (!factor(x,b) || !factor(y,a)) return false;
                break;
            case Op::FloorDiv:
                if (b.single() && b.lo) {
                    const auto d=b.lo;
                    if (z.lo>UINT64_MAX/d) return false;
                    const auto hi=z.hi>=UINT64_MAX/d?UINT64_MAX:z.hi*d+(d-1);
                    if (!narrow(x,z.lo*d,hi)) return false;
                }
                break;
            default:break;
            }
            return true;
        };
        if (z.parts.empty()) {
            if (!project(z,narrow)) return false;
            continue;
        }
        // Each result interval is an alternative, not a simultaneous
        // constraint. Only publish after considering every feasible part.
        PrefixRange left,right;
        bool found=false;
        for (auto [lo,hi]:z.parts) {
            auto u=a,v=b;
            auto clip=[&](Reg arg,std::uint64_t low,std::uint64_t high) {
                return low<=high && (arg==x?u:v).intersect({low,high});
            };
            if (!project({lo,hi},clip)) continue;
            if (found) {
                left.include(u);
                right.include(v);
            } else {
                left=std::move(u);
                right=std::move(v);
                found=true;
            }
        }
        if (!found || !restrict_range(x,left) || (x!=y && !restrict_range(y,right))) return false;
    }
    return true;
}

std::uint64_t conversion_capacity(const Instruction& inst,const RegisterTypes& types) {
    const auto& type=*types.at(inst.operands.front());
    return inst.op==Op::ArrayToBytes?type.extent:(std::uint64_t(type.bits)+7)/8;
}

std::optional<BlobSize> blob_result(const Instruction&,const BlobFacts&);
struct PrefixSummary {
    PrefixFacts conversions;
    PrefixRange returned;
    std::optional<PrefixLinear> linear;
};
struct CallLengths {
    bool trace_calls;
    // For a traced helper, record only exits with one feasible successor.
    std::vector<const Edge*> selected{};
    std::unordered_map<Reg,PrefixFacts> values{};
    bool needs(const Instruction& inst) const {
        return inst.op==Op::Call && (trace_calls || byte_parts(inst.result.type));
    }
};
PrefixSummary prefix_sizes(const Function& fn,const RegisterTypes& types,const PrefixFacts& numbers,
                           const BlobFacts& blobs,CallLengths* calls,BlobAnalysis* analysis) {
    const auto u64=Type::natural(64);
    struct Incoming {
        PrefixFacts values;
        BlobFacts payloads;
        LinearFacts bindings;
        bool single_path{};
        const Span* guard{};
        unsigned visits{};
        bool queued{};
    };
    std::vector<Incoming> inputs(fn.blocks.size());
    std::vector<unsigned> predecessors;
    const bool trace=analysis && analysis->notes;
    // Scalar summaries have no call-site table of their own. Keep evaluating
    // predicates inside nested helpers under the same diagnostic budget.
    const bool flags=trace && (!calls || calls->trace_calls);
    auto tracked=[&](const Type& type){return type==u64 || (flags && type==Type::boolean());};
    if (trace) {
        predecessors.resize(fn.blocks.size());
        for (const auto& block:fn.blocks)
            for (const auto& edge:block.exit.edges) ++predecessors[edge.target];
    }
    // Only inputs reached without a previous merge are final on first
    // arrival. Never schedule an extra dataflow visit for diagnostic detail.
    std::unordered_map<Reg,Alternative> first_arm;
    inputs[0].single_path=trace;
    const bool summarize=analysis && !calls && fn.result==u64;
    if (summarize) for (const auto& param:fn.parameters)
        if (param.type==u64) inputs[0].bindings.emplace(param.id,PrefixLinear{param.id});
    inputs[0].values=numbers;
    inputs[0].payloads=blobs;
    // Resolve only blob calls feeding a length query. The normal payload
    // analysis handles other calls after this pass has established counts.
    std::unordered_set<Reg> measured;
    for (const auto& block:fn.blocks) for (const auto& inst:block.instructions)
        if (inst.op==Op::ByteLength || inst.op==Op::ListLength ||
            (inst.op==Op::Call && tracked(inst.result.type)))
            measured.insert(inst.operands.begin(),inst.operands.end());
    auto incoming=[&](const Edge& edge,Reg param)->std::optional<Reg> {
        const auto& params=fn.blocks[edge.target].parameters;
        for (std::size_t i=0;i<params.size();++i)
            if (params[i].id==param) return edge.arguments[i];
        return {};
    };
    auto guard_argument=[&](const Edge& edge)->std::optional<Reg> {
        const auto& body=fn.blocks[edge.target].instructions;
        if (body.empty() || (body.front().op!=Op::Require && body.front().op!=Op::Assert)) return {};
        return incoming(edge,body.front().operands.front());
    };
    std::deque<BlockId> pending{0};
    PrefixSummary summary;
    std::unordered_map<BlockId,PrefixRange> exits;
    std::unordered_map<BlockId,std::optional<PrefixLinear>> formulas;
    while (!pending.empty()) {
        auto id=pending.front();
        pending.pop_front();
        const auto& block=fn.blocks[id];
        auto& in=inputs[id];
        in.queued=false;
        ++in.visits;
        auto facts=in.values;
        auto local=in.payloads;
        LinearFacts terms;
        std::unordered_map<Reg,const Instruction*> defs;
        auto get=[&](Reg r) {
            auto it=facts.find(r);
            if (it!=facts.end()) return it->second;
            if (flags && *types.at(r)==Type::boolean()) return PrefixRange{0,1};
            return PrefixRange{};
        };
        // Apply both sides of a comparison to a single outgoing edge.
        auto refine=[&](Reg condition,bool truth,PrefixFacts& out) {
            auto it=defs.find(condition);
            while (it!=defs.end() && it->second->op==Op::Not) {
                truth=!truth;
                condition=it->second->operands.front();
                it=defs.find(condition);
            }
            if (auto known=get(condition);known.single()) return known.lo==truth;
            if (flags) {
                // The selected edge also constrains a forwarded Bool parameter.
                out[condition]={truth,truth};
            }
            if (it==defs.end()) return true;
            const auto& test=*it->second;
            PrefixFacts changes;
            if (test.op==Op::Call && analysis) {
                if (!analysis->assume(test,{truth,truth},facts,changes)) return false;
            } else {
                if (test.operands.size()!=2 || !tracked(*types.at(test.operands[0]))) return true;
                if (!refine_comparison(test.op,test.operands[0],test.operands[1],truth,get,changes)) return false;
            }
            if (!project_bounds(analysis,changes,terms,defs,[](Reg r){return r;},get)) return false;
            if (trace) trace_bounds(test,changes,get);
            for (const auto& [r,v]:changes) out[r]=v;
            return true;
        };
        for (const auto& inst:block.instructions) {
            auto r=inst.result.id;
            const auto& args=inst.operands;
            defs.emplace(r,&inst);
            if (inst.op==Op::ArrayToBytes && args.size()==2) summary.conversions[r]=get(args[1]);
            if (byte_parts(inst.result.type)) {
                if (inst.op==Op::Call && analysis && measured.contains(r)) {
                    if (auto size=analysis->call(inst,local,facts).blob) local.emplace(r,*size);
                } else if (inst.op==Op::ArrayToBytes || inst.op==Op::WriteBE || inst.op==Op::WriteLE) {
                    const auto capacity=conversion_capacity(inst,types);
                    auto count=args.size()==2?get(args[1]):PrefixRange{capacity,capacity};
                    if (count.intersect({0,capacity})) local.emplace(r,BlobSize{{count.lo,count.hi}});
                } else if (auto size=blob_result(inst,local)) local.emplace(r,*size);
            }
            if (calls && calls->needs(inst)) {
                for (auto arg:args) if (tracked(*types.at(arg))) calls->values[r][arg]=get(arg);
            }
            if (inst.op==Op::Require || inst.op==Op::Assert) refine(args[0],true,facts);
            if (inst.result.type==Type::boolean() && (flags || (analysis && inst.op==Op::Constant))) {
                if (inst.op==Op::Constant) {
                    auto bit=inst.literal->bits.getZExtValue();
                    facts[r]={bit,bit};
                } else if (inst.op==Op::Call) {
                    const auto value=analysis->call(inst,local,facts).number;
                    if (value.single()) facts[r]=value;
                } else if (inst.op==Op::Not || is_ordering(inst.op) ||
                           inst.op==Op::Equal || inst.op==Op::NotEqual) {
                    // A comparison can itself be an argument of a nested call.
                    PrefixFacts scratch;
                    if (!refine(r,false,scratch)) facts[r]={1,1};
                    else if (!refine(r,true,scratch)) facts[r]={0,0};
                }
                continue;
            }
            if (inst.result.type!=u64) continue;
            if (inst.op==Op::Constant || inst.op==Op::ArrayLength) {
                const auto n=inst.op==Op::Constant?inst.literal->bits.getZExtValue():types.at(args[0])->extent;
                facts[r]={n,n};
            } else if (inst.op==Op::Call && analysis) {
                auto result=analysis->call(inst,local,facts);
                facts[r]=std::move(result.number);
                if (result.linear) terms.emplace(r,*result.linear);
            } else if ((inst.op==Op::ByteLength || inst.op==Op::ListLength) && local.contains(args[0])) {
                const auto& input=local.at(args[0]);
                auto size=inst.op==Op::ByteLength?input.bytes:input.parts;
                facts[r]={size.lo,size.hi};
            } else if (args.size()==2) {
                facts[r]=prefix_arithmetic(inst.op,args[0],args[1],r,terms,defs,[](Reg arg){return arg;},get);
            }
            if (!trace || !facts.contains(r)) continue;
            auto& value=facts.at(r);
            if (inst.op==Op::Call) {
                if (!value.path.empty()) value.path=length_step(inst,value.path);
            } else if (args.size()==2) {
                auto left=get(args[0]),right=get(args[1]);
                // Preserve the relevant endpoint through monotone arithmetic
                // with a constant. Subtraction reverses the right operand.
                if (right.single() && (inst.op==Op::Add || inst.op==Op::Sub ||
                    ((inst.op==Op::Mul || inst.op==Op::FloorDiv) && right.lo)) &&
                    !right.lower.condition && !right.upper.condition) {
                    value.lower=left.lower;
                    value.upper=left.upper;
                    // Floor division can collapse distinct extrema to a tie.
                    if (inst.op==Op::FloorDiv && right.lo>1)
                        value.lower.alternative=value.upper.alternative={};
                } else if (left.single() && (inst.op==Op::Add || inst.op==Op::Sub ||
                           (inst.op==Op::Mul && left.lo)) &&
                           !left.lower.condition && !left.upper.condition) {
                    value.lower=inst.op==Op::Sub?right.upper:right.lower;
                    value.upper=inst.op==Op::Sub?right.lower:right.upper;
                }
                // Follow a single nested call through arithmetic such as f(n)+1.
                auto nested=[](const LengthPath& path) {
                    return std::any_of(path.begin(),path.end(),[](auto i){return i->op==Op::Call;});
                };
                bool a=nested(left.path),b=nested(right.path);
                value.path=a==b?length_step(inst):length_step(inst,a?left.path:right.path);
            } else value.path=length_step(inst);
        }
        // Convert block-local identities to original function parameters.
        auto binding=[&](Reg r)->std::optional<PrefixLinear> {
            auto term=linear_term(r,terms,defs,[](Reg arg){return arg;},get);
            auto it=in.bindings.find(term.root);
            if (it==in.bindings.end() || !term.substitute(it->second)) return {};
            return term;
        };
        // Replace provisional exit facts if a later predecessor widens them.
        if (tracked(fn.result) && block.exit.kind==ExitKind::Return) {
            exits[id]=get(*block.exit.value);
            if (summarize) formulas[id]=binding(*block.exit.value);
        }
        const Edge* selected=nullptr;
        for (std::size_t k=0;k<block.exit.edges.size();++k) {
            const auto& edge=block.exit.edges[k];
            auto& target=inputs[edge.target];
            PrefixFacts adjusted;
            if (block.exit.kind==ExitKind::Branch && !refine(*block.exit.value,k==0,adjusted)) continue;
            // MIR terminators have at most two successors.
            selected=selected?nullptr:&edge;
            const auto& successor=fn.blocks[edge.target];
            const auto& params=successor.parameters;
            // A short-circuit join may immediately test its Bool again.
            // If false goes straight to a failing guard, only true can
            // reach any later operation. Filter before merging the inputs.
            auto required=guard_argument(edge);
            if (successor.instructions.empty() && successor.exit.kind==ExitKind::Branch) {
                auto rejected=guard_argument(successor.exit.edges[1]);
                if (rejected && rejected==successor.exit.value)
                    required=incoming(edge,*rejected);
            }
            if (required) {
                if (block.exit.kind==ExitKind::Branch && *required==*block.exit.value) {
                    if (k!=0) continue;
                } else if (block.exit.kind==ExitKind::Jump && !refine(*required,true,adjusted)) continue;
            }
            bool changed=!target.visits;
            target.single_path=trace && in.single_path && predecessors[edge.target]==1;
            if (target.single_path)
                target.guard=block.exit.kind==ExitKind::Branch?&block.exit.span:in.guard;
            for (std::size_t i=0;i<params.size();++i) {
                auto arg=edge.arguments[i];
                if (byte_parts(params[i].type)) {
                    auto source=local.find(arg);
                    auto key=params[i].id;
                    if (!target.queued && !target.visits) {
                        if (source!=local.end()) target.payloads.emplace(key,source->second);
                    } else if (auto dest=target.payloads.find(key);dest!=target.payloads.end()) {
                        // Only retain invariant payloads. Losing one on a back
                        // edge must invalidate any provisional return length.
                        if (source==local.end() || source->second.bytes!=dest->second.bytes ||
                            source->second.parts!=dest->second.parts) {
                            target.payloads.erase(dest);
                            changed=true;
                        }
                    }
                    continue;
                }
                if (!tracked(params[i].type)) continue;
                if (summarize && params[i].type==u64) {
                    // A join may invalidate a formula even if both arms
                    // produce identical numeric intervals.
                    auto key=params[i].id;
                    if (!target.queued && !target.visits) {
                        if (auto term=binding(arg)) target.bindings.emplace(key,*term);
                    } else if (auto it=target.bindings.find(key);it!=target.bindings.end() &&
                               binding(arg)!=it->second) {
                        target.bindings.erase(it);
                        changed=true;
                    }
                }
                auto next=adjusted.contains(arg)?adjusted.at(arg):get(arg);
                if (trace && predecessors[edge.target]>1) {
                    next.path.clear();
                    next.lower=next.upper={};
                    // Two arms evaluated before their join, e.g. a local
                    // if-expression. Only cite values defined in the arm.
                    if (in.single_path && predecessors[edge.target]==2 && !target.visits &&
                        params[i].type==u64 && defs.contains(arg)) {
                        auto key=params[i].id;
                        Alternative site{&defs.at(arg)->span,in.guard};
                        if (!target.values.contains(key)) first_arm.emplace(key,site);
                        else if (first_arm.contains(key))
                            trace_alternative(target.values.at(key),next,first_arm.at(key),site);
                    }
                }
                auto [it,first]=target.values.emplace(params[i].id,next);
                if (first) {changed=true;continue;}
                auto& prev=it->second;
                // Widen growing loop inputs, retaining invariant bounds.
                const bool widen=(edge.target<=id && target.visits) || target.visits>=8;
                if (widen) {
                    if (prev.step!=1) {prev.step=1;changed=true;}
                    if (!prev.parts.empty()) {prev.parts.clear();changed=true;}
                    if (next.lo<prev.lo) {prev.lo=0;changed=true;}
                    if (next.hi>prev.hi) {prev.hi=UINT64_MAX;changed=true;}
                } else {
                    auto before=prev;
                    prev.include(next);
                    if (prev!=before) changed=true;
                }
            }
            if (changed && !target.queued) {
                pending.push_back(edge.target);
                target.queued=true;
            }
        }
        // A loop backedge can invalidate a previously unique successor.
        if (calls && !calls->selected.empty()) calls->selected[id]=selected;
    }
    if (tracked(fn.result) && !exits.empty()) {
        auto it=exits.begin();
        auto result=it->second;
        auto site=[&](BlockId id) {
            return Alternative{trace?&fn.blocks[id].exit.span:nullptr,inputs[id].guard};
        };
        auto first=site(it->first);
        for (++it;it!=exits.end();++it) {
            include_alternative(result,it->second,first,site(it->first));
            first={};
        }
        summary.returned=result;
        if (!formulas.empty()) {
            summary.linear=formulas.begin()->second;
            for (const auto& [id,form]:formulas)
                if (form!=summary.linear) {summary.linear.reset();break;}
        }
    }
    return summary;
}

struct Conversion {
    std::uint64_t capacity;
    PrefixRange range;
    bool exact() const { return range.single() && range.hi<=capacity; }
    PrefixRange on_success() const {
        auto result=range;
        if (result.lo<=capacity) result.intersect({0,capacity});
        return result;
    }
};
using Conversions=std::unordered_map<Reg,Conversion>;
Conversions conversion_sizes(const Function& fn,const PrefixFacts& numbers={},const BlobFacts& blobs={},
                             CallLengths* calls=nullptr,BlobAnalysis* analysis=nullptr) {
    std::vector<const Instruction*> sites;
    bool need_prefixes=calls && !calls->selected.empty();
    for (const auto& block:fn.blocks) for (const auto& inst:block.instructions) {
        if (inst.op==Op::ArrayToBytes || inst.op==Op::WriteBE || inst.op==Op::WriteLE)
            sites.push_back(&inst);
        if (calls && calls->needs(inst)) need_prefixes=true;
    }
    if (!need_prefixes && sites.empty()) return {};

    const auto types=register_types(fn);
    PrefixFacts prefixes;
    if (need_prefixes || std::any_of(sites.begin(),sites.end(),[](auto inst){return inst->operands.size()==2;}))
        prefixes=prefix_sizes(fn,types,numbers,blobs,calls,analysis).conversions;
    Conversions result;
    for (const auto* inst:sites) {
        const auto& args=inst->operands;
        const auto capacity=conversion_capacity(*inst,types);
        Conversion size{capacity,{capacity,capacity}};
        if (args.size()==2) size.range=prefixes[inst->result.id];
        result.emplace(inst->result.id,size);
    }
    return result;
}

std::optional<BlobSize> blob_result(const Instruction& inst,const BlobFacts& facts) {
    const auto& type=inst.result.type;
    const auto& args=inst.operands;
    if (inst.op==Op::Constant && type.is_blob()) return BlobSize{inst.literal->data.size()};
    if (inst.op==Op::JoinList) {
        auto sep=facts.find(args[0]),list=facts.find(args[1]);
        if (list==facts.end() || list->second.root) return {};
        auto bytes=list->second.bytes;
        const auto parts=list->second.parts;
        if (parts.hi<=1) return BlobSize{bytes};
        if (sep==facts.end() || sep->second.root) return {};
        if (!bytes.add(sep->second.bytes,{parts.lo?parts.lo-1:0,parts.hi-1})) return {};
        return BlobSize{bytes};
    }
    if (inst.op!=Op::Add && inst.op!=Op::TextJoin && inst.op!=Op::List &&
        inst.op!=Op::ListAppend && inst.op!=Op::ListAppendCow) return {};
    BlobSize result{0,0};
    for (auto r:args) {
        auto it=facts.find(r);
        if (it==facts.end()) return {};
        const auto& part=it->second;
        if (part.root) {
            // Repeating the accumulator twice is not linear growth.
            if (result.root || (type.is_list() && (inst.op==Op::List || r!=args.front()))) return {};
            result.root=part.root;
        }
        if (!result.bytes.add(part.bytes) || !result.parts.add(part.parts)) return {};
    }
    if (type.is_blob()) result.parts=1;
    return result;
}

// Retain the first five components and an aggregate tail. A final list
// separator total always has its own slot, even for long lists.
void trace_fields(BlobSize& result,const Instruction& inst,const BlobFacts& facts) {
    result.source=&inst;
    if (result.root || inst.op==Op::Constant) return;
    auto append=[&](Contribution item) {
        if (result.fields.size()<5)
            result.fields.push_back(item);
        else {
            if (result.fields.size()==5) result.fields.push_back({0,&inst,Contribution::Rest});
            // Nonnegative sub-sums fit because blob_result checked the total.
            result.fields.back().bytes.add(item.bytes);
        }
    };
    auto add_part=[&](const BlobSize& part,bool list) {
        if (list && !part.parts.hi) return;
        // A list element is one field, even when built by concatenation.
        if (!part.fields.empty() && (list || inst.result.type.is_blob())) {
            for (const auto& field:part.fields) append(field);
        } else append({part.bytes,part.source?part.source:&inst,list?Contribution::Items:Contribution::Field});
    };
    if (inst.op==Op::JoinList) {
        const auto& list=facts.at(inst.operands[1]);
        add_part(list,true);
        if (list.parts.hi>1) {
            const auto& sep=facts.at(inst.operands[0]);
            PayloadBounds total{result.bytes.lo-list.bytes.lo,result.bytes.hi-list.bytes.hi};
            result.fields.push_back({total,sep.source?sep.source:&inst,Contribution::Separators});
        }
    } else if (inst.op==Op::Add || inst.op==Op::TextJoin || inst.op==Op::List ||
               inst.op==Op::ListAppend || inst.op==Op::ListAppendCow) {
        for (auto arg:inst.operands) {
            const bool list=inst.result.type.is_list() &&
                (inst.op==Op::Add || (inst.op!=Op::List && arg==inst.operands.front()));
            add_part(facts.at(arg),list);
        }
    }
}

void explain_fields(BlobNotes& notes,Reg id,const BlobSize& size) {
    unsigned index=0;
    for (const auto& part:size.fields) {
        std::string label=part.kind==Contribution::Separators?"separators":
                          part.kind==Contribution::Items?"list items":
                          part.kind==Contribution::Rest?"remaining components":"field "+std::to_string(++index);
        label+=": "+std::to_string(part.bytes.lo);
        if (!part.bytes.exact()) label+=" to "+std::to_string(part.bytes.hi);
        label+=part.bytes==PayloadBounds{1}?" byte":" bytes";
        notes.related[id].push_back({std::move(label),part.source->span});
    }
}

// Both values refer to iteration one. Each subsequent iteration adds
// the same whole-body growth to the entry, input and output bounds.
struct Accumulator {
    PayloadBounds seed,input;
};
// Zero-based, with trips denoting no crossing. Compare before adding one
// so a very large trip count or byte limit cannot wrap the sentinel.
struct Crossings {
    std::uint64_t possible,certain;
};
Crossings crossings(PayloadBounds first,PayloadBounds step,std::uint64_t trips,std::uint64_t limit) {
    auto index=[&](std::uint64_t base,std::uint64_t increment) {
        if (base>limit) return std::uint64_t{0};
        if (!increment) return trips;
        auto last_safe=(limit-base)/increment;
        return last_safe<trips?last_safe+1:trips;
    };
    return {index(first.hi,step.hi),index(first.lo,step.lo)};
}

std::string blob_report(PayloadBounds first,PayloadBounds step,std::uint64_t trips,
                        bool loop,std::optional<std::size_t> limit,
                        std::optional<Accumulator> accumulator={}) {
    if (!trips) return "range payload copied: 0 bytes | 0 iterations";
    // Count output at this source site, not live memory or allocation capacity.
    auto decimal=[](const llvm::APInt& n) {
        llvm::SmallString<64> s;
        n.toStringUnsigned(s);
        return s.str().str();
    };
    auto last=[&](auto base,auto increment){return llvm::APInt(192,increment)*(trips-1)+base;};
    auto low=last(first.lo,step.lo),high=last(first.hi,step.hi);
    const auto hit=limit?crossings(first,step,trips,*limit):Crossings{trips,trips};
    auto breakdown=[&](std::uint64_t i,bool upper,std::string_view label) {
        if (!accumulator) return std::string{};
        auto bound=[&](PayloadBounds b){return upper?b.hi:b.lo;};
        auto seed=bound(accumulator->seed),input=bound(accumulator->input);
        auto start=llvm::APInt(192,bound(step))*i+seed;
        std::string text=" | ";
        text+=label;
        auto bytes=[](std::uint64_t n){return std::to_string(n)+(n==1?" byte":" bytes");};
        text+="iteration start "+decimal(start)+(start==1?" byte":" bytes");
        if (input>seed) text+=" | added earlier this iteration "+bytes(input-seed);
        text+=" | this operation adds "+bytes(bound(first)-input);
        if (!upper && (start+(input-seed)).ugt(*limit))
            text+=" | input already above limit";
        return text;
    };
    if (first.exact() && step.exact()) {
        if (hit.certain<trips) {
            auto i=hit.certain;
            auto text=std::string("exceeds --blob-bytes if reached: ");
            if (loop) text+="iteration "+std::to_string(i+1)+" | ";
            return text+"needs "+decimal(llvm::APInt(192,step.lo)*i+first.lo)+" bytes, limit "+
                   std::to_string(*limit)+breakdown(i,false,"");
        }
        if (!loop) return "payload copied: "+std::to_string(first.lo)+" bytes";
        auto total=((low+first.lo)*trips).lshr(1);
        return "range payload copied: "+decimal(total)+" bytes | "+std::to_string(trips)+
               " iterations | last output "+decimal(low)+" bytes";
    }
    auto note=std::string("output size: ")+decimal(low)+" to "+decimal(high)+" bytes";
    if (loop) {
        auto least=((low+first.lo)*trips).lshr(1),most=((high+first.hi)*trips).lshr(1);
        note="range output: "+decimal(least)+" to "+decimal(most)+" bytes | "+std::to_string(trips)+
             " iterations | last "+note;
    }
    if (hit.possible<trips) {
        const auto [possible,certain]=hit;
        if (possible<certain) {
            note+=" | may exceed --blob-bytes limit "+std::to_string(*limit);
            if (loop) note+=" from iteration "+std::to_string(possible+1)+breakdown(possible,true,"upper bound: ");
        }
        if (certain<trips) {
            note+=" | exceeds --blob-bytes if reached: ";
            if (loop) note+="iteration "+std::to_string(certain+1)+" | ";
            auto needed=llvm::APInt(192,step.lo)*certain+first.lo;
            note+="needs at least "+decimal(needed)+" bytes, limit "+std::to_string(*limit)+
                  breakdown(certain,false,"lower bound: ");
        }
    }
    return note;
}

const Function* BlobAnalysis::callee(const Instruction& inst) {
    if (!remaining || active.size()>8) return {};
    if (functions.empty())
        for (const auto& fn:module.get().functions) functions.emplace(fn.name,&fn);
    const auto* child=functions.at(inst.callee);
    if (std::find(active.begin(),active.end(),child)!=active.end()) return {};
    if (!spend(1+child->parameters.size())) return {};
    for (const auto& block:child->blocks)
        if (!spend(1+block.parameters.size()+block.instructions.size())) return {};
    return child;
}

// Project the requested Bool or UInt[64] result onto the original scalar parameters.
// Keep paths separate until return: a missing constraint on just one path
// must prevent narrowing that parameter on the caller's side.
bool BlobAnalysis::assume(const Instruction& call,PrefixRange expected,const PrefixFacts& values,PrefixFacts& out) {
    const auto* fn=callee(call);
    if (!fn) return true;
    active.push_back(fn);
    const auto types=register_types(*fn);
    const auto u64=Type::natural(64);
    struct Path {
        BlockId id{};
        PrefixFacts ranges;
        LinearFacts terms;
        std::unordered_map<Reg,Reg> origins;
        std::unordered_set<BlockId> seen;
        std::vector<std::pair<Reg,std::uint64_t>> exclusions;
        const Span* guard{};
        Reg origin(Reg r) const {return origins.contains(r)?origins.at(r):r;}
    };
    std::vector<Path> paths(1);
    PrefixFacts initial;
    for (std::size_t i=0;i<call.operands.size();++i) {
        const auto& param=fn->parameters[i];
        if (param.type!=u64 && param.type!=Type::boolean()) continue;
        auto found=values.find(call.operands[i]);
        auto range=param.type==u64?PrefixRange{}:PrefixRange{0,1};
        if (found!=values.end()) range=found->second;
        initial.emplace(param.id,range);
    }
    paths.front().ranges=initial;
    std::unordered_map<Reg,const Instruction*> defs;
    for (const auto& block:fn->blocks)
        for (const auto& inst:block.instructions) defs.emplace(inst.result.id,&inst);

    auto intersect=[](PrefixFacts& ranges,Reg r,PrefixRange bound) {
        auto [it,fresh]=ranges.emplace(r,bound);
        if (fresh) return true;
        auto& current=it->second;
        auto lo=current.lo,hi=current.hi;
        if (!current.intersect(bound)) return false;
        if (current.lo>lo) current.lower=bound.lower;
        if (current.hi<hi) current.upper=bound.upper;
        return true;
    };
    PrefixFacts joined;
    Alternative first_exit;
    bool matched=false;
    while (!paths.empty()) {
        auto path=std::move(paths.back());
        paths.pop_back();
        const auto& block=fn->blocks[path.id];
        if (!path.seen.insert(path.id).second ||
            !spend(1+block.instructions.size()+path.ranges.size()+path.terms.size()+path.origins.size()+path.seen.size()+path.exclusions.size())) {
            active.pop_back();
            return true; // Discard all provisional exits on a cycle or cutoff.
        }
        auto constrain=[&](Path& state,Reg value,PrefixRange wanted) {
            auto r=state.origin(value);
            auto& ranges=state.ranges;
            auto get=[&](Reg arg) {
                if (ranges.contains(arg)) return ranges.at(arg);
                return *types.at(arg)==Type::boolean()?PrefixRange{0,1}:PrefixRange{};
            };
            auto apply=[&](PrefixFacts changes,const Instruction* test=nullptr) {
                if (!project_bounds(this,changes,state.terms,defs,[&](Reg arg){return state.origin(arg);},get)) return false;
                if (notes && test) trace_bounds(*test,changes,[&](Reg arg){return get(state.origin(arg));});
                for (const auto& [arg,bound]:changes) ranges[arg]=bound;
                return true;
            };
            // Intersect before joining. An out-of-range constant return
            // makes only this path infeasible.
            if (*types.at(r)==u64) {
                if (!intersect(ranges,r,wanted)) return false;
                return apply({{r,ranges.at(r)}});
            }
            bool take=wanted.lo!=0;
            while (defs.contains(r) && defs.at(r)->op==Op::Not) {
                r=state.origin(defs.at(r)->operands.front());
                take=!take;
            }
            if (auto known=get(r);known.single()) return known.lo==take;
            ranges[r]={take,take};
            if (!defs.contains(r)) return true;
            const auto& inst=*defs.at(r);
            PrefixFacts changes;
            if (inst.op==Op::Call) {
                PrefixFacts args,refined;
                for (auto arg:inst.operands) {
                    auto source=state.origin(arg);
                    if (ranges.contains(source)) args[arg]=ranges.at(source);
                }
                if (!assume(inst,{take,take},args,refined)) return false;
                for (const auto& [arg,bound]:refined)
                    if (!intersect(changes,state.origin(arg),bound)) return false;
            } else {
                if (inst.operands.size()!=2) return true;
                const auto& type=*types.at(inst.operands[0]);
                if (type!=u64 && type!=Type::boolean()) return true;
                auto x=state.origin(inst.operands[0]),y=state.origin(inst.operands[1]);
                if (!refine_comparison(inst.op,x,y,take,get,changes)) return false;
                // A hole can become an endpoint after the return value
                // has narrowed the parameter, e.g. n != 11 then n <= 11.
                if ((inst.op==Op::NotEqual && take) || (inst.op==Op::Equal && !take)) {
                    if (initial.contains(x) && get(y).single()) state.exclusions.emplace_back(x,get(y).lo);
                    if (initial.contains(y) && get(x).single()) state.exclusions.emplace_back(y,get(x).lo);
                }
            }
            return apply(std::move(changes),&inst);
        };
        bool feasible=true;
        for (const auto& inst:block.instructions) {
            if (inst.op==Op::Require || inst.op==Op::Assert) {
                if (!constrain(path,inst.operands.front(),{1,1})) {
                    feasible=false;
                    break;
                }
            } else if (inst.op==Op::Constant && (inst.result.type==u64 || inst.result.type==Type::boolean())) {
                auto value=inst.literal->bits.getZExtValue();
                path.ranges[inst.result.id]={value,value};
            } else if (inst.op==Op::Call && inst.result.type==u64) {
                // A disequality can exclude an endpoint only if we know
                // the forward range before projecting the comparison.
                PrefixFacts args;
                for (auto arg:inst.operands) {
                    auto source=path.origin(arg);
                    if (path.ranges.contains(source)) args[arg]=path.ranges.at(source);
                }
                auto result=this->call(inst,{},args);
                path.ranges[inst.result.id]=std::move(result.number);
                if (result.linear) {
                    result.linear->root=path.origin(result.linear->root);
                    path.terms.emplace(inst.result.id,*result.linear);
                }
            } else if (inst.result.type==u64 && inst.operands.size()==2 &&
                       (inst.op==Op::Add || inst.op==Op::Sub || inst.op==Op::Mul ||
                        inst.op==Op::FloorDiv || inst.op==Op::Mod)) {
                auto x=path.origin(inst.operands[0]),y=path.origin(inst.operands[1]);
                path.ranges[inst.result.id]=prefix_arithmetic(inst.op,x,y,inst.result.id,path.terms,defs,
                    [&](Reg arg){return path.origin(arg);},
                    [&](Reg arg){return path.ranges.contains(arg)?path.ranges.at(arg):PrefixRange{};});
            }
        }
        if (!feasible) continue;
        if (block.exit.kind==ExitKind::Return) {
            if (!constrain(path,*block.exit.value,expected)) continue;
            if (!path.exclusions.empty()) {
                std::unordered_map<Reg,std::unordered_set<std::uint64_t>> excluded;
                for (auto [r,v]:path.exclusions) excluded[r].insert(v);
                for (const auto& [r,values]:excluded) {
                    auto& range=path.ranges.at(r);
                    while (!range.single() && values.contains(range.lo)) {
                        if (!range.exclude(range.lo)) {feasible=false;break;}
                        range.lower={};
                    }
                    while (!range.single() && values.contains(range.hi)) {
                        if (!range.exclude(range.hi)) {feasible=false;break;}
                        range.upper={};
                    }
                    if (range.single() && values.contains(range.lo)) feasible=false;
                }
                if (!feasible) continue;
            }
            Alternative site;
            if (notes && fn->result==u64) {
                auto r=path.origin(*block.exit.value);
                site={defs.contains(r)?&defs.at(r)->span:&block.exit.span,path.guard};
            }
            for (const auto& [r,original]:initial) {
                const auto& range=path.ranges.at(r);
                auto [it,fresh]=joined.emplace(r,range);
                if (!fresh) include_alternative(it->second,range,first_exit,site);
            }
            first_exit=matched?Alternative{}:site;
            matched=true;
        }
        for (std::size_t k=0;k<block.exit.edges.size();++k) {
            auto next=path;
            if (block.exit.kind==ExitKind::Branch) {
                if (!constrain(next,*block.exit.value,{k==0,k==0})) continue;
                if (notes) next.guard=&block.exit.span;
            }
            const auto& edge=block.exit.edges[k];
            const auto& params=fn->blocks[edge.target].parameters;
            next.id=edge.target;
            for (std::size_t i=0;i<params.size();++i) next.origins[params[i].id]=path.origin(edge.arguments[i]);
            paths.push_back(std::move(next));
        }
    }
    active.pop_back();
    if (!matched) return false;
    // Multiple parameters can refer to the same caller register. Only
    // publish their intersection after checking that it is nonempty.
    PrefixFacts projected;
    for (std::size_t i=0;i<call.operands.size();++i) {
        auto r=fn->parameters[i].id;
        if (!joined.contains(r) || joined.at(r)==initial.at(r)) continue;
        if (!intersect(projected,call.operands[i],joined.at(r))) return false;
    }
    for (const auto& [r,bound]:projected) out[r]=bound;
    return true;
}

CallResult BlobAnalysis::call(const Instruction& inst,const BlobFacts& facts,const PrefixFacts& values,CallTrace* trace) {
    const auto* child=callee(inst);
    if (!child) return {};
    BlobFacts inputs;
    PrefixFacts numbers;
    for (std::size_t i=0;i<inst.operands.size();++i) {
        auto arg=inst.operands[i],param=child->parameters[i].id;
        // A traced helper checks for a unique path before using a growing argument.
        if (auto it=facts.find(arg);it!=facts.end() && (!it->second.root || trace))
            inputs.emplace(param,it->second);
        if (auto it=values.find(arg);it!=values.end()) numbers.emplace(param,it->second);
    }
    if (!trace && (inst.result.type==Type::natural(64) || inst.result.type==Type::boolean())) {
        active.push_back(child);
        auto result=prefix_sizes(*child,register_types(*child),numbers,inputs,nullptr,this);
        active.pop_back();
        // Callee register numbers must never escape into the caller.
        if (result.linear) {
            for (std::size_t i=0;i<inst.operands.size();++i) {
                if (child->parameters[i].id!=result.linear->root) continue;
                result.linear->root=inst.operands[i];
                return {{},std::move(result.returned),result.linear};
            }
        }
        return {{},std::move(result.returned)};
    }
    auto [it,fresh]=loops.try_emplace(child);
    if (fresh && child->blocks.size()>=3) {
        std::vector<StraightRange> ranges;
        loop_visits(*child,functions,{},&ranges);
        for (auto& range:ranges)
            it->second.loops.emplace(range.header,ListWorkPlan::Loop{range.trips,std::move(range.body)});
    }
    std::optional<BlobSize> result;
    run(*child,it->second,{},nullptr,false,std::move(inputs),numbers,&result,trace);
    return {result,{}};
}

BlobPlan BlobAnalysis::run(const Function& fn,const ListWorkPlan& plan,std::optional<std::size_t> limit,
                           BlobReservations* reservations,bool suggest,BlobFacts facts,
                           const PrefixFacts& numbers,std::optional<BlobSize>* returned,CallTrace* trace) {
    active.push_back(&fn);
    BlobPlan reports;
    CallLengths lengths{trace || (notes && limit && !plan.loops.empty())};
    // A length query on a growing argument cannot use its first-pass size.
    BlobFacts invariant;
    if (trace) for (const auto& [r,value]:facts)
        if (!value.root) invariant.emplace(r,value);
    if (trace && fn.blocks.size()>1) lengths.selected.resize(fn.blocks.size());
    const auto conversions=conversion_sizes(fn,numbers,trace?invariant:facts,&lengths,this);
    std::unordered_set<const Block*> known;
    const Block* selected_return=nullptr;
    if (trace) {
        BlockId id=0;
        while (known.insert(&fn.blocks[id]).second) {
            const auto& block=fn.blocks[id];
            if (block.exit.kind==ExitKind::Return) {selected_return=&block;break;}
            if (lengths.selected.empty() || !lengths.selected[id]) break;
            id=lengths.selected[id]->target;
        }
        // A loop inside the callee has its own register space. Keep the
        // caller's growth only when we can follow one path all the way out.
        if (!selected_return) facts=std::move(invariant);
    }
    // Process a range as one node. Other cycles stay unresolved rather than
    // publishing a speculative size from their first incoming edge.
    std::vector<std::size_t> incoming(fn.blocks.size());
    for (const auto& block:fn.blocks)
        for (const auto& edge:block.exit.edges) ++incoming[edge.target];
    for (const auto& [header,loop]:plan.loops) --incoming[header];
    std::deque<BlockId> pending{0};
    std::unordered_set<BlockId> seen;
    auto forward=[&](const Edge& edge,bool merge) {
        const auto& params=fn.blocks[edge.target].parameters;
        for (std::size_t i=0;i<params.size();++i) if (byte_parts(params[i].type)) {
            auto source=facts.find(edge.arguments[i]);
            auto target=params[i].id;
            if (merge) {
                auto dest=facts.find(target);
                if (dest==facts.end()) continue;
                if (source==facts.end() || dest->second.root!=source->second.root) facts.erase(dest);
                else dest->second.include(source->second);
            } else if (source!=facts.end()) facts.emplace(target,source->second);
        }
    };
    auto publish=[&](const Edge& edge) {
        forward(edge,!seen.insert(edge.target).second);
        if (!--incoming[edge.target]) pending.push_back(edge.target);
    };
    auto evaluate=[&](const Block& block,std::vector<LoopSite>* sites) {
        // Stop tracing at an unresolved split, even if its arms rejoin.
        auto parent=trace && known.contains(&block)?trace:nullptr;
        for (const auto& inst:block.instructions) {
            if (inst.op==Op::Call) {
                std::optional<CallTrace> nested;
                if (parent) {
                    nested.emplace(*parent);
                    nested->path.push_back(&inst);
                } else if (sites && notes && limit) nested.emplace(*sites,inst.result.id,LengthPath{});
                if (!nested && !byte_parts(inst.result.type)) continue;
                if (auto output=call(inst,facts,lengths.values[inst.result.id],nested?&*nested:nullptr).blob) {
                    if (returned && !output->path.empty()) output->path=length_step(inst,output->path);
                    facts.emplace(inst.result.id,*output);
                    if (!returned && !output->root && inst.result.type.is_blob()) {
                        auto size=output->bytes;
                        auto text="return size: "+std::to_string(size.lo);
                        if (!size.exact()) text+=" to "+std::to_string(size.hi);
                        text+=" bytes";
                        if (limit && size.hi>*limit) {
                            text+=size.lo>*limit?" | result above ":" | upper bound above ";
                            text+="--blob-bytes limit "+std::to_string(*limit);
                            if (notes) {
                                explain_length(*notes,inst.result.id,output->path);
                                explain_fields(*notes,inst.result.id,*output);
                            }
                        }
                        reports.emplace(inst.result.id,std::move(text));
                    }
                }
                continue; // Returning an existing payload does not imply a copy.
            }
            if (!byte_parts(inst.result.type)) continue;
            std::optional<BlobSize> size;
            if (auto it=conversions.find(inst.result.id);it!=conversions.end()) {
                const auto& conversion=it->second;
                if (conversion.range.lo>conversion.capacity) continue;
                auto count=conversion.on_success();
                size=BlobSize{{count.lo,count.hi}};
                if (notes && inst.operands.size()==2)
                    size->path=length_step(inst,conversion.range.path);
                if (notes) size->source=&inst;
                if (!conversion.exact() && !parent) {
                    if (sites && limit && !returned) sites->push_back({inst.result.id,{},size->bytes,{}});
                    facts.emplace(inst.result.id,*size);
                    continue;
                }
            } else {
                size=blob_result(inst,facts);
                if (!size) continue;
                if (notes) trace_fields(*size,inst,facts);
            }
            if (notes && limit && size->bytes.hi>*limit && inst.result.type.is_blob())
                explain_fields(*notes,inst.result.id,*size);
            facts.emplace(inst.result.id,*size);
            if ((returned && !parent) || !inst.result.type.is_blob() || inst.op==Op::Constant) continue;
            if (sites || parent) {
                // Capture the operand before closing the backedge. The header
                // facts will later contain the final size or be discarded.
                PayloadBounds input;
                if ((limit || parent) && size->root) for (auto arg:inst.operands) {
                    const auto& operand=facts.at(arg);
                    if (operand.root==size->root) {input=operand.bytes;break;}
                }
                if (parent) {
                    auto path=parent->path;
                    path.push_back(&inst);
                    parent->sites.push_back({parent->caller,input,size->bytes,size->root,std::move(path)});
                } else sites->push_back({inst.result.id,input,size->bytes,size->root});
            } else reports.emplace(inst.result.id,blob_report(size->bytes,0,1,false,limit));
        }
    };
    while (!pending.empty()) {
        auto id=pending.front();
        pending.pop_front();
        const auto& block=fn.blocks[id];
        if (selected_return) {
            // Unselected predecessors must not delay a merge or contribute
            // payload sizes to the selected return.
            evaluate(block,nullptr);
            if (&block!=selected_return) {
                const auto& edge=*lengths.selected[id];
                forward(edge,false);
                pending.push_back(edge.target);
            }
            continue;
        }
        auto found=plan.loops.find(id);
        if (found==plan.loops.end()) {
            evaluate(block,nullptr);
            for (const auto& edge:block.exit.edges) publish(edge);
            continue;
        }
        const auto& loop=found->second;
        const auto& exit=block.exit.edges.back();
        if (!loop.trips) {publish(exit);continue;}
        // Identify unchanged inputs before evaluating a body, so a forwarded
        // constant suffix can be used alongside an evolving accumulator.
        std::unordered_map<Reg,Reg> origins;
        for (const auto& p:block.parameters) if (facts.contains(p.id)) origins.emplace(p.id,p.id);
        auto edge=&block.exit.edges.front();
        for (auto b:loop.body) {
            const auto& body=fn.blocks[b];
            for (std::size_t i=0;i<body.parameters.size();++i) {
                auto source=edge->arguments[i];
                auto it=origins.find(source);
                origins.emplace(body.parameters[i].id,it==origins.end()?source:it->second);
            }
            edge=&body.exit.edges.front();
        }
        for (std::size_t i=0;i<block.parameters.size();++i) {
            auto r=block.parameters[i].id;
            auto it=origins.find(edge->arguments[i]);
            if (facts.contains(r) && (it==origins.end() || it->second!=r)) facts.at(r).root=r;
        }
        std::vector<LoopSite> sites;
        edge=&block.exit.edges.front();
        for (auto b:loop.body) {
            forward(*edge,false);
            evaluate(fn.blocks[b],&sites);
            edge=&fn.blocks[b].exit.edges.front();
        }
        struct Growth {PayloadBounds seed,bytes;};
        std::unordered_map<Reg,Growth> steps;
        for (std::size_t i=0;i<block.parameters.size();++i) {
            auto r=block.parameters[i].id;
            auto it=facts.find(r);
            if (it==facts.end() || !it->second.root) continue;
            auto seed=it->second;
            auto back=facts.find(edge->arguments[i]);
            if (back==facts.end() || back->second.root!=r) {facts.erase(it);continue;}
            // The root occurs once, additively. Subtract the same endpoint
            // of the seed to isolate the per-iteration contribution.
            auto growth=[](PayloadBounds end,PayloadBounds start) {
                return PayloadBounds{end.lo-start.lo,end.hi-start.hi};
            };
            auto bytes=growth(back->second.bytes,seed.bytes),parts=growth(back->second.parts,seed.parts);
            steps.emplace(r,Growth{seed.bytes,bytes});
            if (!seed.bytes.add(bytes,loop.trips) || !seed.parts.add(parts,loop.trips)) facts.erase(it);
            else it->second={seed.bytes,seed.parts};
        }
        // A single concat must read the header value directly and feed
        // its result back to that same parameter. Keep operand order.
        if (reservations && loop.trips>1) {
            auto origin=[&](Reg r){return origins.contains(r)?origins.at(r):r;};
            std::unordered_map<Reg,Reg> carried;
            std::unordered_set<Reg> escapes,returned;
            for (std::size_t i=0;i<block.parameters.size();++i) {
                auto source=origin(edge->arguments[i]);
                carried.emplace(block.parameters[i].id,source);
                if (!returned.insert(source).second) escapes.insert(source);
            }
            // Avoid reserving space when a list, call or slice may retain
            // an intermediate version. The runtime still checks sharing.
            for (auto b:loop.body) for (const auto& inst:fn.blocks[b].instructions) {
                if ((inst.op==Op::Add && inst.result.type.is_blob()) || inst.op==Op::ByteLength ||
                    inst.op==Op::ScalarLength || inst.op==Op::Equal || inst.op==Op::NotEqual) continue;
                for (auto r:inst.operands) escapes.insert(origin(r));
            }
            for (auto b:loop.body) for (const auto& inst:fn.blocks[b].instructions) {
                auto id=inst.result.id;
                if (inst.op!=Op::Add || !inst.result.type.is_blob() || !facts.contains(id)) continue;
                auto root=facts.at(id).root;
                if (!root || !steps.contains(*root) || !facts.contains(*root) || carried.at(*root)!=id) continue;
                if (escapes.contains(*root) || escapes.contains(id) || returned.contains(*root)) continue;
                if (!steps.at(*root).bytes.exact() || !facts.at(*root).bytes.exact()) continue;
                auto step=steps.at(*root).bytes.lo,capacity=facts.at(*root).bytes.lo;
                bool prepend=origin(inst.operands[1])==*root;
                if (!prepend && origin(inst.operands[0])!=*root) continue;
                if (!step || capacity>SYNTREL_BLOB_RESERVE_BYTES || (limit && capacity>*limit)) continue;
                reservations->emplace(id,BlobReservation{facts.at(id).bytes.lo-step,capacity,prepend});
            }
        }
        // Sites are in MIR execution order. On a tie keep the earlier
        // instruction, even if its source span starts later in the file.
        auto earliest=loop.trips;
        std::optional<Reg> leading;
        auto certainty=BlobNotes::First::Possible;
        struct InternalHit {
            const LoopSite* site;
            std::uint64_t iteration;
            PayloadBounds step;
            std::optional<Accumulator> accumulator;
        };
        std::unordered_map<Reg,InternalHit> internal;
        for (const auto& site:sites) {
            const auto& [r,input,bytes,root,path]=site;
            PayloadBounds step;
            std::optional<Accumulator> accumulator;
            if (root) {
                auto growth=steps.find(*root);
                if (growth==steps.end()) continue;
                step=growth->second.bytes;
                if (limit) accumulator=Accumulator{growth->second.seed,input};
            }
            if (limit && notes) {
                auto hit=crossings(bytes,step,loop.trips,*limit);
                if (!path.empty() && hit.possible<loop.trips) {
                    auto it=internal.find(r);
                    if (it==internal.end() || hit.possible<it->second.iteration)
                        internal[r]={&site,hit.possible,step,accumulator};
                }
                if (hit.possible<earliest) {
                    earliest=hit.possible;
                    leading=r;
                    certainty=hit.possible==hit.certain?BlobNotes::First::Certain:BlobNotes::First::Possible;
                }
            }
            if (!path.empty()) continue;
            if (auto it=conversions.find(r);it!=conversions.end() && !it->second.exact()) continue;
            reports.emplace(r,blob_report(bytes,step,loop.trips,true,limit,accumulator));
            if (reservations && reservations->contains(r)) {
                auto capacity=reservations->at(r).capacity;
                if (suggest) {
                    // With a positive step and a bounded reservation, the sum
                    // of all outputs is at most capacity squared.
                    auto total=(bytes.lo+capacity)*loop.trips/2;
                    reports.at(r)+="\n    try --optimize-data: reuse the growing "+
                        std::string(reservations->at(r).prepend?"suffix":"prefix")+
                        " | if an exclusive reserve fits, copy "+std::to_string(capacity)+
                        " bytes, saving "+std::to_string(total-capacity)+" bytes";
                } else {
                    reports.at(r)+=" | with exclusive reserve: "+std::to_string(capacity)+" bytes copied";
                }
            }
        }
        for (const auto& [r,hit]:internal) {
            const auto& path=hit.site->path;
            auto& report=reports[r];
            auto warning="inside call: "+blob_report(hit.site->bytes,hit.step,loop.trips,true,limit,hit.accumulator);
            report=report.empty()?std::move(warning):warning+"\n    "+report;
            auto& related=notes->related[r];
            for (auto op=path.rbegin();op!=path.rend();++op)
                related.insert(related.begin(),{op==path.rbegin()?"value built here":"called here",(*op)->span});
        }
        if (leading) notes->first_in_loop.emplace(*leading,certainty);
        publish(exit);
    }
    active.pop_back();
    if (returned) {
        // Missing facts on any normal exit invalidate the entire summary.
        for (const auto& block:fn.blocks) if (block.exit.kind==ExitKind::Return) {
            if (selected_return && &block!=selected_return) continue;
            auto it=facts.find(*block.exit.value);
            if (it==facts.end() || (it->second.root && !selected_return)) {returned->reset();break;}
            if (!*returned) *returned=it->second;
            else (*returned)->include(it->second);
        }
        return {};
    }
    // A while loop may have no provable trip count. A conversion inside
    // it still has a per-execution bound, never a whole-loop estimate.
    for (const auto& [r,conversion]:conversions) {
        auto count=conversion.on_success();
        auto lo=count.lo,hi=count.hi;
        if (notes && limit && lo<=conversion.capacity && hi>*limit) {
            const auto& range=conversion.range;
            explain_length(*notes,r,range.path);
            if (lo>*limit) explain_bound(*notes,r,range.lower,true,range.path);
            else if (range.hi<=conversion.capacity) explain_bound(*notes,r,range.upper,false,range.path);
        }
        if (reports.contains(r)) continue;
        if (conversion.exact()) {
            reports.emplace(r,"per execution if reached: "+blob_report(lo,0,1,false,limit));
        } else if (lo>conversion.capacity) {
            auto length=std::string("E_INDEX if reached: prefix length ")+(lo==hi?"":"at least ");
            reports.emplace(r,length+std::to_string(lo)+" exceeds array length "+std::to_string(conversion.capacity));
        } else {
            std::string note="dynamic prefix: ";
            if (lo!=hi) note+=lo?std::to_string(lo)+" to ":"at most ";
            note+=std::to_string(hi)+(hi==1?" byte on success":" bytes on success");
            if (limit && lo>*limit)
                note+=" | exceeds --blob-bytes on success: needs at least "+std::to_string(lo)+
                      " bytes, limit "+std::to_string(*limit);
            else if (limit && hi>*limit)
                note+=" | may exceed --blob-bytes limit "+std::to_string(*limit);
            if (!count.parts.empty()) {
                note+=" | size ranges: ";
                for (auto [a,b]:count.parts) {
                    if (a!=lo) note+=" or ";
                    note+=std::to_string(a);
                    if (a!=b) note+=".."+std::to_string(b);
                }
                note+=" bytes";
            }
            if (count.step>1 && (count.parts.empty() ||
                std::any_of(count.parts.begin(),count.parts.end(),[](auto p){return p.first!=p.second;})))
                note+=" | step: "+std::to_string(count.step)+" bytes";
            reports.emplace(r,std::move(note));
        }
    }
    return reports;
}
}

BlobPlan blob_work_plan(const VerifiedModule& module,const Function& fn,const ListWorkPlan& plan,
                        std::optional<std::size_t> limit,BlobReservations* reservations,bool suggest,BlobNotes* notes) {
    BlobAnalysis analysis(module);
    analysis.notes=notes;
    return analysis.run(fn,plan,limit,reservations,suggest);
}

namespace {
// Work on a path that reaches a normal return. A lower bound may still
// disprove a proposed budget, but can never certify that it is sufficient.
struct PathWork {
    llvm::APInt bytes{192,0};
    std::optional<llvm::APInt> maximum{bytes};

    bool exact() const {return maximum && bytes==*maximum;}
    void add(const PathWork& other,std::uint64_t times=1) {
        if (!times) return;
        auto accumulate=[&](llvm::APInt& current,const llvm::APInt& increment) {
            bool mul=false,sum=false;
            auto amount=increment.umul_ov(llvm::APInt(current.getBitWidth(),times),mul);
            current=current.uadd_ov(amount,sum);
            return !mul && !sum;
        };
        if (!accumulate(bytes,other.bytes)) {
            bytes.setAllBits();
            maximum.reset();
        }
        if (maximum && (!other.maximum || !accumulate(*maximum,*other.maximum))) maximum.reset();
    }
    void merge(const PathWork& other) {
        if (other.bytes.ult(bytes)) bytes=other.bytes;
        if (!other.maximum) maximum.reset();
        else if (maximum && other.maximum->ugt(*maximum)) maximum=other.maximum;
    }
};

struct EntryWork {
    const VerifiedModule& module;
    std::optional<std::size_t> budget;
    ListPlans& plans;
    std::unordered_map<const Function*,PathWork> totals{};
    // Only needed for locating the first charge beyond a requested budget.
    std::unordered_map<const Instruction*,PathWork> charges{};
    // Bound the number of additional function plans kept for the entry.
    std::size_t remaining=128;

    PathWork analyze(const Function& fn,unsigned depth) {
        PathWork unknown;
        unknown.maximum.reset();
        if (auto it=totals.find(&fn);it!=totals.end()) return it->second;
        if (depth>8 || !remaining) return unknown;
        --remaining;
        totals.emplace(&fn,unknown); // recursive edges
        auto [it,fresh]=plans.try_emplace(&fn);
        if (fresh) it->second=list_work_plan(module,fn,budget);
        const auto& plan=it->second;
        std::unordered_map<Reg,const Type*> types;
        for (const auto& p:fn.parameters) types.emplace(p.id,&p.type);
        for (const auto& block:fn.blocks) {
            for (const auto& p:block.parameters) types.emplace(p.id,&p.type);
            for (const auto& inst:block.instructions) types.emplace(inst.result.id,&inst.result.type);
        }
        auto block_work=[&](BlockId id) {
            PathWork work;
            for (const auto& inst:fn.blocks[id].instructions) {
                const auto op=inst.op;
                PathWork cost;
                if (op==Op::Call) {
                    cost=analyze(module.function(inst.callee),depth+1);
                } else if (op==Op::List || (inst.result.type.is_list() && collection_update(inst))) {
                    auto price=plan.updates.find(inst.result.id);
                    if (price==plan.updates.end() || !price->second.minimum) cost=unknown;
                    else {
                        cost.bytes=llvm::APInt(192,*price->second.minimum);
                        if (price->second.maximum) cost.maximum=llvm::APInt(192,*price->second.maximum);
                        else cost.maximum.reset();
                    }
                } else if (op==Op::CallIndirect || op==Op::TaskGroup || op==Op::ProcessPipeline ||
                           inst.result.type.indirect_array() ||
                           ((op==Op::Slice || op==Op::TrySlice) && types.at(inst.operands[0])->is_collection()) ||
                           ((op==Op::Equal || op==Op::NotEqual) && types.at(inst.operands[0])->has_list_equality())) {
                    cost=unknown;
                } else continue;
                if (budget && (!cost.exact() || !cost.bytes.isZero())) charges.emplace(&inst,cost);
                work.add(cost);
            }
            return work;
        };

        // Contract counted ranges into one node before merging incoming
        // paths. Leave an unrecognized cycle unknown, never count it once.
        const auto size=fn.blocks.size();
        std::vector<std::size_t> incoming(size);
        std::vector<bool> body(size);
        for (const auto& [header,range]:plan.loops)
            for (auto id:range.body) body[id]=true;
        auto edges=[&](BlockId id,auto visit) {
            const auto& exit=fn.blocks[id].exit;
            if (plan.loops.contains(id)) visit(exit.edges[1].target);
            else for (const auto& edge:exit.edges) visit(edge.target);
        };
        std::deque<BlockId> pending;
        for (BlockId id=0;id<size;++id)
            if (!body[id]) edges(id,[&](BlockId target){++incoming[target];});
        for (BlockId id=0;id<size;++id)
            if (!body[id] && !incoming[id]) pending.push_back(id);
        std::vector<std::optional<PathWork>> paths(size);
        paths[0]=PathWork{};
        std::optional<PathWork> returned;
        auto merge=[](std::optional<PathWork>& path,const PathWork& next) {
            if (path) path->merge(next);
            else path=next;
        };
        while (!pending.empty()) {
            auto id=pending.front();
            pending.pop_front();
            auto& path=paths[id];
            if (path) {
                if (auto loop=plan.loops.find(id);loop!=plan.loops.end()) {
                    auto trips=loop->second.trips;
                    path->add(block_work(id),trips+1);
                    if (trips) for (auto b:loop->second.body) path->add(block_work(b),trips);
                } else path->add(block_work(id));
                if (fn.blocks[id].exit.kind==ExitKind::Return) merge(returned,*path);
            }
            edges(id,[&](BlockId target) {
                if (path) merge(paths[target],*path);
                if (!--incoming[target]) pending.push_back(target);
            });
        }
        for (auto count:incoming) if (count) return unknown;
        totals.at(&fn)=returned.value_or(unknown);
        return totals.at(&fn);
    }

    // Replay only the deterministic prefix. Calls are charged once at
    // their caller unless the crossing lies inside that call.
    void locate(const Function& fn,std::uint64_t left,std::vector<RelatedSpan>& notes,
                unsigned depth=0,std::uint64_t iteration=0) const {
        if (depth>8 || !plans.contains(&fn)) return;
        const auto& loops=plans.at(&fn).loops;
        auto consume=[&](BlockId b) {
            for (const auto& inst:fn.blocks[b].instructions) {
                auto it=charges.find(&inst);
                if (it==charges.end()) continue;
                const auto& cost=it->second;
                if (cost.bytes.ugt(left) && inst.op==Op::Call) {
                    locate(module.function(inst.callee),left,notes,depth+1,iteration);
                    if (!notes.empty()) notes.push_back({"budget caller",inst.span});
                    return false;
                }
                if (!cost.exact()) return false;
                if (cost.bytes.ugt(left)) {
                    if (inst.span.file.empty() || inst.span.file.front()=='<') return false;
                    auto label="first over budget: needs "+std::to_string(cost.bytes.getZExtValue())+
                        " logical bytes, "+std::to_string(left)+" remaining";
                    if (iteration) label+=", iteration "+std::to_string(iteration);
                    notes.push_back({std::move(label),inst.span});
                    return false;
                }
                left-=cost.bytes.getZExtValue();
            }
            return true;
        };
        BlockId id=0;
        for (std::size_t visited=0;visited<fn.blocks.size();++visited) {
            const auto& exit=fn.blocks[id].exit;
            if (auto loop=loops.find(id);loop!=loops.end()) {
                const auto& range=loop->second;
                PathWork pass;
                auto count=[&](BlockId b) {
                    for (const auto& inst:fn.blocks[b].instructions)
                        if (auto it=charges.find(&inst);it!=charges.end()) pass.add(it->second);
                };
                count(id);
                for (auto b:range.body) count(b);
                // Skip whole iterations arithmetically, never unroll a range.
                if (range.trips && !pass.exact()) return;
                if (range.trips && !pass.bytes.isZero()) {
                    auto skip=pass.bytes.ugt(left)?0:std::min(range.trips,left/pass.bytes.getZExtValue());
                    if (skip) left-=skip*pass.bytes.getZExtValue();
                    if (skip<range.trips) {
                        iteration=skip+1;
                        if (!consume(id)) return;
                        for (auto b:range.body) if (!consume(b)) return;
                        return;
                    }
                }
                if (!consume(id)) return; // final guard
                id=exit.edges[1].target;
            } else {
                if (!consume(id) || exit.kind!=ExitKind::Jump) return;
                id=exit.edges.front().target;
            }
        }
    }
};
}

namespace {
// Track logical owners in the verified entry block. An absent fact ends the
// projection. In particular a call can temporarily exceed its result size.
using LiveBytes=std::array<std::size_t,3>; // Same priority as Budget::ensure.
struct LiveFact {
    LiveBytes bytes{};
    std::shared_ptr<const Value> scalar{}; // Bounded integer or Bool.
    std::shared_ptr<const std::vector<LiveFact>> fields{};
    const Function* target=nullptr; // Callable identity travels with the captured fields.
    std::optional<unsigned> tag{};
    std::optional<LiveBytes> uniform{};
    std::size_t items=SIZE_MAX; // Immutable sequence version in the analysis arena.
    std::optional<std::size_t> count{},length{}; // List elements or raw blob bytes.
};
bool add_live(LiveBytes& a,const LiveBytes& b) {
    for (unsigned i=0;i<3;++i) {
        if (b[i]>=SIZE_MAX-a[i]) return false;
        a[i]+=b[i];
    }
    return true;
}
using LiveFacts=std::unordered_map<Reg,LiveFact>;
using LiveFunctions=std::unordered_map<std::string_view,const Function*>;
// A suspended caller still owns loans. Value parameters acquire a copy,
// transfers retain their charge, and a return replaces the entire frame.
struct LiveCalls {
    // A literal is one indexed run. Append links a new run to its predecessor
    // without cloning the prefix or building a recursive ownership chain.
    struct Run {
        std::size_t first,previous;
        std::vector<LiveFact> values;
    };
    std::deque<Run> runs;
    LiveFunctions functions;
    std::unordered_map<const Function*,Conversions> conversions;
    std::vector<const Span*> sites;
    std::size_t work=65536;
};

std::optional<LiveFact> live_result(const Instruction& inst,const LiveFacts& facts,
                                    const Conversions& conversions,LiveCalls& calls) {
    const auto& type=inst.result.type;
    const auto& args=inst.operands;
    auto input=[&](std::size_t i)->const LiveFact& {return facts.at(args[i]);};
    LiveFact value;
    if (inst.op==Op::Constant) {
        auto r=inst.literal->resources();
        value.bytes={r.bigint,r.blob,r.list};
        if ((type.is_integer() || type==Type::boolean()) && inst.literal->bits.getBitWidth()<=256)
            value.scalar=std::make_shared<Value>(*inst.literal);
        if (type.is_blob()) value.length=inst.literal->data.size();
        if (type.is_list()) value.count=inst.literal->items().size();
        return value;
    }
    if (inst.op==Op::FunctionWiden) return input(0);
    if (inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) {
        auto found=calls.functions.find(inst.callee);
        if (found==calls.functions.end()) return {};
        value.target=found->second;
        if (inst.op==Op::FunctionRef) return value;
        // A closure owns a shared box containing one tuple of captures.
        value.bytes[2]=list_base_charge(value.target->capture_type(),1);
    }
    if (inst.op==Op::Product || inst.op==Op::Tuple || inst.op==Op::MakeVariant ||
        inst.op==Op::ClosureCreate) {
        auto fields=std::make_shared<std::vector<LiveFact>>();
        for (auto r:args) {
            if (!add_live(value.bytes,facts.at(r).bytes)) return {};
            fields->push_back(facts.at(r));
        }
        value.fields=std::move(fields);
        if (inst.op==Op::MakeVariant) value.tag=inst.index;
        return value;
    }
    if (inst.op==Op::Project || inst.op==Op::VariantProject) {
        const auto& base=input(0);
        if (!base.fields || *inst.index>=base.fields->size() ||
            (inst.op==Op::VariantProject && base.tag!=inst.variant)) return {};
        return base.fields->at(*inst.index);
    }
    if (inst.op==Op::IsVariant && input(0).tag) {
        value.scalar=std::make_shared<Value>(Value::boolean(input(0).tag==inst.index));
        return value;
    }
    bool append=inst.op==Op::ListAppend || inst.op==Op::ListAppendCow;
    if (!inst.transferred.empty() && !(append && inst.transferred.size()==1 && !inst.transferred.front()))
        return {};
    if (type.is_array() && type.sequence_element()==Type::natural(8) &&
        (inst.op==Op::ArrayFill || inst.op==Op::Array || inst.op==Op::BytesToArray || inst.op==Op::ReplaceIndex)) {
        if (inst.op==Op::BytesToArray && input(0).length!=type.extent) return {};
        value.count=type.extent;
        value.uniform=LiveBytes{};
        if (type.indirect_array()) value.bytes[2]=list_base_charge(type.sequence_element(),type.extent);
        return value;
    }
    if (auto it=conversions.find(inst.result.id);it!=conversions.end()) {
        if (!it->second.exact() || it->second.range.lo>=SIZE_MAX) return {};
        value.length=it->second.range.lo;
        value.bytes[1]=std::max<std::size_t>(1,*value.length);
        return value;
    }
    const auto op=inst.op;
    if ((type.is_integer() || type==Type::boolean()) &&
        (op==Op::Add || op==Op::Sub || op==Op::Mul || op==Op::Neg || op==Op::FloorDiv ||
         op==Op::Mod || op==Op::BitAnd || op==Op::RangeAdvance || op==Op::Not ||
         op==Op::Equal || op==Op::NotEqual || is_ordering(op))) {
        // Use the same checked arithmetic and clamped range step as execution.
        // Unknown fixed-width results cost no logical bytes. Int needs its width.
        std::vector<const Value*> operands;
        for (auto r:args) {
            if (!facts.at(r).scalar) {
                if (type.is_big_integer()) return {};
                return value;
            }
            operands.push_back(facts.at(r).scalar.get());
        }
        if (inst.literal) {
            if (!inst.literal->type.is_integer() || inst.literal->bits.getBitWidth()>256) return {};
            operands.push_back(&*inst.literal);
        }
        try {
            auto out=numeric::evaluate(op,type,operands,inst.span,256);
            value.bytes[0]=out.resources().bigint;
            value.scalar=std::make_shared<Value>(std::move(out));
            return value;
        } catch (const Diagnostic&) {
            return {};
        }
    }
    if ((op==Op::List || op==Op::Array) && inst.index) return {}; // mixed runs
    if (op==Op::List || op==Op::Array || append) {
        auto first=append?1u:0u;
        if (append) {
            if (!input(0).count || *input(0).count==SIZE_MAX) return {};
            value=input(0);
            value.bytes[2]-=list_base_charge(type.sequence_element(),*value.count);
        } else value.count=0;
        const auto n=args.size()-first;
        LiveCalls::Run* run=nullptr;
        if (n && n<=calls.work) {
            calls.work-=n;
            run=&calls.runs.emplace_back(LiveCalls::Run{*value.count,value.items,{}});
            run->values.reserve(n);
            value.items=calls.runs.size()-1;
        }
        for (std::size_t j=first;j<args.size();++j) {
            if (run) run->values.push_back(input(j));
            auto bytes=input(j).bytes;
            if (!*value.count) value.uniform=bytes;
            else if (value.uniform!=bytes) value.uniform.reset();
            if (!add_live(value.bytes,bytes)) return {};
            ++*value.count;
        }
        if ((type.is_list() || type.indirect_array()) &&
            !add_live(value.bytes,{0,0,list_base_charge(type.sequence_element(),*value.count)})) return {};
        return value;
    }
    if ((op==Op::Index || op==Op::GetIndex) && input(0).count) {
        const auto& sequence=input(0);
        const auto& key=input(1).scalar;
        if (!key) {
            // Equal payloads do not imply identical callees or captures.
            if (op==Op::GetIndex || !sequence.uniform || !*sequence.count) return {};
            value.bytes=*sequence.uniform;
            return value;
        }
        auto index=key->bits.getLimitedValue();
        if ((key->type.is_signed() && key->bits.isNegative()) || index>=*sequence.count) {
            if (op==Op::Index) return {};
            value.tag=0;
            return value;
        }
        const LiveFact* item=nullptr;
        for (auto id=sequence.items;id!=SIZE_MAX && calls.work;) {
            --calls.work;
            const auto& run=calls.runs[id];
            if (index>=run.first) {
                if (index-run.first<run.values.size()) item=&run.values[index-run.first];
                break;
            }
            id=run.previous;
        }
        LiveFact element;
        if (item) element=*item;
        else if (sequence.uniform) element.bytes=*sequence.uniform;
        else return {};
        if (op==Op::Index) return element;
        value.tag=1;
        value.bytes=element.bytes;
        value.fields=std::make_shared<std::vector<LiveFact>>(1,std::move(element));
        return value;
    }
    if ((inst.op==Op::Add && type.is_blob()) || inst.op==Op::TextJoin) {
        std::size_t size=0;
        for (auto r:args) {
            auto n=facts.at(r).length;
            if (!n || *n>=SIZE_MAX-size) return {};
            size+=*n;
        }
        value.length=size;
        value.bytes[1]=std::max<std::size_t>(1,size);
        return value;
    }
    if (op==Op::ByteLength || op==Op::ListLength || op==Op::ArrayLength) {
        auto n=op==Op::ByteLength?input(0).length:input(0).count;
        if (n) value.scalar=std::make_shared<Value>(Value::integer(type,llvm::APInt(64,*n)));
        return value;
    }
    switch (inst.op) {
    case Op::Assert:case Op::Require:case Op::Ensure:
    case Op::ScalarLength:case Op::CheckIndex:
        return value;
    default:return {};
    }
}

// Only count the first later read within this block. Do not attribute
// retention to the operation's own inputs or to newly defined values.
void live_retained(std::vector<RelatedSpan>& notes,const Block& block,const LiveFacts& facts,
                   std::size_t pc,unsigned domain,const char* name) {
    const auto& code=block.instructions;
    std::unordered_set<Reg> skip(code[pc].operands.begin(),code[pc].operands.end());
    for (auto j=pc;j<code.size();++j) skip.insert(code[j].result.id);
    const Span* next=nullptr;
    std::size_t largest=0;
    for (auto j=pc+1;j<code.size();++j) {
        for (auto r:code[j].operands) {
            if (!skip.insert(r).second) continue;
            auto it=facts.find(r);
            if (it==facts.end() || it->second.bytes[domain]<=largest) continue;
            const auto& at=code[j].span;
            if (at.file.empty() || at.file.front()=='<' || at==code[pc].span) continue;
            largest=it->second.bytes[domain];
            next=&at;
        }
    }
    if (next) notes.push_back({std::string(name)+" still live ("+
        std::to_string(largest)+" logical bytes), next read",*next});
}

void live_drop(LiveBytes& used,const LiveBytes& bytes) {
    for (unsigned k=0;k<3;++k) used[k]-=bytes[k];
}

template<class Charge>
std::optional<LiveFact> live_call(LiveCalls& calls,const Instruction& call,const LiveFacts& caller,
                                  LiveBytes suspended,Charge& charge) {
    if (calls.sites.size()>32) return {};
    const auto offset=call_argument_offset(call.op);
    const LiveFact* callback=offset?&caller.at(call.operands.front()):nullptr;
    const Function* target=nullptr;
    if (callback) target=callback->target;
    else if (auto it=calls.functions.find(call.callee);it!=calls.functions.end()) target=it->second;
    if (!target || target->blocks.empty()) return {};
    const auto& fn=*target;
    const auto visible=call.operands.size()-offset;
    if (visible!=fn.visible_parameter_count() || (fn.capture_count &&
        (!callback || !callback->fields || callback->fields->size()!=fn.capture_count))) return {};
    auto& work=calls.work;
    if (fn.parameters.size()>work) return {};
    work-=fn.parameters.size();
    auto [cache,fresh]=calls.conversions.try_emplace(&fn);
    if (fresh) cache->second=conversion_sizes(fn);
    const auto& conversions=cache->second;
    LiveFacts params,facts;
    std::unordered_set<Reg> loans;
    LiveBytes permanent=suspended,copied{},before=suspended;
    std::vector<bool> transfers(fn.parameters.size());
    for (auto pos:call.transferred) transfers[pos-offset]=true;
    for (std::size_t i=0;i<fn.parameters.size();++i) {
        auto r=fn.parameters[i].id;
        // The callback register is not an argument. Hidden parameters
        // borrow the environment, already charged in the suspended caller.
        const auto& input=i<visible?caller.at(call.operands[i+offset]):callback->fields->at(i-visible);
        facts.emplace(r,input);
        if (!fn.entry_local(i)) params.emplace(r,input);
        if (fn.borrowed(i)) {loans.insert(r);continue;}
        if (!add_live(transfers[i]?before:copied,input.bytes)) return {};
        if (!fn.entry_local(i) && !add_live(permanent,input.bytes)) return {};
    }
    LiveBytes used=before;
    if (!charge(before,copied,call.span) || !add_live(used,copied)) return {};
    auto detach=[&](Reg r) {
        if (params.erase(r) && !loans.contains(r)) live_drop(permanent,facts.at(r).bytes);
    };
    auto drop=[&](Reg r) {
        detach(r);
        if (!loans.contains(r)) live_drop(used,facts.at(r).bytes);
    };
    BlockId id=0;
    for (;;) {
        const auto& block=fn.blocks[id];
        if (block.instructions.size()>=work) return {};
        work-=block.instructions.size()+1;
        std::size_t release=0,pc=0;
        for (const auto& inst:block.instructions) {
            while (release<block.releases.size() && block.releases[release].first==pc)
                drop(block.releases[release++].second);
            const bool replace=inst.op==Op::Project || inst.op==Op::VariantProject || is_call(inst.op);
            LiveBytes moved{};
            for (auto pos:inst.transferred) {
                auto r=inst.operands[pos];
                if (replace) drop(r);
                else {
                    detach(r);
                    if (!add_live(moved,facts.at(r).bytes)) return {};
                }
            }
            std::optional<LiveFact> out;
            if (is_call(inst.op)) {
                calls.sites.push_back(&inst.span);
                out=live_call(calls,inst,facts,used,charge);
                calls.sites.pop_back();
            } else out=live_result(inst,facts,conversions,calls);
            if (!out) return {};
            auto request=out->bytes;
            live_drop(request,moved);
            if ((!is_call(inst.op) && !charge(used,request,inst.span)) || !add_live(used,request)) return {};
            facts.emplace(inst.result.id,std::move(*out));
            ++pc;
        }
        const auto& exit=block.exit;
        if (exit.kind==ExitKind::Return) {
            const auto& result=facts.at(*exit.value);
            if (!charge(suspended,result.bytes,exit.span)) return {};
            return result;
        }
        if (exit.edges.empty()) return {};
        unsigned index=0;
        if (exit.kind==ExitKind::Branch) {
            const auto& cond=facts.at(*exit.value).scalar;
            if (!cond) return {};
            index=cond->bits.isZero();
        }
        const auto& edge=exit.edges[index];
        if (params.size()>work || edge.arguments.size()>work-params.size()) return {};
        work-=params.size()+edge.arguments.size();
        id=edge.target;
        LiveBytes acquired{};
        auto next=params;
        for (std::size_t j=0;j<edge.arguments.size();++j) {
            const auto& input=facts.at(edge.arguments[j]);
            if (!add_live(acquired,input.bytes)) return {};
            next.emplace(fn.blocks[id].parameters[j].id,input);
        }
        used=permanent;
        if (!charge(used,acquired,exit.span) || !add_live(used,acquired)) return {};
        facts=std::move(next);
    }
}

struct LivePath {
    BlockId id{};
    LiveFacts facts;
    LiveBytes incoming{};
    std::vector<BlockId> ancestors;
    std::vector<std::pair<BlockId,bool>> choices;
};

void live_choices(std::vector<RelatedSpan>& notes,const Function& fn,const LivePath& path) {
    auto prior=std::ranges::count(path.ancestors,path.id);
    if (prior) notes.push_back({"block visit "+std::to_string(prior+1),fn.blocks[path.id].exit.span});
    for (auto [id,taken]:path.choices)
        notes.push_back({taken?"possible path through true branch":"possible path through false branch",
                         fn.blocks[id].exit.span});
}

EntryEstimate live_paths(const Module& module,const Function& fn,const ExecutionLimits& limits) {
    LiveCalls calls;
    for (const auto& f:module.functions) calls.functions.emplace(f.name,&f);
    const auto conversions=conversion_sizes(fn);
    LiveBytes peak{},caps{limits.bigint_live_bytes,limits.blob_live_bytes,limits.list_live_bytes};
    std::array<std::vector<RelatedSpan>,3> witnesses;
    constexpr const char* names[]={"Int","Text/Bytes","List"};
    constexpr const char* options[]={"--bigint-live-bytes","--blob-live-bytes","--list-live-bytes"};
    EntryEstimate result;
    std::vector<LivePath> pending(1);
    // Keep distinct payloads through joins. Bound additional work even for
    // chains of diamonds, and never extrapolate from a single loop iteration.
    std::size_t visits=512;
    auto& work=calls.work;
    bool split=false;
    const Span* stop=nullptr;
    auto incomplete=[&](const Span& site){if (!stop) stop=&site;};
    while (!pending.empty()) {
        auto path=std::move(pending.back());
        pending.pop_back();
        const auto& block=fn.blocks[path.id];
        const auto& code=block.instructions;
        auto& facts=path.facts;
        LiveBytes used{};
        std::array<std::optional<std::size_t>,3> peaks{};
        std::array<std::vector<RelatedSpan>,3> traces;
        auto trace=[&](std::vector<RelatedSpan>& notes,const Span& at) {
            const Span* previous=&at;
            for (auto it=calls.sites.rbegin();it!=calls.sites.rend();++it) {
                if ((*it)->file.starts_with("<") || **it==*previous) continue;
                notes.push_back({"live data call site",**it});
                previous=*it;
            }
        };
        auto charge=[&](const LiveBytes& request,const Span& at,std::size_t pc) {
            auto post=used;
            if (!add_live(post,request)) {incomplete(at);return false;}
            for (unsigned k=0;k<3;++k) {
                if (post[k]>caps[k]) {
                    result.notes.push_back({std::string("exceeds ")+options[k]+" if reached: needs "+
                        std::to_string(request[k])+" logical bytes, "+std::to_string(used[k])+
                        " charged, "+std::to_string(caps[k]-used[k])+" remaining, limit "+
                        std::to_string(caps[k])+(pc==code.size()?" (interpreter block transfer)":""),at});
                    trace(result.notes,at);
                    live_choices(result.notes,fn,path);
                    if (pc<code.size()) live_retained(result.notes,block,facts,pc,k,names[k]);
                    return false;
                }
                if (post[k]>peak[k]) {
                    peak[k]=post[k];
                    peaks[k]=pc;
                    traces[k]={{std::string(names[k])+" peak",at}};
                    trace(traces[k],at);
                }
            }
            used=post;
            return true;
        };
        // At entry into a successor, all predecessor locals have departed.
        // Acquire every argument at once, counting duplicates separately.
        if (!path.ancestors.empty()) {
            if (!charge(path.incoming,fn.blocks[path.ancestors.back()].exit.span,code.size())) {
                if (!result.notes.empty()) return result;
                continue;
            }
        }
        std::size_t pc=0,release=0;
        for (;pc<code.size();++pc) {
            while (release<block.releases.size() && block.releases[release].first==pc) {
                auto r=block.releases[release++].second;
                const auto& bytes=facts.at(r).bytes;
                for (unsigned k=0;k<3;++k) used[k]-=bytes[k];
            }
            const auto& inst=code[pc];
            std::optional<LiveFact> out;
            LiveBytes moved{};
            for (auto pos:inst.transferred) add_live(moved,facts.at(inst.operands[pos]).bytes);
            if (is_call(inst.op)) {
                auto suspended=used;
                live_drop(suspended,moved);
                auto nested=[&](const LiveBytes& current,const LiveBytes& request,const Span& at) {
                    used=current;
                    return charge(request,at.file.starts_with("<")?inst.span:at,pc);
                };
                calls.sites.push_back(&inst.span);
                out=live_call(calls,inst,facts,suspended,nested);
                calls.sites.pop_back();
                if (!result.notes.empty()) return result;
                used=suspended;
            } else out=live_result(inst,facts,conversions,calls);
            if (!out) {incomplete(inst.span);break;}
            auto request=out->bytes;
            if (is_call(inst.op)) {
                // live_call already checked the return against the suspended caller.
                if (!add_live(used,request)) {incomplete(inst.span);break;}
                facts.emplace(inst.result.id,std::move(*out));
                continue;
            }
            if (inst.op==Op::Project || inst.op==Op::VariantProject) {
                // A moved projection drops the unselected fields.
                live_drop(used,moved);
            } else live_drop(request,moved);
            if (!charge(request,inst.span,pc)) {
                if (!result.notes.empty()) return result;
                break;
            }
            facts.emplace(inst.result.id,std::move(*out));
        }
        for (unsigned k=0;k<3;++k) if (peaks[k]) {
            auto pos=*peaks[k];
            auto& notes=witnesses[k];
            notes=std::move(traces[k]);
            live_choices(notes,fn,path);
            if (pos<code.size()) live_retained(notes,block,facts,pos,k,names[k]);
        }
        const auto& exit=block.exit;
        if (pc!=code.size() || exit.kind==ExitKind::Return) continue;
        if (exit.edges.empty()) {incomplete(exit.span);continue;}
        path.ancestors.push_back(path.id);
        const bool branch=exit.kind==ExitKind::Branch;
        const auto* condition=branch?facts.at(*exit.value).scalar.get():nullptr;
        for (auto i=exit.edges.size();i--;) {
            if (condition && (!condition->bits.isZero())!=(i==0)) continue;
            const auto& edge=exit.edges[i];
            const auto& target=fn.blocks[edge.target];
            // Repeated unknown conditions would multiply speculative paths.
            if ((branch && !condition && std::ranges::count(path.ancestors,path.id)>1) ||
                !visits || path.ancestors.size()>128
                || edge.arguments.size()>work || target.instructions.size()>work-edge.arguments.size()) {
                incomplete(exit.span);
                continue;
            }
            --visits;
            work-=edge.arguments.size()+target.instructions.size();
            LivePath next;
            next.id=edge.target;
            next.ancestors=path.ancestors;
            next.choices=path.choices;
            if (branch && !condition) {
                split=true;
                next.choices.emplace_back(path.id,i==0);
            }
            for (std::size_t j=0;j<edge.arguments.size();++j) {
                auto value=facts.at(edge.arguments[j]);
                if (!add_live(next.incoming,value.bytes)) {incomplete(exit.span);break;}
                if (branch && edge.arguments[j]==*exit.value) value.scalar=std::make_shared<Value>(Value::boolean(i==0));
                next.facts.emplace(target.parameters[j].id,std::move(value));
            }
            if (next.facts.size()==edge.arguments.size()) pending.push_back(std::move(next));
        }
    }
    if (stop) {
        if (caps==LiveBytes{SIZE_MAX,SIZE_MAX,SIZE_MAX}) return {};
        result.notes.push_back({"live estimate stops here",*stop});
    }
    if (peak==LiveBytes{}) return result;
    result.text=stop?"  entry prefix peak live if reached: ":split?"  entry peak live upper bounds if completed: ":
                "  entry peak live if completed: ";
    result.text+="List "+std::to_string(peak[2])+", Text/Bytes "+std::to_string(peak[1])+
                 ", Int "+std::to_string(peak[0])+" logical bytes";
    // Several budgets may peak at the same operation. Share a trace only
    // when the call sites, branch choices and retained-value notes also agree.
    for (unsigned k=0;k<3;++k) {
        auto& notes=witnesses[k];
        if (notes.empty()) continue;
        std::string domains=names[k];
        for (unsigned j=k+1;j<3;++j) {
            auto& other=witnesses[j];
            if (other.size()!=notes.size() || other.front().span!=notes.front().span) continue;
            if (std::equal(notes.begin()+1,notes.end(),other.begin()+1,[](const auto& x,const auto& y) {
                    return x.span==y.span && x.label==y.label;
                })) {
                domains+=std::string(", ")+names[j];
                other.clear();
            }
        }
        notes.front().label=domains+" peak";
        result.notes.insert(result.notes.end(),notes.begin(),notes.end());
    }
    return result;
}

}

EntryEstimate entry_live(const VerifiedModule& module,const ExecutionLimits& limits) {
    for (const auto& fn:module.get().functions)
        if ((fn.entry_attribute || fn.implicit_script) && !fn.imported_entry &&
            fn.parameters.empty() && !fn.blocks.empty() && fn.blocks.front().parameters.empty())
            return live_paths(module.get(),fn,limits);
    return {};
}

EntryEstimate entry_list_work(const VerifiedModule& module,std::optional<std::size_t> budget,ListPlans& plans) {
    for (const auto& fn:module.get().functions) {
        if ((!fn.entry_attribute && !fn.implicit_script) || fn.imported_entry) continue;
        EntryWork analysis{module,budget,plans};
        auto work=analysis.analyze(fn,0);
        if (work.bytes.isZero() && (!work.maximum || work.maximum->isZero())) return {};
        auto decimal=[](const llvm::APInt& bytes) {
            llvm::SmallString<64> digits;
            bytes.toStringUnsigned(digits);
            return digits.str().str();
        };
        EntryEstimate estimate{"  entry list work: ",{}};
        auto& text=estimate.text;
        if (!work.maximum) text+="at least ";
        text+=decimal(work.bytes);
        if (work.maximum && !work.exact()) text+=" to "+decimal(*work.maximum);
        text+=" logical bytes";
        if (budget && work.bytes.ugt(*budget)) {
            text+=" | exceeds --list-work-bytes "+std::to_string(*budget);
            analysis.locate(fn,*budget,estimate.notes);
        } else if (budget && work.maximum && work.maximum->ugt(*budget)) {
            text+=" | may exceed --list-work-bytes "+std::to_string(*budget);
        }
        return estimate;
    }
    return {};
}

namespace {
// Values carried around a loop can have several predecessors. Convert a
// group only if every path into it starts at the same old list and none of
// the block parameters observes anything except its length.
struct ForwardedLengths {
    std::unordered_map<Reg,std::vector<Reg>> next,inputs;
    std::unordered_map<Reg,std::vector<const Instruction*>> reads;
    std::unordered_set<Reg> observed,consumed,scalar;
    std::unordered_map<Reg,Reg> aliases;
    std::unordered_map<Reg,Instruction> snapshots;
    std::size_t fuel=1000000;

    explicit ForwardedLengths(const Function& fn) {
        for (const auto& block:fn.blocks) {
            for (const auto& inst:block.instructions) {
                if (inst.op==Op::ListLength) reads[inst.operands.front()].push_back(&inst);
                else observed.insert(inst.operands.begin(),inst.operands.end());
                for (auto i:inst.transferred) consumed.insert(inst.operands[i]);
            }
            if (block.exit.value) observed.insert(*block.exit.value);
            for (const auto& edge:block.exit.edges) {
                const auto& params=fn.blocks[edge.target].parameters;
                for (std::size_t i=0;i<params.size();++i) if (params[i].type.is_list()) {
                    next[edge.arguments[i]].push_back(params[i].id);
                    inputs[params[i].id].push_back(edge.arguments[i]);
                }
            }
        }
    }

    bool capture(Reg source) {
        if (!next.contains(source)) return false;
        std::unordered_set<Reg> group;
        std::vector<Reg> pending{source};
        std::vector<const Instruction*> lengths;
        while (!pending.empty()) {
            auto r=pending.back();
            pending.pop_back();
            if (r!=source && reads.contains(r)) {
                if (reads.at(r).size()>fuel) return false;
                fuel-=reads.at(r).size();
                for (auto read:reads.at(r)) {
                    // A take consumes a distinct result, never the loop's shared scalar.
                    if (consumed.contains(read->result.id)) return false;
                    lengths.push_back(read);
                }
            }
            if (!next.contains(r)) continue;
            for (auto target:next.at(r)) {
                if (!fuel || target==source || observed.contains(target) || scalar.contains(target)) return false;
                --fuel;
                if (group.insert(target).second) pending.push_back(target);
            }
        }
        if (lengths.empty()) return false;
        for (auto r:group) for (auto input:inputs.at(r)) {
            if (!fuel || (input!=source && !group.contains(input))) return false;
            --fuel;
        }
        scalar.insert(group.begin(),group.end());
        auto& snapshot=snapshots.emplace(source,*lengths.front()).first->second;
        snapshot.operands.front()=source;
        // A shared definition must never blame a different branch for an index.
        if (lengths.size()>1) snapshot.span.file="<list-length>";
        for (auto read:lengths) aliases.emplace(read->result.id,read->operands.front());
        return true;
    }

    void apply(Function& fn) const {
        auto replace=[&](Reg& r) {
            if (auto it=aliases.find(r);it!=aliases.end()) r=it->second;
        };
        for (auto& block:fn.blocks) {
            for (auto& param:block.parameters)
                if (scalar.contains(param.id)) param.type=Type::natural(64);
            std::erase_if(block.instructions,[&](const auto& inst) {
                // Keep the new snapshot, which reuses one original result id.
                return inst.op==Op::ListLength && scalar.contains(inst.operands.front());
            });
            for (auto& inst:block.instructions) for (auto& r:inst.operands) replace(r);
            if (block.exit.value) replace(*block.exit.value);
            for (auto& edge:block.exit.edges) for (auto& r:edge.arguments) {
                if (auto it=snapshots.find(r);it!=snapshots.end()) r=it->second.result.id;
                else replace(r);
            }
        }
    }
};
}

// Hoist pure length reads, not their consumers. The estimate can select a
// profitable site but never authorizes a transfer: independently check the
// last use and verify the rewritten module before any backend sees it.
std::optional<VerifiedModule> optimized_list_lengths(const VerifiedModule& module) {
    std::optional<Module> rewritten;
    for (std::size_t f=0;f<module.get().functions.size();++f) {
        const auto& fn=module.get().functions[f];
        std::optional<ForwardedLengths> forwarded;
        std::optional<ListWorkPlan> prices;
        std::optional<std::unordered_set<Reg>> exclusive;
        for (std::size_t b=0;b<fn.blocks.size();++b) {
            const auto& block=fn.blocks[b];
            const auto& code=block.instructions;
            if (std::none_of(code.begin(),code.end(),[](const auto& inst){return collection_update(inst);}))
                continue;
            std::unordered_set<Reg> live;
            if (block.exit.value) live.insert(*block.exit.value);
            std::unordered_set<Reg> outgoing;
            for (const auto& edge:block.exit.edges) outgoing.insert(edge.arguments.begin(),edge.arguments.end());
            std::unordered_map<Reg,std::vector<std::size_t>> lengths;
            std::unordered_map<std::size_t,std::vector<std::size_t>> moves;
            for (std::size_t i=code.size();i--;) {
                const auto& inst=code[i];
                if (inst.op==Op::ListLength) {
                    lengths[inst.operands.front()].push_back(i);
                    continue;
                }
                if (inst.result.type.is_list() && collection_update(inst) && inst.transferred.empty()) {
                    auto source=inst.operands.front();
                    if (!live.contains(source) && (lengths.contains(source) || outgoing.contains(source)) &&
                        std::count(inst.operands.begin(),inst.operands.end(),source)==1) {
                        bool eligible=false;
                        if (inst.op==Op::ListAppend) {
                            // Even an empty input saves the outer list header.
                            if (!exclusive) exclusive=exclusive_lists(fn);
                            eligible=exclusive->contains(source);
                        } else {
                            if (!prices) prices=list_work_plan(module,fn,{});
                            auto cost=prices->updates.find(inst.result.id);
                            eligible=cost!=prices->updates.end() && cost->second.after_length_snapshot.has_value();
                        }
                        if (eligible && outgoing.contains(source)) {
                            // Function arguments can also be used directly in another block.
                            if (!forwarded) forwarded.emplace(fn);
                            eligible=std::none_of(fn.parameters.begin(),fn.parameters.end(),
                                [&](const auto& p){return p.id==source;}) && forwarded->capture(source);
                        }
                        if (eligible) moves.emplace(i,std::move(lengths[source]));
                    }
                }
                live.insert(inst.operands.begin(),inst.operands.end());
            }
            if (moves.empty()) continue;
            if (!rewritten) rewritten=module.get();
            auto& out=rewritten->functions[f].blocks[b].instructions;
            out.clear();
            std::vector<bool> moved(code.size());
            for (std::size_t i=0;i<code.size();++i) {
                if (moved[i]) continue;
                auto move=moves.find(i);
                if (move!=moves.end()) {
                    auto source=code[i].operands.front();
                    if (forwarded && forwarded->snapshots.contains(source))
                        out.push_back(forwarded->snapshots.at(source));
                    for (auto j=move->second.rbegin();j!=move->second.rend();++j) {
                        out.push_back(code[*j]);
                        moved[*j]=true;
                    }
                }
                out.push_back(code[i]);
                if (move!=moves.end()) out.back().transferred={0};
            }
        }
        if (forwarded && !forwarded->snapshots.empty()) forwarded->apply(rewritten->functions[f]);
    }
    if (!rewritten) return {};
    return VerifiedModule::verify(std::move(*rewritten));
}

// A CFG loop alone says nothing about growth. Track only edges that preserve
// a sequence or extend it, including block argument renaming. Registers are
// unique within a verified function. Resets, slices and calls break the chain.
std::unordered_set<Reg> growing_copies(const Function& fn) {
    struct Node {
        std::vector<Reg> users,inputs;
        bool visited{};
        std::size_t component{};
    };
    std::unordered_map<Reg,Node> nodes;
    std::vector<std::pair<Reg,Reg>> copies;
    auto link=[&](Reg from,Reg to,bool copy=false) {
        nodes[from].users.push_back(to);
        nodes[to].inputs.push_back(from);
        if (copy) copies.emplace_back(from,to);
    };
    std::unordered_set<Reg> empty,zero;
    for (const auto& block:fn.blocks) {
        for (const auto& inst:block.instructions) {
            const auto& type=inst.result.type;
            if (inst.op==Op::Constant && type.is_integer() && inst.literal->bits.isZero())
                zero.insert(inst.result.id);
            if (!type.is_blob() && !type.is_list()) continue;
            const auto id=inst.result.id;
            const auto& args=inst.operands;
            if ((inst.op==Op::Constant && (type.is_blob()?inst.literal->data.size()==0:inst.literal->items().empty())) ||
                (inst.op==Op::List && args.empty())) empty.insert(id);
            if (inst.op==Op::Add) {
                // A transferred list can keep the left storage. It still has
                // to copy the right operand when prepending to an accumulator.
                link(args[0],id,!empty.contains(args[1]) && (type.is_blob() || inst.transferred.empty()));
                link(args[1],id,!empty.contains(args[0]));
            } else if (inst.op==Op::ListAppend || inst.op==Op::ListAppendCow || inst.op==Op::ListInsert) {
                // Inserting at zero shifts the full list even with unique storage.
                bool front=inst.op==Op::ListInsert && zero.contains(args[1]);
                link(args.front(),id,front || inst.transferred.empty());
            }
        }
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (params[i].type.is_blob() || params[i].type.is_list())
                    link(edge.arguments[i],params[i].id);
        }
    }
    if (copies.empty()) return {};

    // Iterative Kosaraju. A costly edge is recurrent iff both ends are
    // in the same strongly connected component of the value-flow graph.
    auto order=register_finish_order(nodes);
    std::vector<Reg> pending;
    std::size_t component=0;
    for (auto it=order.rbegin();it!=order.rend();++it) {
        if (nodes.at(*it).component) continue;
        nodes.at(*it).component=++component;
        pending.push_back(*it);
        while (!pending.empty()) {
            auto id=pending.back();
            pending.pop_back();
            for (auto arg:nodes.at(id).inputs) {
                auto& input=nodes.at(arg);
                if (input.component) continue;
                input.component=component;
                pending.push_back(arg);
            }
        }
    }
    std::unordered_set<Reg> result;
    for (auto [from,to]:copies)
        if (nodes.at(from).component==nodes.at(to).component) result.insert(to);
    return result;
}

namespace {
struct Use {
    const Span* span{};
    const Instruction* call{};
    std::size_t operand{};
    bool length{};
    bool conditional{};
};
struct Position {
    BlockId block;
    Reg reg;
};
struct Index {
    std::unordered_map<Reg,Use> reads;
    std::unordered_map<Reg,std::vector<Position>> forwards;
    std::unordered_set<Reg> visited;
};

// Follow only identity-preserving transfers. A join can have other inputs:
// tracing every use of its predecessor's register would miss the renaming.
// Index each reached block once, even when many parameters alias a value.
Use first_read(const Function& fn,BlockId start,std::size_t after,Reg source) {
    bool global=false;
    for (std::size_t i=0;i<fn.parameters.size();++i)
        if (fn.parameters[i].id==source && !fn.entry_local(i)) global=true;
    std::unordered_map<BlockId,Index> blocks;
    std::deque<Position> pending;
    auto scan=[&](BlockId id,std::size_t begin,Index& index,bool source_only=false) {
        const auto& block=fn.blocks[id];
        for (auto i=begin;i<block.instructions.size();++i) {
            const auto& inst=block.instructions[i];
            for (std::size_t j=0;j<inst.operands.size();++j) {
                if (source_only && inst.operands[j]!=source) continue;
                index.reads.try_emplace(inst.operands[j],Use{&inst.span,inst.op==Op::Call?&inst:nullptr,
                                                            j,inst.op==Op::ListLength});
                if (source_only) return;
            }
        }
        if (block.exit.value) index.reads.try_emplace(*block.exit.value,Use{&block.exit.span});
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<edge.arguments.size();++i)
                index.forwards[edge.arguments[i]].push_back({edge.target,params[i].id});
            // Function inputs can be read directly in successors with no edge argument.
            if (global) index.forwards[source].push_back({edge.target,source});
        }
    };
    auto visit=[&](const Index& index,Reg reg) -> Use {
        if (auto read=index.reads.find(reg);read!=index.reads.end()) return read->second;
        if (auto next=index.forwards.find(reg);next!=index.forwards.end())
            pending.insert(pending.end(),next->second.begin(),next->second.end());
        return {};
    };
    // A back edge may re-enter the starting block before the update.
    Index tail;
    // Only the original register can be queried in this suffix.
    scan(start,after,tail,true);
    if (auto use=visit(tail,source);use.span) return use;
    while (!pending.empty()) {
        auto [block,reg]=pending.front();
        pending.pop_front();
        auto [it,fresh]=blocks.try_emplace(block);
        auto& index=it->second;
        if (fresh) scan(block,0,index);
        if (!index.visited.insert(reg).second) continue;
        if (auto use=visit(index,reg);use.span) {
            use.conditional=true;
            return use;
        }
    }
    return {};
}
}

namespace {
struct Capture {
    const Span* span{};
    const Span* call{};
    bool operator==(const Capture&) const=default;
};
struct Evidence {
    Capture yes; // unconditional when there is no split
    Capture no{};
    const Span* split{};
    bool conditional() const {return split && !(yes.span && no.span);}
    bool operator==(const Evidence&) const=default;
};
// (outer list, child list) in the destination block's register space.
using Captures=std::map<std::pair<Reg,Reg>,Evidence>;
struct Flow {
    Captures captures;
    const Terminator* fork{};
    bool taken{};
};

// Keep a single condition, only when both paths start at the same fork.
// A disjoint path or another join cannot turn a possibility into a fact.
void merge_flow(Flow& input,Flow next) {
    auto& left=input.captures;
    auto& right=next.captures;
    if (input.fork && input.fork==next.fork && input.taken!=next.taken) {
        if (!input.taken) left.swap(right);
        const auto* split=&input.fork->span;
        for (auto it=left.begin();it!=left.end();) {
            auto other=right.extract(it->first);
            if (other && it->second==other.mapped()) {++it;continue;}
            if (it->second.split || (other && other.mapped().split)) {
                it=left.erase(it);
                continue;
            }
            it->second.split=split;
            if (other) it->second.no=other.mapped().yes;
            ++it;
        }
        for (const auto& [pair,origin]:right)
            if (!origin.split) left.emplace(pair,Evidence{{},origin.yes,split});
    } else {
        std::erase_if(left,[&](const auto& item) {
            auto it=right.find(item.first);
            return it==right.end() || it->second!=item.second;
        });
    }
    input.fork=nullptr;
}

ListOwner explain_owner(const Evidence& origin) {
    ListOwner result;
    auto& notes=result.notes;
    if (!origin.split) {
        if (origin.yes.call) notes.push_back({"returned list retains the argument here",*origin.yes.call});
        notes.push_back({"another list retains this value here",*origin.yes.span});
        return result;
    }
    result.conditional=origin.conditional();
    notes.push_back({result.conditional?"possible list sharing depends on this condition":
                                      "both branches retain the list at different sites",*origin.split});
    auto explain=[&](Capture source,const char* direction) {
        if (!source.span) return;
        std::string prefix=std::string("if ")+direction;
        if (source.call) notes.push_back({prefix+", this call may retain the argument",*source.call});
        notes.push_back({prefix+", another list may retain this value here",*source.span});
    };
    explain(origin.yes,"true");
    explain(origin.no,"false");
    return result;
}
using Returned=std::vector<std::pair<std::size_t,const Span*>>;
using Summaries=std::unordered_map<const Function*,Returned>;

// Only direct parameters in the actual returned literal are evidence.
// Do not recurse into the call graph or infer captures from the return type.
Returned returned_elements(const Function& fn) {
    Returned result;
    if (fn.blocks.size()!=1) return result;
    const auto& block=fn.blocks.front();
    if (block.exit.kind!=ExitKind::Return) return result;
    for (const auto& inst:block.instructions) {
        if (inst.result.id!=block.exit.value || inst.op!=Op::List || inst.index) continue;
        std::unordered_set<Reg> elements(inst.operands.begin(),inst.operands.end());
        for (std::size_t i=0;i<fn.parameters.size();++i)
            if (elements.contains(fn.parameters[i].id)) result.emplace_back(i,&inst.span);
    }
    return result;
}

// One lifetime per outer list across consuming updates that preserve its
// old elements. Carry the original capture through a series of appends.
void analyze_block(const VerifiedModule& module,const Function& fn,const Block& block,
                   const Flow& incoming,Summaries& summaries,ListOwners& result,
                   std::vector<std::optional<Flow>>& inputs) {
    struct Holder {std::size_t lifetime; Evidence origin;};
    std::vector<std::optional<Reg>> live;
    std::unordered_map<Reg,std::size_t> lifetimes;
    std::unordered_map<Reg,std::vector<Holder>> holders;
    auto drop=[&](Reg value) {
        if (auto node=lifetimes.extract(value);node) live[node.mapped()].reset();
    };
    auto retain=[&](Reg outer,Reg value,Evidence origin) {
        auto [it,fresh]=lifetimes.try_emplace(outer,live.size());
        if (fresh) live.push_back(outer);
        holders[value].push_back({it->second,origin});
    };
    // Prefer a definite owner when several live lists hold the same child.
    for (bool conditional:{true,false})
        for (auto& [pair,origin]:incoming.captures)
            if (origin.conditional()==conditional) retain(pair.first,pair.second,origin);
    auto release=block.releases.begin();
    for (std::size_t pc=0;pc<block.instructions.size();++pc) {
        const auto& inst=block.instructions[pc];
        while (release!=block.releases.end() && release->first==pc) {
            drop(release->second);
            ++release;
        }
        if (!inst.transferred.empty() && collection_update(inst) && inst.op!=Op::ListAppend) {
            if (auto it=holders.find(inst.operands.front());it!=holders.end()) {
                auto& stack=it->second;
                while (!stack.empty() && !live[stack.back().lifetime]) stack.pop_back();
                if (!stack.empty()) result.emplace(inst.result.id,explain_owner(stack.back().origin));
            }
        }
        const bool append=inst.op==Op::ListAppend || inst.op==Op::ListAppendCow || inst.op==Op::ListInsert;
        const bool nested=inst.result.type.is_list() && inst.result.type.elements.front().is_list();
        for (auto i:inst.transferred) {
            auto value=inst.operands[i];
            if (i==0 && nested && (append || inst.op==Op::Add)) {
                if (auto node=lifetimes.extract(value);node) {
                    live[node.mapped()]=inst.result.id;
                    node.key()=inst.result.id;
                    lifetimes.insert(std::move(node));
                }
            } else drop(value);
        }
        if (!nested) continue;
        // Mixed literals can contain expanded runs rather than direct elements.
        if (inst.op==Op::List && !inst.index) {
            for (auto value:inst.operands) retain(inst.result.id,value,{{&inst.span}});
        } else if (append || inst.op==Op::ReplaceIndex) {
            retain(inst.result.id,inst.operands.back(),{{&inst.span}});
        } else if (inst.op==Op::Call) {
            const auto& callee=module.function(inst.callee);
            auto [it,fresh]=summaries.try_emplace(&callee);
            if (fresh) it->second=returned_elements(callee);
            for (auto [i,span]:it->second) retain(inst.result.id,inst.operands.at(i),{{span,&inst.span}});
        }
    }

    for (std::size_t i=0;i<block.exit.edges.size();++i) {
        const auto& edge=block.exit.edges[i];
        auto& input=inputs[edge.target];
        if (input && !input->fork && input->captures.empty()) continue;
        Flow outgoing;
        if (block.exit.kind==ExitKind::Branch) {
            outgoing.fork=&block.exit;
            outgoing.taken=i==0;
        } else {
            outgoing.fork=incoming.fork;
            outgoing.taken=incoming.taken;
        }
        if (!lifetimes.empty()) {
            const auto& params=fn.blocks[edge.target].parameters;
            std::unordered_map<Reg,Reg> rename;
            for (std::size_t i=0;i<params.size();++i)
                rename.try_emplace(edge.arguments[i],params[i].id);
            for (auto& [value,stack]:holders) {
                auto child=rename.find(value);
                if (child==rename.end()) continue;
                for (auto& record:stack) {
                    auto outer=live[record.lifetime];
                    if (!outer) continue;
                    auto target=rename.find(*outer);
                    if (target!=rename.end())
                        outgoing.captures.insert_or_assign({target->second,child->second},record.origin);
                }
            }
        }
        if (!input) input=std::move(outgoing);
        else merge_flow(*input,std::move(outgoing));
    }
}
}

// Track the source of the locality bit, not storage uniqueness. A local
// alternative cannot cause a nonlocal detach. Two distinct nonlocal inputs
// are ambiguous even when the update has executed only once.
static void nonlocal_sources(const VerifiedModule& module,const Function& fn,ListOwners& result) {
    struct Origin {
        const Binding* binding;
        const Span* span;
        const Instruction* inst;
    };
    std::unordered_map<Reg,std::vector<Reg>> users;
    std::unordered_map<Reg,Origin> sources;
    std::deque<Reg> pending;
    auto merge=[&](Reg value,Origin incoming) {
        auto [it,fresh]=sources.try_emplace(value,incoming);
        if (!fresh) {
            if (!it->second.binding || it->second.binding==incoming.binding) return;
            it->second={}; // conflicting sources
        }
        pending.push_back(value);
    };
    auto tracked=[](const Type& type){return type.is_list() || wraps_list(type);};
    std::unordered_set<Reg> wrappers;
    for (const auto& p:fn.parameters) {
        if (wraps_list(p.type)) wrappers.insert(p.id);
        if (tracked(p.type)) merge(p.id,{&p,&fn.span,nullptr});
    }
    std::vector<const Instruction*> updates;
    for (const auto& block:fn.blocks) {
        for (const auto& p:block.parameters) if (wraps_list(p.type)) wrappers.insert(p.id);
        for (const auto& inst:block.instructions) {
            const auto& type=inst.result.type;
            if (!tracked(type)) continue;
            if (wraps_list(type)) wrappers.insert(inst.result.id);
            if (type.is_list() && creates_local_list(inst.op)) {
                if (!inst.transferred.empty() && inst.op!=Op::ListAppend && collection_update(inst))
                    updates.push_back(&inst);
            } else if (forwards_local_list(inst.op,type) &&
                       (inst.op!=Op::Project || wrappers.contains(inst.operands.front()))) {
                users[inst.operands.front()].push_back(inst.result.id);
            } else merge(inst.result.id,{&inst.result,&inst.span,&inst});
        }
        for (const auto& edge:block.exit.edges) {
            const auto& params=fn.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (tracked(params[i].type)) users[edge.arguments[i]].push_back(params[i].id);
        }
    }
    // Each register is enqueued at most twice, including on loop backedges.
    while (!pending.empty()) {
        auto reg=pending.front();
        pending.pop_front();
        auto origin=sources.at(reg);
        if (auto it=users.find(reg);it!=users.end())
            for (auto dest:it->second) merge(dest,origin);
    }
    for (auto* update:updates) {
        auto it=sources.find(update->operands.front());
        if (it==sources.end() || !it->second.span) continue;
        const auto* span=it->second.span;
        const auto* inst=it->second.inst;
        auto& notes=result[update->result.id].nonlocal;
        if (!inst) {
            const auto index=static_cast<std::size_t>(it->second.binding-fn.parameters.data());
            if (index<fn.visible_parameter_count()) {
                result[update->result.id].parameter=index+1;
                notes.push_back({"list received as a parameter of this function (argument "+
                                 std::to_string(index+1)+")",*span});
            } else notes.push_back({"list captured by this function",*span});
        } else if (is_call(inst->op)) {
            notes.push_back({"list received from this call",*span});
            if (inst->op==Op::Call) {
                const auto& callee=module.function(inst->callee);
                if (callee.blocks.size()==1 && callee.blocks.front().exit.kind==ExitKind::Return)
                    notes.push_back({"value returned here",callee.blocks.front().exit.span});
            }
        } else notes.push_back({"list obtained here",*span});
    }
}

ListOwners list_owners(const VerifiedModule& module,const Function& fn) {
    ListOwners result;
    bool nested=false,consuming=false;
    for (const auto& block:fn.blocks) {
        for (const auto& inst:block.instructions) {
            if (!inst.result.type.is_list()) continue;
            nested|=inst.result.type.elements.front().is_list();
            consuming|=!inst.transferred.empty() && inst.op!=Op::ListAppend && collection_update(inst);
        }
        if (nested && consuming) break;
    }
    if (!consuming) return result;
    if (!nested) {
        nonlocal_sources(module,fn,result);
        return result;
    }
    Summaries summaries;
    std::vector<std::optional<Flow>> inputs(fn.blocks.size());
    // Iterative reverse postorder. A backedge supplies no proof, so even
    // the first pass through a loop cannot inherit a stale pre-loop holder.
    std::vector<unsigned char> state(fn.blocks.size());
    std::vector<BlockId> order;
    std::vector<std::pair<BlockId,std::size_t>> pending{{0,0}};
    state[0]=1;
    while (!pending.empty()) {
        auto& [id,next]=pending.back();
        const auto& edges=fn.blocks[id].exit.edges;
        if (next==edges.size()) {
            state[id]=2;
            order.push_back(id);
            pending.pop_back();
        } else {
            auto target=edges[next++].target;
            if (state[target]==1) inputs[target].emplace();
            if (state[target]==0) {
                state[target]=1;
                pending.emplace_back(target,0);
            }
        }
    }
    inputs[0].emplace();
    for (auto it=order.rbegin();it!=order.rend();++it) {
        analyze_block(module,fn,fn.blocks[*it],*inputs[*it],summaries,result,inputs);
        inputs[*it].emplace(); // ignore any later backedge
    }
    nonlocal_sources(module,fn,result);
    return result;
}

std::vector<RelatedSpan> previous_value_uses(const VerifiedModule& module,const Function& fn,
                                             BlockId block,std::size_t pc,const ListEstimate* estimate) {
    const auto& site=fn.blocks[block].instructions[pc];
    if (!collection_update(site) || !site.transferred.empty()) return {};
    auto use=first_read(fn,block,pc+1,site.operands.front());
    std::vector<RelatedSpan> notes;
    std::vector<std::pair<const Function*,Reg>> seen;
    while (use.span && notes.size()<4) {
        std::string label=notes.empty()?"previous value":"parameter";
        label+=use.conditional?" may be used here":" used here";
        if (use.length && notes.empty() && estimate) {
            if (auto after=estimate->after_length_snapshot) {
                auto before=*estimate->minimum;
                label+=" (save length() before the update: "+std::to_string(before)+" -> "+
                    std::to_string(*after)+" logical bytes per update, saving "+std::to_string(before-*after)+")";
            }
        } else if (use.length) label+=" (if only the length is needed, save length() before the update)";
        notes.push_back({std::move(label),*use.span});
        if (!use.call || notes.size()==4) break;
        const auto& callee=module.function(use.call->callee);
        auto reg=callee.parameters.at(use.operand).id;
        auto key=std::pair{&callee,reg};
        if (std::find(seen.begin(),seen.end(),key)!=seen.end()) break;
        seen.push_back(key);
        use=first_read(callee,0,0,reg);
    }
    return notes;
}
}
