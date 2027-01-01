#include "data_cost.hpp"
#include "object_targets.hpp"
#include "find.hpp"
#include "find_context.hpp"
#include "prove.hpp"
#include "prove_model.hpp"
#include "verified_checks.hpp"
#include "prove_session.hpp"
#include "prove_header.hpp"
#include "header_samples.hpp"
#include "symbol_display.hpp"
#include "spelling_hint.hpp"
#include "method_hints.hpp"
#include "core_iteration.hpp"
#include "compiler_stack.hpp"
#include "sdk_metadata.hpp"
#include "inferred_errors.hpp"
#include "lang/frontend.hpp"
#include "lang/component.hpp"
#include "component_internal.hpp"
#include "lang/bundle_abi.h"
#include "lang/utf8.hpp"
#include "lang/process_output.hpp"
#include "lang/process_deadline.hpp"
#include "aot_build.hpp"
#include "source_project.hpp"
#include "release.hpp"
#include "test_runner.hpp"
#include "direct_calls.hpp"
#include "shrink.hpp"
#include "package.hpp"
#include "repl_editor.hpp"
#include "repl_code.hpp"
#include "lang/interpreter.hpp"
#include "lang/native.hpp"
#include "lang/jit.hpp"
#include "lang/numeric.hpp"
#include "lang/session.hpp"
#include <llvm-c/Core.h>
#include <llvm/Support/Unicode.h>
#include <llvm/Config/llvm-config.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
using namespace lang;
void location(const Span& s,std::string_view path,std::string_view source,std::string_view label) {
    if (s.file.empty()) return;
    if (s.file!=path || s.begin>source.size()) {
        std::cerr<<"  "<<label<<": "<<s.file<<":"<<s.begin<<"\n";
        return;
    }
    auto pos=static_cast<std::size_t>(s.begin);
    std::size_t line=1,first=0;
    for (std::size_t i=0;i<pos;++i) if (source[i]=='\n') { ++line; first=i+1; }
    auto end=source.find_first_of("\r\n",first);
    if (end==std::string_view::npos) end=source.size();
    std::cerr<<"  "<<label<<": "<<s.file<<":"<<line<<":"<<(pos-first+1)<<"\n";
    // Locations remain byte offsets for editor and AOT compatibility.
    // Render the underline in terminal columns, even for malformed input.
    auto shown_first=pos>first+80?pos-80:first;
    for (unsigned i=0;i<3 && shown_first>first && (source[shown_first]&0xc0)==0x80;++i)
        --shown_first;
    auto limit=std::min(end,shown_first+160);
    if (pos>limit) return;
    std::string snippet=shown_first>first?"...":"";
    std::size_t indent=snippet.size(),marked=0;
    auto offset=shown_first;
    while (offset<limit) {
        auto n=utf8::width(source,offset);
        auto scalar=source.substr(offset,n);
        int width=-1;
        if (scalar.size()==n && offset+n<=end && utf8::valid(scalar)) {
            if (offset+n>limit) break;
            if (!utf8::forbidden_source_scalar(utf8::decode_scalar(scalar,0)))
                width=llvm::sys::unicode::columnWidthUTF8(llvm::StringRef(scalar));
        } else n=1;
        if (width<0) {snippet+='?';width=1;}
        else snippet+=scalar;
        if (offset+n<=pos) indent+=width;
        else if (offset<s.end) marked+=width;
        offset+=n;
    }
    std::cerr<<"   | "<<snippet<<(offset<end?"...":"")<<"\n   | "<<std::string(indent,' ')
             <<std::string(std::max<std::size_t>(1,marked),'^')<<"\n";
}
// Keep the portable diagnostic message stable for embedders. Only the CLI
// appends details that depend on values available in this execution engine.
void show_error_heading(const Diagnostic& error) {
    std::cerr<<"error["<<error.code<<"]: "<<error.what();
    for (const auto& note:error.related)
        if (note.kind==RelatedSpan::Kind::RuntimeDetail) std::cerr<<note.label;
    std::cerr<<'\n';
}
template<class Show>
void show_related(const Diagnostic& error,bool trace,Show show) {
    using Kind=RelatedSpan::Kind;
    const auto& notes=error.related;
    for (std::size_t i=0;i<notes.size();) {
        const auto& note=notes[i];
        if (note.kind==Kind::RuntimeDetail) {++i;continue;}
        if (trace || note.kind==Kind::Note || note.kind==Kind::BindingConflict) {
            show(note.span,note.label);
            ++i;
            continue;
        }
        auto end=i+1;
        while (end<notes.size() && notes[end].kind==note.kind) ++end;
        if (note.kind==Kind::PatternCoverage) {
            const auto limit=std::min(end,i+3);
            for (;i<limit;++i) show(notes[i].span,notes[i].label);
            if (i<end) std::cerr<<"  ... "<<end-i<<" more covering pattern"<<(end-i==1?"":"s")
                                <<" (use --trace for details)\n";
            i=end;
            continue;
        }
        const bool calls=note.kind==Kind::ConstantCall;
        const auto last=end-(calls?0:1);
        unsigned shown=0;
        bool collapsed=false;
        while (i<last && shown<2) {
            auto next=i+1;
            while (calls && next<last && notes[next].span==notes[i].span) ++next;
            if (next>i+1) {
                collapsed=true;
                show(notes[i].span,"called from (repeated)");
            } else show(notes[i].span,notes[i].label);
            ++shown;
            i=next;
        }
        if (i<last || collapsed)
            std::cerr<<"  ... more "<<(calls?"calls":"dependencies")<<" (use --trace for details)\n";
        if (!calls) show(notes[last].span,notes[last].label);
        i=end;
    }
}
void show_project_diagnostic(const Diagnostic& error,const SourceProject& project,bool trace) {
    show_error_heading(error);
    auto show=[&](const Span& span,std::string_view label) {
        auto file=project.sources().find(span.file);
        if (file!=project.sources().end()) location(span,file->first,file->second,label);
        else location(span,{}, {},label);
    };
    show(error.span,"here");
    show_related(error,trace,show);
}
void show_data_plan(const VerifiedModule& module,const SourceProject& project,std::optional<std::size_t> budget,
                    std::optional<std::size_t> elements,bool reserve,std::optional<std::size_t> blob_limit,bool reserve_blobs,
                    bool optimized_lengths,const ExecutionLimits& live_limits) {
    using Key=std::tuple<unsigned,std::string,uint64_t,uint64_t,std::string_view>;
    struct Site {const Function* fn; BlockId block; std::size_t pc; bool growing; std::vector<RelatedSpan> owners; std::size_t parameter=0; std::vector<const Instruction*> lengths{};};
    std::map<Key,Site> sites;
    // A plan has no execution history. Show a bounded set of direct callers
    // and leave dynamic dispatch to the runtime profile.
    struct Call {const Function* fn; const Instruction* inst;};
    std::unordered_map<std::string_view,std::vector<Call>> callers;
    for (const auto& fn:module.get().functions)
        for (const auto& block:fn.blocks)
            for (const auto& inst:block.instructions)
                if (inst.op==Op::Call && !inst.span.file.empty() && inst.span.file.front()!='<') {
                    auto& calls=callers[inst.callee];
                    if (calls.size()<3) calls.push_back({&fn,&inst});
                }
    for (const auto& fn:module.get().functions) {
        auto copies=detail::growing_copies(fn);
        const auto owners=detail::list_owners(module,fn);
        const detail::LengthIndices indices(fn);
        for (BlockId id=0;id<fn.blocks.size();++id) {
            const auto& block=fn.blocks[id];
            for (std::size_t pc=0;pc<block.instructions.size();++pc) {
                const auto& inst=block.instructions[pc];
                const auto& at=inst.span;
                const bool growing=copies.contains(inst.result.id);
                if (auto lengths=indices.failure_sources(inst);!lengths.empty() && !at.file.empty() && at.file.front()!='<') {
                    // A UTF-8 byte count can exceed the scalar count. A join
                    // can also mix both units, so equality is not guaranteed.
                    auto bytes=std::count_if(lengths.begin(),lengths.end(),[](auto p){return p->op==Op::ByteLength;});
                    auto label=!bytes?"E_INDEX if reached: index equals the sequence length":
                        std::size_t(bytes)==lengths.size()?"E_INDEX if reached: byte length is outside the valid index range":
                        "E_INDEX if reached: index is at least the sequence length on every path";
                    sites.try_emplace({0,at.file,at.begin,at.end,label},Site{&fn,id,pc,false,{},0,std::move(lengths)});
                    continue;
                }
                auto report=[&](unsigned priority,std::string_view label) {
                    if (at.file.empty() || at.file.front()=='<') return;
                    auto [it,added]=sites.try_emplace({growing?2:priority+3,at.file,at.begin,at.end,label},
                                                      Site{&fn,id,pc,growing,{}});
                    if (added && owners.contains(inst.result.id)) {
                        const auto& owner=owners.at(inst.result.id);
                        auto& notes=it->second.owners;
                        notes=owner.notes;
                        for (const auto& note:owner.nonlocal)
                            notes.push_back({note.label+" (possible nonlocal input)",note.span});
                        it->second.parameter=owner.parameter;
                    }
                };
                if (detail::collection_update(inst)) {
                    if (inst.transferred.empty()) {
                        report(0,"materialize: work scales with the whole result");
                    } else if (auto owner=owners.find(inst.result.id);owner!=owners.end()) {
                        if (owner->second.notes.empty())
                            report(1,"possible nonlocal detach: check the source of the list");
                        else report(0,owner->second.conditional?
                            "possible detach: sharing depends on the branch, copying scales with the result":
                            "detach: another list retains the input, work scales with the result");
                    } else if (inst.op==Op::ListAppend) {
                        report(3,"append: reuse, charge the added element");
                    } else if (inst.op==Op::ListInsert || inst.op==Op::ListRemove) {
                        report(1,"shift suffix, detach if shared or nonlocal");
                    } else {
                        report(1,"reuse if local and unique, otherwise detach");
                    }
                } else if (inst.op==Op::Call && (inst.result.type.is_blob() || (blob_limit && fn.blocks.size()>=3))) {
                    report(4,"direct call");
                } else if (inst.op==Op::Add && inst.result.type.is_blob()) {
                    report(2,"concat: output is the sum of both byte lengths");
                } else if (inst.op==Op::TextJoin || inst.op==Op::JoinList) {
                    report(2,"join: output includes parts and separators");
                } else if (inst.op==Op::ArrayToBytes) {
                    report(2,inst.operands.size()==2?"Bytes from array: copy the requested prefix":"Bytes from array: copy the entire array");
                } else if (inst.op==Op::WriteBE || inst.op==Op::WriteLE) {
                    report(2,inst.op==Op::WriteBE?"Bytes big endian: encode a fixed-width number":"Bytes little endian: encode a fixed-width number");
                } else if (inst.op==Op::DecodeRange) {
                    report(2,"UTF-8 decode: produce Text only for a valid byte range");
                } else if (inst.op==Op::Slice || inst.op==Op::TrySlice) {
                    report(2,"slice: materialize the selected data on success");
                }
            }
        }
    }
    std::cerr<<"Data plan | collection updates, slices, joins and byte conversions | bounds | no execution\n";
    detail::ListPlans estimates;
    // Preview the real, verified ownership rewrite at most once, and only
    // for a displayed materializing range that might benefit from it.
    std::optional<VerifiedModule> preview;
    bool attempted=optimized_lengths;
    detail::ListPlans preview_plans;
    auto candidate=[&](const Function& fn,const detail::ListWorkPlan::Buffers& loop)
            ->const detail::ListWorkPlan::Buffers* {
        if (!loop.materialize) return reserve?nullptr:&loop;
        if (!loop.trips || (loop.trips==1 && loop.appends.size()==1)) return nullptr;
        if (!attempted) {
            attempted=true;
            preview=detail::optimized_list_lengths(module);
        }
        if (!preview) return nullptr;
        const auto& rewritten=preview->function(fn.name);
        auto [it,fresh]=preview_plans.try_emplace(&rewritten);
        if (fresh) it->second=detail::list_work_plan(*preview,rewritten,budget);
        const auto& buffers=it->second.buffers;
        auto found=buffers.find(loop.appends.front()->result.id);
        return found==buffers.end()?nullptr:&found->second;
    };
    struct BlobCosts {
        detail::BlobPlan reports;
        detail::BlobNotes notes;
        detail::BlobReservations reservations;
    };
    std::unordered_map<const Function*,BlobCosts> blobs;
    auto costs_for=[&](const Function* fn)->const BlobCosts& {
        auto [entry,fresh]=blobs.try_emplace(fn);
        auto& costs=entry->second;
        if (fresh) {
            auto [it,missing]=estimates.try_emplace(fn);
            if (missing) it->second=detail::list_work_plan(module,*fn,budget);
            costs.reports=detail::blob_work_plan(module,*fn,it->second,blob_limit,
                                                 &costs.reservations,!reserve_blobs,blob_limit?&costs.notes:nullptr);
        }
        return costs;
    };
    auto show=[&](const Span& span,std::string_view note) {
        auto src=project.sources().find(span.file);
        if (src==project.sources().end()) location(span,{},{},note);
        else location(span,src->first,src->second,note);
    };
    auto show_blob_notes=[&](const BlobCosts& costs,Reg reg) {
        if (auto it=costs.notes.related.find(reg);it!=costs.notes.related.end())
            for (const auto& note:it->second) show(note.span,note.label);
    };
    auto live=detail::entry_live(module,live_limits);
    auto show_live=[&] {
        if (!live.text.empty()) std::cerr<<live.text<<"\n";
        for (const auto& note:live.notes) show(note.span,note.label);
    };
    // Keep an explicit live limit first. Otherwise show the peak and
    // its call chain together after the ranked operation diagnostics.
    const bool live_first=live_limits.bigint_live_bytes!=SIZE_MAX ||
        live_limits.list_live_bytes!=SIZE_MAX || live_limits.blob_live_bytes!=SIZE_MAX;
    if (live_first) show_live();
    auto entry=detail::entry_list_work(module,budget,estimates);
    if (!entry.text.empty()) std::cerr<<entry.text<<"\n";
    for (const auto& note:entry.notes) show(note.span,note.label);
    // Give each loop's earliest estimated byte warning a slot before
    // truncating the plan. Keep proven index errors at the front.
    if (blob_limit) for (auto it=sites.begin();it!=sites.end();) {
        auto current=it++;
        const auto& site=current->second;
        const auto& inst=site.fn->blocks[site.block].instructions[site.pc];
        if (!site.lengths.empty()) continue;
        if (!inst.result.type.is_blob()) {
            if (inst.op!=Op::Call) continue;
            auto [plan,fresh]=estimates.try_emplace(site.fn);
            if (fresh) plan->second=detail::list_work_plan(module,*site.fn,budget);
            if (plan->second.loops.empty() || !costs_for(site.fn).reports.contains(inst.result.id)) {
                sites.erase(current);
                continue;
            }
        }
        if (!costs_for(site.fn).notes.first_in_loop.contains(inst.result.id)) continue;
        auto node=sites.extract(current);
        std::get<0>(node.key())=1;
        sites.insert(std::move(node));
    }
    unsigned count=0;
    for (const auto& [key,site]:sites) {
        if (count==20) {std::cerr<<"  showing 20 of "<<sites.size()<<" sites\n";break;}
        const auto& [priority,file,begin,end,label]=key;
        const auto& block=site.fn->blocks[site.block];
        const auto& inst=block.instructions[site.pc];
        auto show_site=[&] {
            if (priority!=1) return show({file,begin,end},label);
            auto first=costs_for(site.fn).notes.first_in_loop.at(inst.result.id);
            auto prefix=first==detail::BlobNotes::First::Certain?
                "first estimated limit crossing in loop | ":"first possible limit crossing in loop | ";
            show({file,begin,end},prefix+std::string(label));
        };
        if (inst.op==Op::Call && site.lengths.empty()) {
            const auto& costs=costs_for(site.fn);
            const auto& reports=costs.reports;
            if (auto note=reports.find(inst.result.id);note!=reports.end()) {
                show_site();
                std::cerr<<"    "<<note->second<<"\n";
                show_blob_notes(costs,inst.result.id);
                ++count;
            }
            continue;
        }
        ++count;
        show_site();
        if (!site.lengths.empty()) {
            std::set<std::tuple<std::string_view,uint64_t,uint64_t>> sources;
            for (auto length:site.lengths) {
                const auto& span=length->span;
                sources.emplace(span.file,span.begin,span.end);
            }
            unsigned shown=0;
            for (const auto& [path,start,stop]:sources) {
                if (shown==4) {
                    std::cerr<<"    showing 4 of "<<sources.size()<<" length sources\n";
                    break;
                }
                show({std::string(path),start,stop},sources.size()==1?"length computed here":"possible length computed here");
                ++shown;
            }
            continue;
        }
        bool reserved_concat=false;
        if (inst.result.type.is_blob() && (inst.op==Op::Add || inst.op==Op::TextJoin || inst.op==Op::JoinList ||
            inst.op==Op::ArrayToBytes || inst.op==Op::WriteBE || inst.op==Op::WriteLE)) {
            const auto& costs=costs_for(site.fn);
            reserved_concat=reserve_blobs && costs.reservations.contains(inst.result.id);
            if (auto note=costs.reports.find(inst.result.id);note!=costs.reports.end())
                std::cerr<<"    "<<note->second<<"\n";
            show_blob_notes(costs,inst.result.id);
        }
        const detail::ListEstimate* estimate=nullptr;
        if (inst.result.type.is_list() && detail::collection_update(inst)) {
            auto [entry,fresh]=estimates.try_emplace(site.fn);
            auto& plan=entry->second;
            if (fresh) plan=detail::list_work_plan(module,*site.fn,budget);
            // Logical bounds also cover the interpreter. Refine only the
            // native buffer report with proven ownership and spare capacity.
            auto proof=plan.native_slots.find(inst.result.id);
            bool in_place=proof!=plan.native_slots.end() && proof->second.no_buffer;
            if (in_place)
                std::cerr<<"    native buffer per update: proven in place | "
                         <<(proof->second.no_copy?"no old slots moved":"suffix may shift")<<"\n";
            if (auto cost=plan.updates.find(inst.result.id);cost!=plan.updates.end()) {
                estimate=&cost->second;
                if (!estimate->text.empty()) std::cerr<<"    logical bytes per update: "<<estimate->text<<"\n";
                if (auto growth=estimate->growth;growth && !in_place) {
                    const auto& g=*growth;
                    auto upper=std::min(g.upper,elements.value_or(SIZE_MAX));
                    if (upper<g.required) {
                        std::cerr<<"    exceeds --list-elements if reached: needs "<<g.required
                                 <<" elements, limit "<<upper<<"\n";
                    } else {
                        std::cerr<<"    native buffer per update: ";
                        if (g.certain) std::cerr<<"new buffer";
                        else {
                            std::cerr<<"if insufficient space";
                            if (g.can_detach) std::cerr<<" or detached";
                        }
                        std::cerr<<" | reserve "<<g.required;
                        if (upper!=g.required) std::cerr<<".."<<upper;
                        std::cerr<<" slots | old slots copied "<<g.old_slots<<"\n";
                    }
                }
            }
            if (auto loop=plan.buffers.find(inst.result.id);loop!=plan.buffers.end()) {
                auto note=detail::range_buffer_cost(loop->second,elements,reserve,candidate(*site.fn,loop->second));
                if (!note.span.file.empty()) show(note.span,note.label);
                else if (!note.label.empty()) std::cerr<<"    "<<note.label<<"\n";
            }
            if (auto range=plan.range_ids.find(site.block);range!=plan.range_ids.end())
                if (auto summary=plan.summaries.extract(range->second);summary)
                    std::cerr<<"    "<<summary.mapped()<<"\n";
        }
        if (site.growing && reserved_concat) {
            std::cerr<<"    fallback: if the buffer cannot be reserved or stays shared, repeated concatenation can still copy a growing prefix or suffix\n";
        } else if (site.growing) {
            std::cerr<<"    possible quadratic work: ";
            if (inst.result.type.is_blob())
                std::cerr<<"repeated concatenation can copy a growing prefix or suffix. Collect parts in output order and join once\n";
            else if (inst.op==Op::ListInsert)
                std::cerr<<"repeated insertion can move the entire growing list\n";
            else if (inst.op==Op::Add)
                std::cerr<<"concatenation can copy a growing list. Reuse applies to the left operand only\n";
            else
                std::cerr<<"each append can copy the growing list. Check uses of the previous value\n";
        }
        for (const auto& note:site.owners) show(note.span,note.label);
        // Follow unchanged arguments breadth first so one deep chain cannot
        // hide the other immediate callers. A recursive edge can permute inputs.
        if (site.parameter) {
            using Input=std::pair<const Function*,std::size_t>;
            std::vector<Input> pending{{site.fn,site.parameter}};
            unsigned remaining=6;
            for (std::size_t i=0;i<pending.size() && remaining;++i) {
                auto [fn,arg]=pending[i];
                for (auto [outer,call]:callers[fn->name]) {
                    if (arg>call->operands.size()) continue;
                    auto label="possible caller (argument "+std::to_string(arg)+")";
                    if (auto param=detail::forwarded_parameter(*outer,*call,arg)) {
                        label+=", forwarded from parameter "+std::to_string(param);
                        Input next{outer,param};
                        if (std::find(pending.begin(),pending.end(),next)==pending.end())
                            pending.push_back(next);
                    }
                    show(call->argument_site(arg),label);
                    if (!--remaining) break;
                }
            }
        }
        // Trace only displayed updates, never every instruction in a large module.
        for (const auto& note:detail::previous_value_uses(module,*site.fn,site.block,site.pc,estimate))
            show(note.span,note.label);
    }
    if (!live_first) show_live();
}
void show_data_summary(const ExecutionMetrics& metrics,bool partial,bool jit) {
    std::cerr<<"Data cost"<<(partial?" (partial)":"")<<(jit?" | JIT totals":"")<<(jit?" | logical bytes, buffers shown separately\n":" | logical bytes, not heap allocations\n")
             <<"  list work: "<<metrics.list_work_bytes
             <<" | peak live: List "<<metrics.peak_list_bytes<<", Text/Bytes "<<metrics.peak_blob_bytes
             <<", Int "<<metrics.peak_bigint_bytes<<"\n";
}
void show_data_costs(const DataCosts& costs,const ExecutionMetrics& metrics,const SourceProject& project,bool partial,bool jit=false) {
    if (jit && detail::export_cost_sites()) {
        detail::CostSiteWriter writer(std::cerr,metrics.list_work_bytes,metrics.peak_list_bytes,
                                      metrics.peak_blob_bytes,metrics.peak_bigint_bytes);
        // Sites are ordered by file and byte offset. Scan each source at most once.
        const auto& sources=project.sources();
        auto source=sources.end();
        std::size_t cursor=0,line=1,first=0;
        for (const auto& [key,row]:costs.sites) {
            const auto& [file,begin,end,operation,mode,lib,inner,last]=key;
            if (source==sources.end() || source->first!=file) {
                source=sources.find(file);
                cursor=first=0;
                line=1;
            }
            if (source==sources.end() || begin>source->second.size()) {
                writer.site(file,0,begin,operation,mode,row);
                continue;
            }
            while (cursor<begin) {
                if (source->second[cursor++]=='\n') {++line;first=cursor;}
            }
            writer.site(file,line,begin-first+1,operation,mode,row);
        }
        writer.finish(partial);
        return;
    }
    show_data_summary(metrics,partial,jit);
    // The map's source order breaks ties deterministically.
    std::vector<decltype(costs.sites)::const_iterator> rows;
    auto remaining=metrics.list_work_bytes;
    detail::BufferTotals totals;
    for (auto it=costs.sites.begin();it!=costs.sites.end();++it) {
        rows.push_back(it);
        totals.add(it->second.buffers);
        // Blob outputs are independent of the list budget. Reconcile all
        // charged rows before truncating to the ten most expensive sites.
        if (std::get<4>(it->first)!="output")
            remaining-=std::min(remaining,it->second.bytes);
    }
    totals.print(std::cerr);
    if (remaining) std::cerr<<"  list work without a completed site: "<<remaining<<" bytes\n";
    std::stable_sort(rows.begin(),rows.end(),[](auto a,auto b){return a->second.bytes>b->second.bytes;});
    if (rows.size()>10) std::cerr<<"  showing 10 of "<<rows.size()<<" sites\n";
    for (std::size_t i=0;i<std::min<std::size_t>(10,rows.size());++i) {
        const auto& [file,begin,end,operation,mode,lib,first,last]=rows[i]->first;
        const auto& row=rows[i]->second;
        std::cerr<<"  "<<operation<<" ("<<mode<<") | "<<row.bytes<<" bytes | calls "<<row.calls
                 <<" | max "<<row.largest<<"\n";
        row.buffers.print(std::cerr);
        auto show=[&](const Span& span,std::string_view label) {
            auto source=project.sources().find(span.file);
            if (source==project.sources().end()) location(span,{},{},label);
            else location(span,source->first,source->second,label);
        };
        show({file,begin,end},"at");
        if (!lib.empty()) show({lib,first,last},"inside");
        for (const auto& note:row.notes) show(note.span,note.label);
    }
}
void project_diagnostic(const Diagnostic& error,const SourceProject& project) {
    show_project_diagnostic(error,project,false);
}
std::size_t nominal_prefix(std::string_view text,const Type& type,char separator) {
    auto match=[&](std::string_view name) {
        return text.size()>name.size() && text.starts_with(name) && text[name.size()]==separator?name.size()+1:0;
    };
    if (auto size=match(type.str())) return size;
    if (auto size=match(type.nominal)) return size;
    auto last=type.nominal.rfind("::");
    if (last==std::string::npos) return 0;
    if (auto size=match(std::string_view(type.nominal).substr(last+2))) return size;
    auto dotted=type.nominal;
    for (auto pos=dotted.find("::");pos!=std::string::npos;pos=dotted.find("::",pos+1)) dotted.replace(pos,2,".");
    return match(dotted);
}
Value argument_value(const compiler_stack::Guard& stack,std::string_view text,const Type& type,Span span,bool nested_value=false) {
    stack.check();
    auto trim=[](std::string_view s) {
        auto first=s.find_first_not_of(" \t\r\n");
        if (first==std::string_view::npos) return std::string_view{};
        return s.substr(first,s.find_last_not_of(" \t\r\n")-first+1);
    };
    if (type.is_text() && !nested_value) {
        if (auto invalid=utf8::scan(text).error)
            throw Diagnostic("E_ARGUMENT","Text argument is not valid UTF-8 at byte "+std::to_string(*invalid),span);
        return Value::blob(type,std::string(text));
    }
    if (type.is_char() && !nested_value) {
        auto scanned=utf8::scan(text);
        if (scanned.error)
            throw Diagnostic("E_ARGUMENT","Char argument is not valid UTF-8 at byte "+std::to_string(*scanned.error),span);
        if (scanned.scalars==1) return Value::character(utf8::decode_scalar(text,0));
    }
    text=trim(text);
    if (type.is_char() && !text.starts_with("'"))
        throw Diagnostic("E_ARGUMENT",nested_value?"nested Char argument requires a single-quoted literal":
            "Char argument must contain exactly one Unicode scalar or a single-quoted literal",span);
    if (type.is_blob() || type.is_char()) {
        if (type==Type::bytes() && text.starts_with("hex:")) {
            text.remove_prefix(4);
            auto hex=[](char c)->int {
                if (c>='0' && c<='9') return c-'0';
                if (c>='a' && c<='f') return c-'a'+10;
                if (c>='A' && c<='F') return c-'A'+10;
                return -1;
            };
            if (text.size()%2) throw Diagnostic("E_ARGUMENT","Bytes hex input requires pairs of digits",span);
            std::string data;
            for (std::size_t i=0;i<text.size();i+=2) {
                auto a=hex(text[i]),b=hex(text[i+1]);
                if (a<0 || b<0) throw Diagnostic("E_ARGUMENT","invalid Bytes hex digit",span);
                data.push_back(static_cast<char>(a*16+b));
            }
            return Value::blob(type,std::move(data));
        }
        try {
            auto v=frontend::parse_blob_literal(text,span.file);
            if (v.type!=type) throw Diagnostic("E_ARGUMENT","wrong Text/Bytes/Char literal type",span);
            return v;
        } catch (const Diagnostic& d) {throw Diagnostic("E_ARGUMENT",d.what(),span);}
    }
    if (type.is_distinct()) {
        auto prefix=nominal_prefix(text,type,'(');
        bool wrapped=prefix && text.back()==')';
        if (wrapped) text=text.substr(prefix,text.size()-prefix-1);
        auto value=argument_value(stack,text,type.elements[0],span,nested_value || wrapped);
        if (!type.accepts_range(value.bits))
            throw Diagnostic("E_ARGUMENT","argument violates constraint of "+type.str(),span);
        return Value::distinct(type,std::move(value));
    }
    if (type.is_sum()) {
        auto bad=[&] { throw Diagnostic("E_ARGUMENT","expected enum argument of type "+type.str(),span); };
        if (auto qualifier=nominal_prefix(text,type,'.')) text.remove_prefix(qualifier);
        auto paren=text.find('(');
        auto name=trim(text.substr(0,paren));
        auto variant=std::find(type.fields.begin(),type.fields.end(),name);
        if (variant==type.fields.end()) bad();
        auto tag=static_cast<std::uint32_t>(variant-type.fields.begin());
        const auto& fields=type.elements[tag].elements;
        if (fields.empty()) {
            if (paren!=std::string_view::npos) bad();
            return Value::variant(type,tag,{});
        }
        if (paren==std::string_view::npos) bad();
        auto constructor=Type::structure(std::string(name),type.variant_fields[tag],fields);
        auto payload=argument_value(stack,std::string(name)+std::string(text.substr(paren)),constructor,span);
        return Value::variant(type,tag,std::move(payload.elements));
    }
    if (type.is_product() || type.is_collection()) {
        auto bad=[&] { throw Diagnostic("E_ARGUMENT","expected product argument of type "+type.str(),span); };
        std::size_t prefix=0;
        if (type.kind==TypeKind::Struct) prefix=nominal_prefix(text,type,'(');
        else {
            auto spelling=type.is_list()?std::string("["):type.is_tuple()?std::string("("):
                type.kind==TypeKind::Record?"record(":type.str()+"(";
            if (type.is_array() && !text.starts_with(spelling)) spelling="Array(";
            if (text.starts_with(spelling)) prefix=spelling.size();
        }
        if (!prefix || text.size()<=prefix || text.back()!=(type.is_list()?']':')')) bad();
        text.remove_prefix(prefix); text.remove_suffix(1);
        // Each positional array element needs at least one source byte.
        if (type.is_array() && type.extent>text.size()) bad();
        std::vector<std::optional<Value>> slots(type.is_list()?0:type.storage_count());
        std::size_t start=0,next=0,count=0;
        std::vector<char> groups;
        bool named=false;
        auto add=[&](std::size_t end) {
            auto field=trim(text.substr(start,end-start));
            if (field.empty() || count>=(type.is_list()?maximum_list_elements:slots.size())) bad();
            std::vector<char> nested;
            std::size_t equals=std::string_view::npos;
            for (std::size_t i=0;i<field.size();++i) {
                if (field[i]=='"' || field[i]=='\'') {
                    char quote=field[i];
                    for (++i;i<field.size() && field[i]!=quote;++i)
                        if (field[i]=='\\' && i+1<field.size()) ++i;
                    if (i==field.size()) bad();
                    continue;
                }
                if (field[i]=='(' || field[i]=='[') nested.push_back(field[i]);
                else if (field[i]==')' || field[i]==']') {
                    if (nested.empty() || nested.back()!=(field[i]==')'?'(':'[')) bad();
                    nested.pop_back();
                }
                else if (field[i]=='=' && nested.empty()) { equals=i; break; }
            }
            std::size_t index=next;
            if (equals!=std::string_view::npos) {
                if (!type.is_named_product()) bad();
                auto label=trim(field.substr(0,equals));
                auto found=std::find(type.fields.begin(),type.fields.end(),label);
                if (found==type.fields.end()) bad();
                index=static_cast<std::size_t>(found-type.fields.begin());
                field=trim(field.substr(equals+1)); named=true;
            } else {
                if (named || type.kind==TypeKind::Record) bad();
                ++next;
            }
            if (type.is_list()) {slots.emplace_back(argument_value(stack,field,type.elements[0],span,true));++count;return;}
            if (index>=slots.size() || slots[index]) bad();
            slots[index]=argument_value(stack,field,type.storage_element(index),span,true);
            ++count;
        };
        bool comma=false;
        for (std::size_t i=0;i<text.size();++i) {
            if (text[i]=='"' || text[i]=='\'') {
                char quote=text[i];
                for (++i;i<text.size() && text[i]!=quote;++i)
                    if (text[i]=='\\' && i+1<text.size()) ++i;
                if (i==text.size()) bad();
                continue;
            }
            if (text[i]=='(' || text[i]=='[') groups.push_back(text[i]);
            else if (text[i]==')' || text[i]==']') {
                if (groups.empty() || groups.back()!=(text[i]==')'?'(':'[')) bad();
                groups.pop_back();
            }
            else if (text[i]==',' && groups.empty()) { add(i); start=i+1; comma=true; }
        }
        if (!groups.empty()) bad();
        if (!trim(text.substr(start)).empty()) add(text.size());
        if (count!=slots.size() || (type.is_tuple() && count==1 && !comma)) bad();
        std::vector<Value> values;
        for (auto& value:slots) values.push_back(std::move(*value));
        if (!type.invariants.empty()) {
            std::vector<const Value*> fields;
            for (const auto& value:values) fields.push_back(&value);
            if (!invariants_hold(type,fields)) throw Diagnostic("E_ARGUMENT","argument violates invariant of "+type.str(),span);
        }
        return type.is_list()?Value::list(type,std::move(values)):type.is_array()?Value::array(type,std::move(values)):Value::product(type,std::move(values));
    }
    if (type==Type::boolean()) {
        if (text=="true" || text=="false") return Value::boolean(text=="true");
        throw Diagnostic("E_ARGUMENT","expected true or false",span);
    }
    if (type==Type::unit()) {
        if (text=="()") return Value::unit();
        throw Diagnostic("E_ARGUMENT","expected ()",span);
    }
    if (type.is_float()) {
        auto parsed=numeric::parse_float_text(text,type,span);
        if (parsed.bits.isZero()) return std::move(parsed.elements.front());
        throw Diagnostic("E_ARGUMENT",parsed.elements.front().str(),span);
    }
    auto v=numeric::parse_integer(text,maximum_bigint_bits,span);
    return type.is_big_integer()?v:numeric::convert_exact(v,type,span);
}
Value argument(std::string_view text,const Type& type,std::size_t index) {
    return compiler_stack::run([&] {
        return argument_value(compiler_stack::Guard{},text,type,{"<argument "+std::to_string(index+1)+">",0,text.size()});
    });
}
// Host startup uses the same argument preflight and Err projection in all modes.
process_host::Arguments validate_entry_arguments(const Function& f,int count,char** argv) {
    if (f.parameters.empty()) return {};
    auto valid=process_host::validate_argv(count,argv,ExecutionLimits::application());
    if (valid.failure!=process_host::Arguments::Failure::None)
        throw Diagnostic(process_host::argument_code(valid),process_host::argument_message(valid),
            valid.failure==process_host::Arguments::Failure::List?f.span:
                Span{process_host::argument_location(valid),0,valid.length});
    return valid;
}
std::vector<Value> entry_arguments(const Function& f,int count,char** argv) {
    if (f.parameters.empty()) return {};
    std::vector<Value> args;
    args.reserve(count);
    for (int i=0;i<count;++i) args.push_back(Value::blob(Type::text(),std::string(argv[i])));
    return {Value::list(Type::list(Type::text()),std::move(args))};
}
int entry_status(const Type& type,syntrel_process_outcome result) {
    const Type* error=type.is_result()?&type.type_arguments[1]:nullptr;
    ProcessErrors layout(error);
    if (!valid_process_outcome(result,error!=nullptr,layout.variants.size(),layout.console))
        throw Diagnostic("E_INTERNAL","invalid native process outcome");
    if (result.kind==SYNTREL_PROCESS_SUCCESS) return static_cast<int>(result.detail);
    std::cerr<<"error[E_ENTRY_ERR]: "<<process_host::err_message(layout.name,
        !layout.variants.empty()?std::string_view(layout.variants.at(result.detail)):std::string_view{},
        layout.console && result.detail==1,result.written)<<'\n';
    return 1;
}
syntrel_process_outcome entry_projection(const Value& result) {
    const Value* status=&result;
    if (result.type.is_result()) {
        if (result.bits.getZExtValue()==1) {
            const auto& raw=result.elements.at(0);
            const bool grouped=inferred_errors(raw.type);
            const auto& error=grouped?raw.elements.at(0):raw;
            auto tag=error.type.is_sum()?static_cast<uint32_t>(error.bits.getZExtValue()):UINT32_MAX;
            if (grouped) tag=ProcessErrors(&raw.type).offsets.at(raw.bits.getZExtValue())+(error.type.is_sum()?tag:0);
            return {SYNTREL_PROCESS_ERR,tag,error.type==Type::console_error() && tag==1?
                error.elements.at(0).bits.getZExtValue():0};
        }
        status=&result.elements.at(0);
    }
    return {SYNTREL_PROCESS_SUCCESS,status->type==Type::unit()?0u:static_cast<uint32_t>(status->elements.at(0).bits.getZExtValue()),0};
}

bool terminal_input() {
#ifdef _WIN32
    return _isatty(_fileno(stdin))!=0;
#else
    return isatty(STDIN_FILENO)!=0;
#endif
}

struct InputLine {
    std::string text;
    bool eof{},overflow{};
    std::string_view command() const {
        std::string_view result=text;
        if (result.ends_with('\n')) {
            result.remove_suffix(1);
            if (result.ends_with('\r')) result.remove_suffix(1);
        }
        return result;
    }
};
InputLine read_line(std::size_t maximum) {
    InputLine line;
    auto next=std::cin.get();
    while (next!=EOF) {
        if (line.text.size()<maximum) line.text.push_back(static_cast<char>(next));
        else line.overflow=true;
        if (next=='\n') break;
        next=std::cin.get();
    }
    if (std::cin.bad()) throw Diagnostic("E_IO","cannot read input");
    line.eof=next==EOF;
    return line;
}

std::uint64_t positive_budget(std::string_view text) {
    std::uint64_t value{};
    auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),value);
    if (error!=std::errc{} || end!=text.data()+text.size() || !value)
        throw Diagnostic("E_ARGUMENT","budget must be a positive decimal integer fitting UInt[64]");
    return value;
}

std::uint32_t wall_limit(std::string_view text) {
    auto ms=positive_budget(text);
    if (ms>UINT32_MAX) throw Diagnostic("E_ARGUMENT","wall time must fit UInt[32]");
    return static_cast<uint32_t>(ms);
}

struct MemoryOption {
    std::string_view name;
    std::size_t ExecutionLimits::*field;
    std::size_t maximum;
};
constexpr MemoryOption memory_options[]={
    {"list-elements",&ExecutionLimits::list_elements,maximum_list_elements},
    {"list-live-bytes",&ExecutionLimits::list_live_bytes,SIZE_MAX},
    {"list-work-bytes",&ExecutionLimits::list_work_bytes,SIZE_MAX},
    {"blob-bytes",&ExecutionLimits::blob_bytes,maximum_blob_bytes},
    {"blob-live-bytes",&ExecutionLimits::blob_live_bytes,SIZE_MAX},
    {"bigint-live-bytes",&ExecutionLimits::bigint_live_bytes,SIZE_MAX}
};
const MemoryOption* memory_option(std::string_view name) {
    for (const auto& option:memory_options) if (name==option.name) return &option;
    return nullptr;
}
void set_memory_limit(ExecutionLimits& limits,const MemoryOption& option,std::string_view text) {
    auto value=positive_budget(text);
    if (value>option.maximum)
        throw Diagnostic("E_ARGUMENT",std::string(option.name)+" cannot exceed "+std::to_string(option.maximum));
    limits.*(option.field)=static_cast<std::size_t>(value);
}
void set_memory_limit(ExecutionLimits& limits,std::string_view assignment) {
    auto space=assignment.find(' ');
    auto option=memory_option(assignment.substr(0,space));
    if (!option || space==assignment.npos) throw Diagnostic("E_ARGUMENT","expected a memory limit name and value");
    auto value=assignment.substr(space+1);
    if (value=="off") limits.*(option->field)=ExecutionLimits::application().*(option->field);
    else set_memory_limit(limits,*option,value);
}
std::uint64_t session_steps(std::string_view value) {
    return value=="off"?UINT64_MAX:positive_budget(value);
}

// Only the interactive renderer knows the standard collection layouts.
// Internal diagnostics and constant identities keep the canonical Value::str.
std::optional<std::string> display_collection(const Value& value,const Value::DisplayOverride& display) {
    if (value.type.kind!=TypeKind::Struct || value.elements.size()!=1) return {};
    const bool set=value.type.nominal=="std::collections::Set";
    const auto& map=set?value.elements.front():value;
    if (map.type.nominal!="std::collections::Map" || map.elements.size()!=1 ||
        !map.elements.front().type.is_list()) return {};
    std::string text=set?"Set([":"{";
    bool first=true;
    for (const auto& pair:map.elements.front().items()) {
        if (!pair.type.is_tuple() || pair.elements.size()!=2) return {};
        if (!first) text+=", ";
        first=false;
        text+=pair.elements[0].format(display);
        if (!set) text+=": "+pair.elements[1].format(display);
    }
    return text+(set?"])":"}");
}
std::string repl_display(const Value& value,const hir::Program& library) {
    // Match field visibility in completion and help. Standard maps and sets
    // show logical entries, so their storage must still count toward the budget.
    auto hidden=[&](const Value& part)->const hir::StructureDefinition* {
        if (part.type.kind!=TypeKind::Struct || part.type.nominal=="std::collections::Map" ||
            part.type.nominal=="std::collections::Set") return nullptr;
        for (const auto& def:library.structures)
            if (def.name==part.type.nominal && def.fields.size()==part.elements.size())
                for (const auto& field:def.fields) if (field.module_only) return &def;
        return nullptr;
    };
    std::size_t remaining=8192;
    auto fits=[&](auto&& self,const Value& part)->bool {
        const auto cost=32+part.data.size()+part.bits.getBitWidth()/8;
        if (cost>remaining) return false;
        remaining-=cost;
        if (part.type.is_shared() || part.type.is_callable()) return true;
        auto def=hidden(part);
        auto items=part.items();
        for (std::size_t i=0;i<items.size();++i) {
            if (def && def->fields[i].module_only) continue;
            if (!self(self,items[i])) return false;
        }
        return true;
    };
    if (!fits(fits,value)) return "<value exceeds display budget>";
    Value::DisplayOverride display=[&](const Value& part)->std::optional<std::string> {
        auto def=hidden(part);
        if (!def) return display_collection(part,display);
        std::string out=part.type.display()+"(";
        for (std::size_t i=0;i<part.elements.size();++i) {
            const auto& field=def->fields[i];
            if (!field.module_only) out+=field.name+" = "+part.elements[i].format(display)+", ";
        }
        return out+"...)";
    };
    auto text=value.format(display);
    return text.size()>8192?"<value exceeds display budget>":std::move(text);
}

class Repl {
    struct Binding {
        std::string name;
        bool mutable_binding;
        Span span;
        Value value;
        std::shared_ptr<const hir::CellAlias> alias{};
        const hir::Definition* declaration(const hir::Program& program) const {
            if (alias) for (const auto& def:program.functions)
                if (def.name==alias->target) return &def;
            return nullptr;
        }
        std::string description(const hir::Program& library) const {
            if (!alias) return value.type.display();
            std::string label=alias->spelling+"[";
            // Imported names track the last successfully reloaded declaration.
            auto current=alias->spelling!=alias->target?declaration(library):nullptr;
            const auto count=current?current->generic_parameters.size():alias->parameters.size();
            for (std::size_t i=0;i<count;++i) {
                if (i) label+=", ";
                label+=i<alias->prefix.size()?alias->prefix[i].display():
                       current?current->generic_parameters[i].name:alias->parameters[i];
            }
            return label+"]";
        }
    };
    CompilerSession compiler_;
    hir::Program declarations_;
    PrimitiveReceivers primitive_receivers_;
    hir::ReplTypes repl_types_;
    frontend::SourceUnit imports_;
    hir::Program library_;
    const std::string import_root_;
    SourceProject project_;
    std::optional<SourceProject> pending_project_;
    // Declaration sites retain the names visible when their cell committed.
    std::map<std::string,std::size_t,std::less<>> cell_limits_;
    std::vector<Binding> bindings_;
    ReplCode code_;
    std::map<std::string,std::string> sources_;
    // A cell containing only bindings can disappear when both its names and
    // all functions created in it are gone. Declarations and imports persist.
    std::set<std::string> binding_sources_;
    void prune_sources() {
        if (binding_sources_.empty()) return;
        std::set<std::string_view> live;
        for (const auto& binding:bindings_) live.insert(binding.span.file);
        for (const auto& [_,module]:code_.modules)
            live.insert(module->function(cell_function_name).span.file);
        std::erase_if(binding_sources_,[&](const auto& file) {
            if (live.contains(file)) return false;
            sources_.erase(file);
            return true;
        });
    }
    bool jit_{};
    ExecutionLimits execution_;
    std::size_t interpreted_{},compiled_{},identity_fallbacks_{};
    std::uint64_t peak_mapped_{};
    std::size_t hits_{};
    struct LastCell {
        std::string source,file;
        JitProgram program;
    };
    std::optional<LastCell> last_;
    void evict() {
        if (last_) { last_->program.unload(); last_.reset(); }
    }

    Value evaluate(const VerifiedModule& module,const std::vector<Value>& arguments,
                   const syntrel_console_sink& sink,const std::string& file,
                   const std::string& source,bool stable,std::uint32_t slot) {
        bool native=jit_;
        if (native) {
            // Decide before executing any code. Replaying a failed native
            // invocation could duplicate effects that have already happened.
            try { check_entry_identity(module.function(cell_function_name)); }
            catch (const Diagnostic& error) {
                if (error.code!="E_ABI") throw;
                native=false;
                ++identity_fallbacks_;
            }
        }
        if (!native) {
            ++interpreted_;
            return interpret_cell(module,arguments,execution_,&sink,&code_.modules,slot);
        }
        // The text determines the code only within one unchanged set of
        // declarations, imports and binding types. Values are fresh inputs.
        if (stable && last_ && last_->source==source) {
            ++compiled_;
            ++hits_;
            try { return last_->program.execute(arguments,execution_,nullptr,&sink); }
            catch (const Diagnostic& error) {
                // Source offsets match exactly. Sites in earlier functions
                // and standard modules must keep their original filenames.
                auto span=error.span;
                auto related=error.related;
                if (span.file==last_->file) span.file=file;
                for (auto& site:related) if (site.span.file==last_->file) site.span.file=file;
                throw Diagnostic(error.code,error.what(),std::move(span),std::move(related));
            }
        }
        evict();
        NativeOptions options;
        options.optimization=NativeOptimization::O0;
        options.process_limits.trace_calls=execution_.trace_calls;
        auto program=JitProgram::compile(module,cell_function_name,options);
        peak_mapped_=std::max(peak_mapped_,program.memory().peak_bytes);
        ++compiled_;
        auto value=program.execute(arguments,execution_,nullptr,&sink);
        if (stable && program.memory().charged_bytes<=4*1024*1024)
            last_.emplace(LastCell{source,file,std::move(program)});
        else program.unload();
        return value;
    }

public:
    Repl(bool jit,const std::string& root,ExecutionLimits limits)
        :import_root_(SourceProject::import_root(root)),jit_(jit),execution_(limits) {}
    void limits() const {
        for (const auto& option:memory_options) {
            auto value=execution_.*(option.field);
            std::cout<<option.name<<" "<<(value==ExecutionLimits::application().*(option.field)?"off":std::to_string(value))<<'\n';
        }
    }
    void limits(std::string_view assignment) {
        auto next=execution_;
        set_memory_limit(next,assignment);
        ValueResources retained{};
        for (const auto& binding:bindings_) retained+=binding.value.resources();
        if (retained.bigint>next.bigint_live_bytes || retained.list>next.list_live_bytes || retained.max_list>next.list_elements ||
            retained.blob>next.blob_live_bytes || retained.max_blob>next.blob_bytes)
            throw Diagnostic("E_LIMIT","existing REPL values exceed requested budget");
        execution_=next;
    }
    void steps() const {std::cout<<(execution_.steps==UINT64_MAX?"off":std::to_string(execution_.steps))<<'\n';}
    void steps(std::string_view value) {execution_.steps=session_steps(value);}
    void modules() const {
        if (library_.namespaces) for (const auto& [name,_]:library_.namespaces->modules)
            if (name!="<repl>") std::cout<<name<<'\n';
    }
    void mode(bool jit) {if (!jit) evict();jit_=jit;}
    void mode() const {std::cout<<(jit_?"jit":"interpret")<<'\n';}
    void stats() const {
        std::cout<<"jit="<<compiled_<<" interpret="<<interpreted_
                 <<" identity_fallbacks="<<identity_fallbacks_
                 <<" peak_mapped_bytes="<<peak_mapped_<<" hits="<<hits_
                 <<" cached_bytes="<<(last_?last_->program.memory().charged_bytes:0);
        if (!code_.modules.empty()) std::cout<<" callable_modules="<<code_.modules.size();
        std::cout<<'\n';
    }
    void vars() const {
        for (const auto& binding:bindings_)
            std::cout<<(binding.mutable_binding?"var ":"val ")<<binding.name<<": "
                     <<binding.description(library_)<<'\n';
    }
    static bool drop_command(std::string_view line) {
        return line==":drop" || line.starts_with(":drop ") || line.starts_with(":drop\t");
    }
    static void drop_names(std::string_view command,auto visit) {
        auto start=command.find_first_not_of(" \t",5);
        while (start!=command.npos) {
            auto end=command.find_first_of(" \t",start);
            visit(command.substr(start,end-start),start);
            start=command.find_first_not_of(" \t",end);
        }
    }
    void drop(std::string_view command,const std::string& file) {
        std::set<std::string_view> removed;
        drop_names(command,[&](std::string_view name,std::size_t start) {
            Span site{file,start,start+name.size()};
            if (std::none_of(bindings_.begin(),bindings_.end(),[&](const auto& b){return b.name==name;}))
                throw Diagnostic("E_NAME","unknown saved variable in :drop; use :vars to list variables",site);
            if (!removed.insert(name).second)
                throw Diagnostic("E_REPL_COMMAND","duplicate variable in :drop",site);
        });
        if (removed.empty()) throw Diagnostic("E_REPL_COMMAND","expected one or more variable names after :drop");
        // Validate the entire command before invalidating cached argument layouts.
        CellCodeRoots roots;
        for (const auto& b:bindings_) if (!removed.contains(b.name)) roots.retain(b.value);
        evict();
        std::erase_if(bindings_,[&](const auto& b){return removed.contains(b.name);});
        roots.prune(code_);
        prune_sources();
    }
    void reset() {
        evict();
        interpreted_=compiled_=identity_fallbacks_=hits_=peak_mapped_=0;
        compiler_.clear_cache();
        declarations_={};
        primitive_receivers_.clear();
        repl_types_={};
        imports_={};
        library_={};
        project_={};
        pending_project_.reset();
        cell_limits_.clear();
        bindings_.clear();
        code_={};
        sources_.clear();
        binding_sources_.clear();
    }
    enum class CellMode { Run, Reload, InspectType, InspectEffects };
    static bool single_expression(const frontend::CellInput& input) {
        const auto& body=input.program.script_body;
        return input.complete && input.imports.empty() && body.size()==1 &&
               body.front().kind==hir::StmtKind::Evaluate;
    }
    void replace(std::string_view command,const std::string& file,std::string& source) {
        source=command;
        if (command.find_first_not_of(" \t",8)==command.npos)
            throw Diagnostic("E_REPL_COMMAND","expected :replace name = expression");
        // Preserve the command's source offsets in diagnostics and saved code.
        auto declaration=source;
        declaration.replace(0,8,"val     ");
        auto cell=frontend::parse_cell(declaration,file,frontend::local_input);
        auto& program=cell.program;
        if (!cell.complete || !cell.imports.empty() || !program.functions.empty() ||
            !program.structures.empty() || !program.enums.empty() || !program.interfaces.empty() ||
            !program.method_groups.empty() || !program.aliases.empty() || !program.constants.empty() ||
            program.script_body.size()!=1 || program.script_body.front().kind!=hir::StmtKind::Val ||
            program.script_body.front().name.empty())
            throw Diagnostic("E_REPL_COMMAND","expected :replace name = expression",{file,0,source.size()});
        auto& stmt=program.script_body.front();
        auto saved=std::find_if(bindings_.begin(),bindings_.end(),[&](const auto& b){return b.name==stmt.name;});
        if (saved==bindings_.end())
            throw Diagnostic("E_NAME","unknown saved variable in :replace; use :vars to list variables",stmt.span);
        // Keep the original name visible to the initializer, including captures.
        // A declaration alone does not read the previous value. Use the
        // lexer index so literal text and comments cannot inflate the cell ABI.
        auto last=cell.identifiers.find(stmt.name);
        if (last!=cell.identifiers.end() && last->second==stmt.span.begin) cell.identifiers.erase(last);
        stmt.name="<replacement>";
        if (saved->mutable_binding) stmt.kind=hir::StmtKind::Var;
        execute(std::move(cell),file,source,CellMode::Run,{},saved-bindings_.begin());
    }
    void inspect(CellMode mode,std::string_view query,const std::string& file,std::string& source) {
        const std::string command=mode==CellMode::InspectType?":type":":effects";
        auto first=query.find_first_not_of(" \t");
        if (first==query.npos) throw Diagnostic("E_REPL_COMMAND","expected an expression after "+command);
        query.remove_prefix(first);
        auto found=std::find_if(bindings_.begin(),bindings_.end(),[&](const auto& b){return b.name==query;});
        if (found!=bindings_.end()) {
            std::cout<<(mode==CellMode::InspectType?found->description(library_):effects_str(0))<<'\n';
            return;
        }
        source=query;
        auto input=frontend::parse_cell(source,file,frontend::local_input);
        if (!single_expression(input))
            throw Diagnostic("E_REPL_COMMAND","expected a single complete expression after "+command,{file,0,source.size()});
        execute(std::move(input),file,source,mode);
    }
    // A core method can specialize a nested receiver, e.g.
    // Option[Result[T,E]]. Use the same bindings for completion and help.
    using CoreBindings=std::map<std::string,const Type*>;
    static bool core_receiver(const hir::MethodGroup& group,const Type& pattern,const Type& actual,
                              CoreBindings* bindings=nullptr) {
        for (const auto& param:group.generic_parameters)
            if (pattern.nominal==param.name) {
                if (bindings) bindings->emplace(param.name,&actual);
                return true;
            }
        if (pattern.nominal!=actual.nominal || pattern.type_arguments.size()!=actual.type_arguments.size()) return false;
        for (std::size_t i=0;i<pattern.type_arguments.size();++i)
            if (!core_receiver(group,pattern.type_arguments[i],actual.type_arguments[i],bindings)) return false;
        return true;
    }
    using Methods=std::map<std::string,const hir::Definition*,std::less<>>;
    // Type help can inspect an extension before a concrete receiver exists.
    // Resolve the target in its defining file, not through the user's alias.
    template<class Visit>
    void named_methods(std::string_view owner,const hir::Program& library,Visit visit) const {
        if (owner.empty()) return;
        for (const auto* program:{&declarations_,&library}) for (const auto& group:program->method_groups) {
            if (group.target.nominal.empty()) continue;
            auto target=program->namespaces?program->namespaces->lookup(group.target.nominal,group.span):group.target.nominal;
            if (target!=owner) continue;
            for (const auto& method:group.methods)
                visit(method,group.target);
        }
    }
    static bool instance_method(const hir::Definition& method) {
        return !method.parameters.empty() && method.parameters.front().name=="self";
    }
    template<class Visit>
    void primitive_methods(Visit visit) const {
        for (const auto& group:declarations_.method_groups) for (const auto& method:group.methods) {
            auto found=primitive_receivers_.find({method.span.file,method.span.begin});
            if (found!=primitive_receivers_.end()) visit(method,found->second);
        }
    }
    static std::string primitive_owner(const Type& type) {
        auto label=type.display();
        return label.substr(0,label.find('['));
    }
    template<class Visit>
    void type_methods(std::string_view owner,Visit visit) const {
        // Type help includes specialized extensions. Concrete values still
        // use core_receiver to reject methods on incompatible nested types.
        for (const auto& group:hir::core_methods_program().method_groups)
            if (group.target.nominal==owner)
                for (const auto& method:group.methods) visit(method,group.target);
        primitive_methods([&](const auto& method,const Type& type) {
            if (primitive_owner(type)==owner) visit(method,type);
        });
        named_methods(owner,library_,visit);
    }
    Methods methods(const Type& type,const hir::Program& library) const {
        Methods result;
        auto builtin=[&](std::initializer_list<const char*> names) {
            for (auto name:names) result.emplace(name,nullptr);
        };
        hir::builtin_method_names(type,builtin);
        for (const auto& group:hir::core_methods_program().method_groups) {
            if (!core_receiver(group,group.target,type)) continue;
            for (const auto& method:group.methods) result.emplace(method.name,&method);
        }
        if (hir::local_extension_target(type)) {
            primitive_methods([&](const auto& method,const Type& target) {
                if (target==type) result[method.name]=&method;
            });
        } else {
            named_methods(type.nominal,library,[&](const auto& method,const Type&) {
                if (instance_method(method)) result[method.name]=&method;
            });
        }
        return result;
    }
    const hir::StructureDefinition* structure_decl(std::string_view name) const {
        for (const auto* program:{&declarations_,&library_})
            for (const auto& def:program->structures) if (def.name==name) return &def;
        return nullptr;
    }
    const hir::FieldDefinition* public_field(std::string_view owner,std::string_view name) const {
        if (auto def=structure_decl(owner))
            for (const auto& field:def->fields) if (field.name==name && !field.module_only) return &field;
        return nullptr;
    }
    bool visible_field(const Type& type,std::string_view field) const {
        if (type.kind==TypeKind::Record) return true;
        if (type.kind!=TypeKind::Struct) return false;
        for (const auto& builtin:builtin_shapes())
            if (builtin.nominal==type.nominal) return true;
        return public_field(type.nominal,field)!=nullptr;
    }
    using TypeSink=std::function<void(const Type&,const hir::Program&)>;
    using MemberSink=std::function<void(std::string_view)>;
    void complete_receiver(std::string_view receiver,const std::vector<std::string>& locals,const MemberSink& add) {
        const std::string file="<repl:completion>";
        try {
            std::string source(receiver);
            auto input=frontend::parse_cell(source,file,frontend::local_input);
            if (!single_expression(input)) return;
            // Do not resolve an unfinished local declaration against a
            // shadowed value from an earlier cell.
            for (const auto& name:locals) if (input.identifiers.contains(name)) return;
            execute(std::move(input),file,source,CellMode::InspectType,[&](const Type& type,const hir::Program& library) {
                for (const auto& [name,_]:methods(type,library)) add(name);
                for (const auto& field:type.fields) if (visible_field(type,field)) add(field);
            });
        } catch (const Diagnostic&) {
            // Incomplete or ill-typed input is normal while editing.
            pending_project_.reset();
        }
    }
    struct BuiltinHelp {
        std::string_view label;
        Type type;
        std::set<std::string,std::less<>> members{};
        std::string_view owner() const {return label.substr(0,label.find('['));}
    };
    static const std::vector<BuiltinHelp>& builtin_help() {
        // The shapes select the same methods as concrete receivers. Only the
        // labels expose widths and lengths, which are symbolic in type help.
        static const auto groups=[] {
            auto item=Type::named("T");
            std::vector<BuiltinHelp> result{
                {"Text",Type::text()}, {"Bytes",Type::bytes()}, {"Char",Type::character()},
                {"List[T]",Type::list(item)}, {"Shared[T]",Type::shared(item)},
                {"Array[T, N]",Type::array(item,0)}, {"Array[UInt[8], N]",Type::array(Type::natural(8),0)},
                {"Int",Type::big_integer()}, {"Int[N]",Type::integer(64)},
                {"UInt[N]",Type::natural(64)}, {"Float[N]",Type::floating(64)},
                {"Range[T, S]",Type::named("Range")}, {"Enumerated[S]",Type::named("Enumerated")},
                {"SequenceCursor[S, T]",Type::named("SequenceCursor")},
                {"NumberedCursor[C, T]",Type::named("NumberedCursor")}
            };
            // More specific shapes contribute only their additional methods.
            std::map<std::string_view,std::set<std::string_view>> seen;
            for (auto& group:result) {
                auto& known=seen[group.owner()];
                hir::builtin_method_names(group.type,[&](std::initializer_list<const char*> names) {
                    for (auto name:names) if (known.insert(name).second) group.members.emplace(name);
                });
            }
            return result;
        }();
        return groups;
    }
    static const std::vector<Type>& builtin_shapes() {
        static const std::vector<Type> types={
            Type::process_output(),Type::pipeline_result().type_arguments.at(0),
            Type::pipeline_result().type_arguments.at(1),
            Type::file_error(),Type::console_error(),Type::process_error(),Type::process_status(),
            Type::conversion_error(),Type::construction_error(),Type::encoding_error(),
            Type::sequence_error(),Type::float_parse_error(),Type::integer_parse_error(),
            Type::option(Type::named("T")),Type::result(Type::named("T"),Type::named("E"))
        };
        return types;
    }
    void root_names(bool help,const MemberSink& add) const {
        for (const auto& b:bindings_) add(b.name);
        auto declarations=[](const hir::Program& program,const auto& emit) {
            for (const auto& f:program.functions) emit(f.name);
            for (const auto& d:program.constants) emit(d.name);
            for (const auto& d:program.aliases) emit(d.name);
            for (const auto& d:program.interfaces) emit(d.name);
            for (const auto& d:program.structures) emit(d.name);
            for (const auto& d:program.enums) emit(d.name);
        };
        declarations(declarations_,add);
        if (help && library_.namespaces) {
            const auto& scope=library_.namespaces->files.at("<repl>");
            for (const auto& [alias,_]:scope.qualifiers) add(alias);
            if (!scope.direct.empty()) {
                // Include only imports with a standalone help page.
                std::set<std::string_view> documented;
                declarations(library_,[&](std::string_view name) {documented.insert(name);});
                for (const auto& [alias,name]:scope.direct)
                    if (documented.contains(name)) add(alias);
            }
        } else {
            for (const auto& item:imports_.imports) add(item.local.text);
        }
        if (help) {
            add("range");
            for (const auto& type:builtin_shapes()) add(type.nominal);
            for (const auto& def:hir::core_iteration_program().interfaces) add(def.name);
            primitive_methods([&](const auto&,const Type& type) {add(primitive_owner(type));});
            for (const auto& group:builtin_help()) add(group.owner());
            for (const auto& group:hir::core_methods_program().method_groups) add(group.target.nominal);
        }
    }
    const hir::AliasDefinition* type_alias(std::string_view name) const {
        for (const auto* program:{&declarations_,&library_})
            for (const auto& decl:program->aliases) if (decl.name==name) return &decl;
        return nullptr;
    }
    const hir::InterfaceDefinition* interface_decl(std::string_view name) const {
        for (const auto* program:{&declarations_,&library_,&hir::core_iteration_program()})
            for (const auto& def:program->interfaces) if (def.name==name) return &def;
        return nullptr;
    }
    void type_member_names(std::string_view name,bool help,const MemberSink& add) const {
        if (auto decl=type_alias(name);decl && decl->distinct) add("try_create");
        if (help) {
            if (auto def=structure_decl(name))
                for (const auto& field:def->fields) if (!field.module_only) add(field.name);
            for (const auto& type:builtin_shapes()) if (type.nominal==name)
                for (const auto& member:type.fields) add(member);
            if (auto def=interface_decl(name)) {
                if (auto it=repl_types_.interfaces.find(name);it!=repl_types_.interfaces.end()) {
                    for (const auto& [member,_]:it->second) add(member);
                } else {
                    for (const auto& method:def->methods) add(method.name);
                }
                return;
            }
            if (auto alias=repl_types_.aliases.find(name);alias!=repl_types_.aliases.end()) {
                const auto& type=*alias->second;
                for (const auto& [member,_]:methods(type,library_)) add(member);
                for (const auto& field:type.fields)
                    if (type.kind==TypeKind::Enum || visible_field(type,field)) add(field);
                return;
            }
        }
        if (help) for (const auto& group:builtin_help()) if (group.owner()==name)
            for (const auto& member:group.members) add(member);
        type_methods(name,[&](const auto& method,const Type&) {
            if (help || !instance_method(method)) add(method.name);
        });
        for (const auto* program:{&declarations_,&library_})
            for (const auto& def:program->enums) if (def.name==name)
                for (const auto& variant:def.variants) add(variant.name);
    }
    // A help error must not parse or execute the receiver a second time.
    // Only consult the declarations available to completion in this scope.
    std::string help_hint(std::string_view query,std::string_view resolved) const {
        auto dot=query.find('.');
        if (dot==query.npos) {
            SpellingHint hint(query);
            root_names(true,[&](auto name) {hint.consider(name);});
            return hint.suffix();
        }
        auto split=resolved.rfind('.');
        if (split==resolved.npos) return {};
        auto member=resolved.substr(split+1);
        SpellingHint hint(member);
        bool known=false;
        type_member_names(resolved.substr(0,split),true,[&](auto name) {
            known=true;
            hint.consider(name);
        });
        if (known || dot!=query.rfind('.') || member.empty()) return hint.suffix();

        // For a misspelled type, require a unique correction that actually
        // documents this member. Do not guess both parts of a path.
        auto root=query.substr(0,dot);
        SpellingHint owner(root);
        root_names(true,[&](auto name) {
            if (name==root) known=true;
            owner.consider(name);
        });
        auto candidate=owner.suggestion();
        if (known || candidate.empty()) return {};
        auto spaces=library_.namespaces.get();
        if (spaces && spaces->files.at("<repl>").qualifiers.contains(candidate)) return {};
        auto type=spaces?spaces->lookup(candidate,{"<repl>",0,0}):std::string(candidate);
        bool valid=false;
        type_member_names(type,true,[&](auto name) {if (name==member) valid=true;});
        return valid?owner.suffix():std::string{};
    }
    Suggestions complete(std::string_view line) {
        constexpr std::string_view letters="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
        if (line.starts_with(":limits ")) {
            Suggestions result{std::string(line.substr(8)),{}};
            for (const auto& option:memory_options)
                if (option.name.starts_with(line.substr(8))) result.matches.emplace_back(option.name);
            return result;
        }
        if (line.starts_with(":type ")) line.remove_prefix(6);
        else if (line.starts_with(":effects ")) line.remove_prefix(9);
        auto start=line.find_last_not_of(letters)+1;
        auto prefix=line.substr(start);
        auto context=line.substr(0,start);
        std::set<std::string> matches;
        auto add=[&](std::string_view name) {
            if (name.starts_with(prefix) && !name.empty() && name.find_first_not_of(letters)==name.npos)
                matches.emplace(name);
        };
        auto many=[&](std::initializer_list<const char*> names) {for (auto name:names) add(name);};
        auto finish=[&] {return Suggestions{std::string(prefix),{matches.begin(),matches.end()}};};
        if (context==":") {
            many({"help","type","effects","mode","modules","reload","reset","quit","stats","steps","limits","complete","vars","drop","replace"});
            return finish();
        }
        if (context.starts_with(":replace ") && context.find_first_not_of(" \t",8)==context.npos) {
            for (const auto& b:bindings_) add(b.name);
            return finish();
        }
        if (drop_command(context) && context.size()>5) {
            if (context.back()!=' ' && context.back()!='\t') return finish();
            std::set<std::string_view> used;
            drop_names(context,[&](auto name,auto){used.insert(name);});
            for (const auto& b:bindings_) if (!used.contains(b.name)) add(b.name);
            return finish();
        }
        if (context==":mode ") {many({"jit","interpret"});return finish();}
        bool help=line.starts_with(":help ");
        std::vector<std::string> locals;
        std::vector<std::size_t> readers;
        std::string_view receiver;
        if (help) {context.remove_prefix(6);line.remove_prefix(6);}
        if (!frontend::completion_site(line,locals,readers,declarations_,&receiver)) return finish();
        auto attribute=context.substr(context.find_last_of('\n')+1);
        if (attribute.starts_with("@derive(")) {
            attribute.remove_prefix(8);
            auto first=attribute.find_first_not_of(" \t");
            if (first==attribute.npos) many({"Serialize","Deserialize","StrictDeserialize"});
            else {
                auto previous=attribute.substr(first);
                auto comma=previous.find(',');
                if (comma!=previous.npos && previous.find_first_not_of(" \t",comma+1)==previous.npos) {
                    auto trait=previous.substr(0,comma);
                    if (trait=="Serialize") many({"Deserialize","StrictDeserialize"});
                    if (trait=="Deserialize" || trait=="StrictDeserialize") add("Serialize");
                }
            }
            return finish();
        }
        if (context=="@" || context.ends_with("\n@")) {
            many({"noncopyable","resource","derive","entry","load"});
            return finish();
        }
        auto spaces=library_.namespaces.get();
        auto exports=[&](std::string_view module) {
            if (spaces) if (auto it=spaces->modules.find(module);it!=spaces->modules.end()) {
                for (const auto& [name,symbol]:it->second) if (symbol.exported) add(name);
                return;
            }
            for (const auto& name:SourceProject::standard_exports(module)) add(name);
        };
        if (context=="from " || context=="import ") {
            add("std");
            if (spaces) for (const auto& [name,_]:spaces->modules) add(name.substr(0,name.find('.')));
            return finish();
        }
        if (context=="from std." || context=="import std." || context=="from std import ") {
            for (auto& name:SourceProject::standard_modules()) add(name.substr(4));
            return finish();
        }
        if (context.starts_with("from ") && context.ends_with(" import ")) {
            exports(context.substr(5,context.size()-13));
            return finish();
        }
        if (context.ends_with('.')) {
            context.remove_suffix(1);
            auto first=context.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.")+1;
            auto path=context.substr(first);
            if (!receiver.empty() && (receiver!=path || (receiver.front()>='0' && receiver.front()<='9'))) {
                complete_receiver(receiver,locals,add);
                return finish();
            }
            auto root=path.substr(0,path.find('.'));
            for (auto it=readers.rbegin();it!=readers.rend();++it) {
                if (root!=locals[*it]) continue;
                if (path==root && std::find(locals.begin()+*it+1,locals.end(),root)==locals.end())
                    add("next");
                return finish();
            }
            for (const auto& b:bindings_) if (root==b.name) {
                if (b.alias) return finish();
                const Type* type=&b.value.type;
                while (path.find('.')!=path.npos) {
                    path.remove_prefix(path.find('.')+1);
                    auto field=path.substr(0,path.find('.'));
                    if (!visible_field(*type,field)) return finish();
                    auto pos=std::find(type->fields.begin(),type->fields.end(),field);
                    if (pos==type->fields.end()) return finish();
                    type=&type->elements.at(pos-type->fields.begin());
                }
                for (const auto& [name,_]:methods(*type,library_)) add(name);
                for (const auto& field:type->fields) if (visible_field(*type,field)) add(field);
                return finish();
            }
            if (spaces) {
                const auto& scope=spaces->files.at("<repl>");
                if (auto it=scope.qualifiers.find(path);it!=scope.qualifiers.end()) {
                    exports(it->second);
                    return finish();
                }
            }
            if (!help) for (const auto& type:builtin_shapes()) if (path==type.nominal && type.kind==TypeKind::Enum && type.type_arguments.empty())
                for (const auto& variant:type.fields) add(variant);
            if (path=="console" || path=="stdout" || path=="stderr") many({"write","write_line","write_bytes"});
            if (path=="stdin") many({"chunks","lines","text_chunks"});
            if (path=="files") many({"append_bytes","replace_bytes","chunks","lines","text_chunks","read_at","read_text","read_bytes","write_text","write_bytes"});
            if (path=="process") many({"capture","pipeline"});
            // Resolve qualified names and aliases with the same export checks
            // as :help. Incomplete paths should produce no suggestions.
            if (!path.empty()) {
                try {
                    auto name=spaces?spaces->lookup(path,{"<repl>",0,0}):std::string(path);
                    type_member_names(name,help,add);
                } catch (const Diagnostic& error) {
                    if (error.code!="E_IMPORT" && error.code!="E_VISIBILITY") throw;
                }
            }
            return finish();
        }
        for (const auto& name:locals) add(name);
        root_names(help,add);
        if (!help) {
            for (const auto& type:builtin_shapes()) add(type.nominal);
            many({"val","var","function","return","if","else","elif","while","for","in","match","case",
                  "do","with","defer","assert","ignore","struct","enum","interface","extend","impl","type",
                  "from","import","as","true","false","and","or","not","pass","break","continue",
                  "Int","UInt","Bool","Text","Bytes","Char","Float","Unit","List","Array","Shared","Reader","Option",
                  "Result","Some","None","Ok","Err","console","files","stdin","stdout","stderr","process","range","Range","enumerate","Enumerated","SequenceCursor","NumberedCursor","Iterator","Iterable","Input","Context","FallibleContext"});
        }
        return finish();
    }
    std::string_view declaration_source(const Span& site) const {
        auto source=site.file=="<core:methods>"?hir::core_methods_source():
            (pending_project_?*pending_project_:project_).source(site.file);
        if (source.empty()) source=sources_.at(site.file);
        return source;
    }
    void describe(const hir::Definition& def) const {
        std::cout<<frontend::describe_function(declaration_source(def.span),def)<<'\n';
    }
    static std::string builtin_usage(const Type& type,std::string_view member) {
        if (member=="iter" && (type.nominal=="Range" || type.nominal=="SequenceCursor" || type.nominal=="NumberedCursor"))
            return "() returns this cursor at its current position.";
        if (member=="iter") return "() returns a fresh cursor over this value.";
        if (member=="next") return "() returns Some((item, rest)) or None.";
        if (member=="get" && type.is_shared()) return "() -> "+type.elements.front().display();
        if (member=="get") return "(index) -> "+Type::option(type.sequence_element()).display();
        if (member=="try_slice") return "(start, stop[, step]) -> "+Type::slice_result(type.slice_type()).display();
        if (member=="read_le_at" || member=="read_be_at") return "::[T](offset: UInt[64]) -> Option[T]\nReads a fixed-width integer or Float at a byte offset. Returns None for missing bytes or invalid padding.";
        if (member=="read_le" || member=="read_be") return "::[T]() -> Option[T]\nRequires a fixed-width integer or Float, exact length and canonical padding.";
        if (member=="to_bytes" || member=="to_le_bytes" || member=="to_be_bytes") return "() -> Bytes";
        if (member=="to_array") return "(N) -> Option[Array["+type.sequence_element().display()+", N]]\nOmit N when the expected Option fixes the array length. An explicit N must be constant. Returns None if the length differs.";
        if (member=="remove_at") return "(index) -> "+type.sequence_element().display()+"\nRemoves and returns the element at an existing index. Requires a mutable list.";
        if (member=="insert") return "(index, value: "+type.sequence_element().display()+") -> Unit\nRequires a mutable list. The index must be between zero and length(), inclusive.";
        if (member=="append") return "(value: "+type.sequence_element().display()+") -> Unit\nRequires a mutable list.";
        if (member=="length" || member=="byte_length" || member=="scalar_length") return "() -> UInt[64]";
        if (member=="is_empty") return "() -> Bool";
        if (member=="split_once" || member=="rsplit_once")
            return "(separator: "+type.display()+") -> Option[("+type.display()+", "+type.display()+")]\nSplit at the "+
                (member=="split_once"?"first":"last")+" match. Empty or absent separator gives None.";
        if (type==Type::bytes() && member=="contains") return "(part: Bytes) -> Bool\nExact byte match. An empty pattern always matches.";
        if (type.is_text() && member=="contains") return "(part: Text) -> Bool\nExact substring match. Empty text always matches.";
        if (member=="starts_with" || member=="ends_with")
            return std::string(member=="starts_with"?"(prefix":"(suffix")+": "+type.display()+") -> Bool\nExact match. "+
                (type.is_text()?"Empty text always matches.":"An empty pattern always matches.");
        if (member=="strip_prefix" || member=="strip_suffix")
            return std::string(member=="strip_prefix"?"(prefix":"(suffix")+": "+type.display()+") -> Option["+type.display()+"]\nRemove one exact match. None if absent.";
        if (member=="ascii_lower") return "() -> Text\nLowercase ASCII A-Z only. Other characters are unchanged.";
        if (member=="eq_ignore_ascii_case" && type==Type::bytes()) return "(other: Bytes[, start: UInt[64], stop: UInt[64]]) -> Bool\nCompare ignoring ASCII letter case only. Invalid ranges give false.";
        if (member=="eq_ignore_ascii_case") return "(other: "+type.display()+") -> Bool\nCompare ignoring ASCII letter case only.";
        if (member=="trim") return "() -> Text\nRemove leading and trailing Unicode whitespace.";
        if (member=="find_byte_offset") return "(pattern: Text[, start: UInt[64]]) -> Option[UInt[64]]\nFirst UTF-8 byte offset at or after start. Invalid boundaries give None.";
        if (member=="rfind_byte_offset") return "(pattern: Text[, stop: UInt[64]]) -> Option[UInt[64]]\nLast UTF-8 byte offset of a match entirely before stop. Invalid boundaries give None.";
        if (member=="slice_bytes") return "(start: UInt[64], stop: UInt[64]) -> Option[Text]\nHalf-open UTF-8 byte range. Returns None for invalid bounds or incomplete scalars.";
        if (member=="trim_byte_range") return "() -> (UInt[64], UInt[64])\nHalf-open UTF-8 byte range after trimming Unicode whitespace.";
        if (member=="prev_field_byte_range") return "(end: UInt[64]) -> Option[(UInt[64], UInt[64])]\nSkip Unicode whitespace backwards before end and return the previous half-open UTF-8 byte range. None if no field or invalid boundary.";
        if (member=="next_field_byte_range") return "(start: UInt[64]) -> Option[(UInt[64], UInt[64])]\nSkip Unicode whitespace and return the next half-open UTF-8 byte range. None at end or inside a scalar.";
        if (member=="encode_utf8") return "() -> Bytes";
        if (member=="decode_utf8") return "() -> "+Type::decode_result().display();
        if (member=="parse_int" && type==Type::bytes()) return "::[T]([max_bytes: UInt[64]]) -> Result[T, IntegerParseError]\nASCII decimal Int[N] or UInt[N] with an optional sign. No UTF-8 decoding.";
        if (member=="parse_int") return "::[T]([max_bytes: UInt[64]]) -> Result[T, IntegerParseError]\nDecimal Int[N] or UInt[N] with an optional sign.";
        if (member=="parse_float" && type==Type::bytes()) return "::[F]([max_bytes: UInt[64]]) -> Result[F, FloatParseError]\nASCII Float[32] or Float[64]. No UTF-8 decoding.";
        if (member=="parse_float") return "::[F]([max_bytes: UInt[64]]) -> Result[F, FloatParseError]";
        if (member=="try_as") return "::[T]() -> Result[T, ConversionError]";
        if (member=="count_byte") return "(byte: UInt[8]) -> UInt[64]";
        if (member=="join") return "(parts: List["+type.display()+"]) -> "+type.display();
        if (member=="rfind") return "(pattern: Bytes[, stop: UInt[64]]) -> Option[UInt[64]]\nBytes.rfind(pattern: Bytes, start: UInt[64], stop: UInt[64]) -> Option[UInt[64]]\nLast complete match in [start, stop). Defaults to the whole input.";
        if (member=="find") return "(pattern: Bytes[, start: UInt[64]]) -> Option[UInt[64]]\nBytes.find(pattern: Bytes, start: UInt[64], stop: UInt[64]) -> Option[UInt[64]]";
        if (member=="skip_any") return "(values: Bytes[, start: UInt[64][, stop: UInt[64]]]) -> UInt[64]\nFirst byte outside values in [start, stop), or stop capped at the byte length.";
        if (member=="find_any") return "(values: Bytes[, start: UInt[64][, stop: UInt[64]]]) -> Option[UInt[64]]\nFirst matching byte in [start, stop). Invalid ranges give None.";
        if (member=="code_point") return "() -> UInt[32]";
        if (member=="to_text") return "() -> Text";
        return " (builtin)";
    }
    void describe_docs(const Span& site) const {
        auto docs=frontend::documentation(declaration_source(site),site.begin);
        if (!docs.empty()) std::cout<<docs<<'\n';
    }
    static void describe_variant(const Type& type,std::size_t tag) {
        std::cout<<type.fields[tag];
        const auto& names=type.variant_fields.at(tag);
        for (std::size_t i=0;i<names.size();++i)
            std::cout<<(i?", ":"(")<<names[i]<<": "<<type.elements.at(tag).elements.at(i).display();
        if (!names.empty()) std::cout<<")";
        std::cout<<'\n';
    }
    void describe_value(const Type& type,const hir::Program& library,std::string_view member) const {
        auto available=methods(type,library);
        if (member.empty()) {
            std::cout<<type.display()<<'\n';
            for (const auto& [name,_]:available) std::cout<<"  "<<name<<'\n';
            return;
        }
        if (auto it=available.find(member);it!=available.end()) {
            if (it->second) {
                describe(*it->second);
                if (it->second->span.file=="<core:methods>") {
                    for (const auto& group:hir::core_methods_program().method_groups) {
                        if (std::none_of(group.methods.begin(),group.methods.end(),
                                         [&](const auto& m){return &m==it->second;})) continue;
                        CoreBindings bindings;
                        if (!core_receiver(group,group.target,type,&bindings)) break;
                        bool first=true;
                        for (const auto& param:group.generic_parameters) {
                            auto found=bindings.find(param.name);
                            if (found==bindings.end()) continue;
                            std::cout<<(first?"":", ")<<param.name<<" = "<<found->second->display();
                            first=false;
                        }
                        std::cout<<'\n';
                        break;
                    }
                }
                return;
            }
            std::cout<<type.display()<<"."<<member<<builtin_usage(type,member)<<'\n';
            return;
        }
        if (type.kind==TypeKind::Enum) {
            for (std::size_t i=0;i<type.fields.size();++i) if (type.fields[i]==member) {
                describe_variant(type,i);
                for (const auto* program:{&declarations_,&library_})
                    for (const auto& def:program->enums) if (def.name==type.nominal)
                        for (const auto& item:def.variants) if (item.name==member) describe_docs(item.span);
                return;
            }
        }
        if (visible_field(type,member)) {
            auto field=std::find(type.fields.begin(),type.fields.end(),member);
            if (field!=type.fields.end()) {
                auto decl=public_field(type.nominal,member);
                if (decl && decl->mutable_field) std::cout<<"var ";
                std::cout<<member<<": "<<type.elements.at(field-type.fields.begin()).display()<<'\n';
                if (decl) describe_docs(decl->span);
                return;
            }
        }
        SpellingHint hint(member);
        for (const auto& [name,_]:available) hint.consider(name);
        for (const auto& field:type.fields)
            if (hint.accepts(field) && (type.kind==TypeKind::Enum || visible_field(type,field))) hint.consider(field);
        throw Diagnostic("E_NAME","no public member '"+std::string(member)+"' on "+type.display()+hint.suffix());
    }
    bool describe_requirements(const hir::InterfaceDefinition& def,std::string_view member={}) const {
        bool found=false;
        auto show=[&](std::string_view name,const hir::Signature& sig,std::optional<EffectMask> effects,const Span* site) {
            if (!member.empty() && member!=name) return;
            found=true;
            auto display=[&](const Type& type) {return hir::interface_help_type(type,def);};
            std::string line=member.empty()?"  function ":"function ";
            line+=name;
            line+='(';
            for (std::size_t i=0;i<sig.parameters.size();++i) {
                if (i) line+=", ";
                switch (sig.mode(i)) {
                case ParameterMode::Value:break;
                case ParameterMode::Borrow:line+="borrow ";break;
                case ParameterMode::Inout:line+="inout ";break;
                case ParameterMode::Take:line+="take ";break;
                case ParameterMode::Share:line+="share ";break;
                }
                line+=sig.names.at(i)+": "+display(sig.parameters[i]);
            }
            line+=") -> "+display(sig.result);
            if (effects) line+=" effects "+effects_str(*effects);
            if (site && !member.empty()) {
                auto source=declaration_source(*site);
                if (!sig.preconditions.empty() || !sig.postconditions.empty())
                    line=frontend::describe_requirement(source,*site,line);
                else if (auto docs=frontend::documentation(source,site->begin);!docs.empty())
                    line+='\n'+docs;
            }
            std::cout<<line<<'\n';
        };
        if (auto it=repl_types_.interfaces.find(def.name);it!=repl_types_.interfaces.end()) {
            for (const auto& [name,requirement]:it->second)
                show(name,*requirement.schema,requirement.effects,&requirement.site);
        } else {
            // Core interfaces are available before the first compiled cell.
            for (const auto& method:def.methods) {
                hir::Signature sig;
                sig.result=method.result;
                for (const auto& param:method.parameters) {
                    sig.parameters.push_back(param.type);
                    sig.names.push_back(param.name);
                    sig.modes.push_back(param.mode);
                }
                show(method.name,sig,method.effect_upper,nullptr);
            }
        }
        return found;
    }
    void help(std::string_view query,const std::string& file,std::string& source) {
        constexpr std::string_view letters="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
        if (query.empty() || (query.find("::")!=query.npos &&
            query.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:")==query.npos))
            throw Diagnostic("E_REPL_COMMAND","expected a name or expression after :help");
        const auto dot=query.find('.');
        const auto root=query.substr(0,dot);
        auto binding=std::find_if(bindings_.begin(),bindings_.end(),[&](const auto& b){return b.name==root;});
        const auto* spaces=library_.namespaces.get();
        // Internal module identities must never reach namespace lookup.
        // Complex receivers go through the ordinary source parser instead.
        auto simple=query.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.")==query.npos;
        if (!simple || (binding!=bindings_.end() && query.rfind('.')!=dot) ||
            (query.front()>='0' && query.front()<='9')) {
            std::vector<std::string> locals;
            std::vector<std::size_t> readers;
            std::string_view receiver,member;
            if (frontend::completion_site(query,locals,readers,declarations_,&receiver) &&
                !receiver.empty() && receiver.data()==query.data()) {
                member=query.substr(receiver.size()+1);
                if (member.find_first_not_of(letters)!=member.npos) member={};
            }
            source=member.empty()?query:receiver;
            auto input=frontend::parse_cell(source,file,frontend::local_input);
            if (!single_expression(input))
                throw Diagnostic("E_REPL_COMMAND","expected a name or expression after :help");
            execute(std::move(input),file,source,CellMode::InspectType,[&](const Type& type,const hir::Program& library) {
                describe_value(type,library,member);
            });
            return;
        }
        if (binding!=bindings_.end()) {
            if (binding->alias) {
                if (dot!=query.npos) throw Diagnostic("E_NAME","generic function has no member '"+std::string(query.substr(dot+1))+"'");
                if (auto local=binding->declaration(declarations_)) return describe(*local);
                if (auto imported=binding->declaration(library_)) return describe(*imported);
                std::cout<<"val "<<binding->name<<" = "<<binding->description(library_)<<'\n';
                return;
            }
            describe_value(binding->value.type,library_,dot==query.npos?std::string_view{}:query.substr(dot+1));
            return;
        } else {
            if (spaces && dot==query.npos) {
                const auto& qualifiers=spaces->files.at("<repl>").qualifiers;
                if (auto module=qualifiers.find(root);module!=qualifiers.end()) {
                    for (const auto& [name,symbol]:spaces->modules.at(module->second))
                        if (symbol.exported) std::cout<<name<<'\n';
                    return;
                }
            }
            auto name=spaces?spaces->lookup(query,{"<repl>",0,0}):std::string(query);
            auto header=[&](std::string_view kind,const auto& def) {
                std::cout<<kind<<" "<<query;
                for (std::size_t i=0;i<def.generic_parameters.size();++i)
                    std::cout<<(i?", ":"[")<<def.generic_parameters[i].name;
                if (!def.generic_parameters.empty()) std::cout<<"]";
                std::cout<<":\n";
            };
            auto variant=[](const hir::VariantDefinition& item) {
                std::cout<<item.name;
                for (std::size_t i=0;i<item.fields.size();++i) {
                    const auto& field=item.fields[i];
                    std::cout<<(i?", ":"(")<<field.name<<": "<<field.type.display();
                }
                if (!item.fields.empty()) std::cout<<")";
                std::cout<<'\n';
            };
            if (auto def=interface_decl(name)) {
                header("interface",*def);
                describe_requirements(*def);
                if (repl_types_.interfaces.contains(name)) describe_docs(def->span);
                return;
            }
            if (auto alias=type_alias(name)) {
                std::cout<<frontend::describe_alias(declaration_source(alias->span),*alias)<<'\n';
                return;
            }
            for (const auto* program:{&declarations_,&library_}) {
                for (const auto& def:program->constants) if (def.name==name) {
                    std::cout<<frontend::describe_constant(declaration_source(def.span),def)<<'\n';
                    return;
                }
                for (const auto& def:program->functions) if (def.name==name) return describe(def);
                for (const auto& def:program->structures) if (def.name==name) {
                    header("struct",def);
                    for (const auto& field:def.fields) if (!field.module_only)
                        std::cout<<"  "<<(field.mutable_field?"var ":"")<<field.name<<": "<<field.type.display()<<'\n';
                    describe_docs(def.span);
                    return;
                }
                for (const auto& def:program->enums) {
                    if (def.name==name) {
                        header("enum",def);
                        for (const auto& item:def.variants) {
                            std::cout<<"  ";
                            variant(item);
                        }
                        describe_docs(def.span);
                        return;
                    }
                    if (name.starts_with(def.name+".")) {
                        auto selected=std::string_view(name).substr(def.name.size()+1);
                        for (const auto& item:def.variants) if (item.name==selected) {
                            variant(item);
                            return describe_docs(item.span);
                        }
                    }
                }
            }
            if (dot==query.npos) {
                bool found=false;
                for (const auto& type:builtin_shapes()) if (type.nominal==name) {
                    if (type.kind==TypeKind::Struct) {
                        std::cout<<"struct "<<type.display()<<":\n";
                        for (std::size_t i=0;i<type.fields.size();++i)
                            std::cout<<"  "<<type.fields[i]<<": "<<type.elements[i].display()<<'\n';
                        return;
                    }
                    std::cout<<"enum "<<type.display()<<":\n";
                    for (std::size_t i=0;i<type.fields.size();++i) {
                        std::cout<<"  ";
                        describe_variant(type,i);
                    }
                    found=true;
                }
                std::map<std::string,std::set<std::string,std::less<>>> groups;
                for (const auto& group:builtin_help()) if (group.owner()==name)
                    groups.emplace(group.label,group.members);
                primitive_methods([&](const auto& method,const Type& type) {
                    if (primitive_owner(type)==name) groups[type.display()].insert(method.name);
                });
                for (const auto& [label,members]:groups) {
                    std::cout<<label<<'\n';
                    for (const auto& member:members) std::cout<<"  "<<member<<'\n';
                    found=true;
                }
                for (const auto& group:hir::core_methods_program().method_groups) {
                    if (group.target.nominal!=name) continue;
                    std::cout<<group.target.display()<<'\n';
                    for (const auto& method:group.methods) std::cout<<"  "<<method.name<<'\n';
                    found=true;
                }
                if (found) return;
            } else {
                auto split=name.rfind('.');
                if (split!=name.npos) {
                    auto owner=std::string_view(name).substr(0,split);
                    auto member=std::string_view(name).substr(split+1);
                    bool found=false;
                    for (const auto& type:builtin_shapes()) if (type.nominal==owner) {
                        if (type.kind==TypeKind::Struct) return describe_value(type,library_,member);
                        for (std::size_t i=0;i<type.fields.size();++i)
                            if (type.fields[i]==member) return describe_variant(type,i);
                    }
                    if (auto def=interface_decl(owner);def && !member.empty() && describe_requirements(*def,member))
                        return;
                    if (auto alias=repl_types_.aliases.find(owner);alias!=repl_types_.aliases.end() && !member.empty()) {
                        auto decl=type_alias(owner);
                        if (decl && !decl->generic_parameters.empty())
                            return describe_value(hir::alias_help_type(*alias->second,*decl),library_,member);
                        return describe_value(*alias->second,library_,member);
                    }
                    if (auto decl=type_alias(owner);decl && decl->distinct && member=="try_create") {
                        auto label=std::string(query.substr(0,query.rfind('.')));
                        for (std::size_t i=0;i<decl->generic_parameters.size();++i)
                            label+=(i?", ":"[")+decl->generic_parameters[i].name;
                        if (!decl->generic_parameters.empty()) label+="]";
                        std::cout<<query<<"(value: "<<decl->underlying.display()<<") -> Result["<<label<<", ConstructionError]\n";
                        if (decl->constraint) std::cout<<"Returns Err(ConstructionError.ConstraintViolation) if the constraint fails.\n";
                        return;
                    }
                    for (const auto& group:builtin_help()) if (group.owner()==owner && group.members.contains(member)) {
                        std::cout<<group.label<<"."<<member<<builtin_usage(group.type,member)<<'\n';
                        return;
                    }
                    type_methods(owner,[&](const auto& method,const Type& target) {
                        if (method.name!=member) return;
                        describe(method);
                        if (!target.type_arguments.empty() || hir::local_extension_target(target))
                            std::cout<<"Self = "<<target.display()<<'\n';
                        found=true;
                    });
                    if (found) return;
                    if (auto field=public_field(owner,member)) {
                        std::cout<<(field->mutable_field?"var ":"")<<member<<": "<<field->type.display()<<'\n';
                        return describe_docs(field->span);
                    }
                }
            }
            if (name=="range") {
                std::cout<<"range(stop) or range(stop, step = stride)\n"
                           "range(start, stop) or range(start, stop, step)\n"
                           "Lazy integer range. The start defaults to 0 and stop is excluded.\n"
                           "The step defaults to 1. Negative steps count down. A zero step is invalid.\n";
                return;
            }
            throw Diagnostic("E_NAME","no REPL documentation for '"+std::string(query)+"'"+help_hint(query,name));
        }
    }
    void validate_prefix(const hir::Program& prefix) const {
        std::map<std::string,Span> names;
        for (const auto& binding:bindings_) names.emplace(binding.name,binding.span);
        hir::validate_cell_prefix(prefix,std::move(names));
    }
    void diagnostic(const Diagnostic& error,std::string_view file,std::string_view source) {
        const auto& project=pending_project_?*pending_project_:project_;
        auto show=[&](const Span& span,std::string_view label) {
            if (auto old=sources_.find(span.file);old!=sources_.end()) location(span,old->first,old->second,label);
            else if (auto saved=code_.sources.find(span.file);saved!=code_.sources.end())
                location(span,span.file,*saved->second.bytes,label);
            else if (auto found=project.sources().find(span.file);found!=project.sources().end())
                location(span,span.file,found->second,label);
            else location(span,file,source,label);
        };
        show_error_heading(error);
        show(error.span,"here");
        show_related(error,execution_.trace_calls,show);
        // A local shadow, import or declaration cannot be removed with :drop.
        // Match the exact declaration retained by this session, not its spelling.
        for (const auto& note:error.related) {
            if (note.kind!=RelatedSpan::Kind::BindingConflict) continue;
            auto saved=std::find_if(bindings_.begin(),bindings_.end(),
                [&](const Binding& b){return b.span==note.span;});
            if (saved==bindings_.end()) continue;
            if (saved->mutable_binding)
                std::cerr<<"  hint: update the saved var with '"<<saved->name
                         <<" = ...' using a value of the same type, or choose another name.\n";
            else
                std::cerr<<"  hint: choose another name or use ':replace "<<saved->name
                         <<" = ...' to replace the saved val after successful evaluation.\n";
            break;
        }
        pending_project_.reset();
    }
    void execute(frontend::CellInput cell_input,const std::string& file,const std::string& source,CellMode mode=CellMode::Run,const TypeSink& inspect_type={},
                 std::optional<std::size_t> replacement={}) {
        const bool reload=mode==CellMode::Reload;
        auto& input=cell_input.program;
        auto candidate=declarations_;
        SourceProject::prepare_cell_imports(cell_input.imports,imports_.imports);
        const bool changed=reload || !cell_input.imports.empty() || (cell_input.map_literal && !imports_.map_literal);
        frontend::SourceUnit imports;
        hir::Program updated_library;
        if (changed) {
            imports=imports_;
            if (!imports.map_literal) imports.map_literal=cell_input.map_literal;
            imports.imports.insert(imports.imports.end(),cell_input.imports.begin(),cell_input.imports.end());
            updated_library=pending_project_.emplace().load_imports(imports,reload?nullptr:&project_,import_root_);
            if (reload && pending_project_->same_sources(project_)) {
                pending_project_.reset();
                return;
            }
        }
        const auto& library=changed?updated_library:library_;
        bool new_declarations=false;
        auto append=[&](auto& target,auto& incoming) {
            if (incoming.empty()) return;
            new_declarations=true;
            target.insert(target.end(),std::make_move_iterator(incoming.begin()),std::make_move_iterator(incoming.end()));
        };
        append(candidate.functions,input.functions);
        append(candidate.structures,input.structures);
        append(candidate.enums,input.enums);
        append(candidate.interfaces,input.interfaces);
        append(candidate.method_groups,input.method_groups);
        append(candidate.aliases,input.aliases);
        for (const auto& decl:input.constants)
            for (const auto& binding:bindings_) if (binding.name==decl.name)
                throw Diagnostic("E_NAME","constant conflicts with binding '"+decl.name+"'",decl.span,
                                 {{"existing binding",binding.span}});
        append(candidate.constants,input.constants);
        // A temporary script expression must not turn a cell into a retained declaration.
        candidate.array_lengths.insert(candidate.array_lengths.end(),
            std::make_move_iterator(input.array_lengths.begin()),std::make_move_iterator(input.array_lengths.end()));
        if (!new_declarations && !input.script_span && !changed) return;

        if (library.namespaces) {
            auto spaces=std::make_shared<hir::SourceNamespaces>(*library.namespaces);
            spaces->interactive=std::move(spaces->files.at("<repl>"));
            spaces->files.erase("<repl>");
            spaces->interactive.module.clear();
            const auto& active=(changed?imports:imports_).imports;
            spaces->cell_limits=cell_limits_;
            spaces->cell_limits.emplace(file,active.size());
            std::map<std::string,Span> aliases;
            for (std::size_t i=0;i<active.size();++i) {
                aliases.emplace(active[i].local.text,active[i].local.span);
                spaces->import_positions.emplace(active[i].local.text,i);
            }
            candidate.namespaces=std::move(spaces);
            auto check=[&](const auto& declarations) {
                for (const auto& decl:declarations) if (auto it=aliases.find(decl.name);it!=aliases.end())
                    throw Diagnostic("E_NAME","REPL import conflicts with '"+decl.name+"'",it->second,
                                     {{"existing binding or declaration",decl.span}});
            };
            check(bindings_);check(candidate.functions);check(candidate.structures);
            check(candidate.enums);check(candidate.interfaces);check(candidate.aliases);check(candidate.constants);
            hir::validate_cell_prefix(input,std::move(aliases));
        }

        std::vector<Value> arguments;
        std::vector<std::size_t> selected;
        // On reload, validate all retained generic targets before publishing
        // imports. This synthetic cell is checked but never executed.
        const bool validate_aliases=reload && std::any_of(bindings_.begin(),bindings_.end(),
            [](const Binding& b){return bool(b.alias);});
        if (input.script_span || validate_aliases) {
            hir::Definition cell{std::string(cell_function_name),{},Type::unit(),std::move(input.script_body),
                                 input.script_span.value_or(Span{file,0,0})};
            cell.cell_mutability.emplace();
            for (std::size_t i=0;i<bindings_.size();++i) {
                const auto& binding=bindings_[i];
                if (!validate_aliases && cell_input.indexed && !cell_input.identifiers.contains(binding.name)) continue;
                if (binding.alias) {
                    cell.cell_aliases.push_back(*binding.alias);
                    continue;
                }
                if (!input.script_span) continue;
                selected.push_back(i);
                cell.parameters.push_back({binding.name,binding.value.type,binding.span});
                cell.cell_mutability->push_back(binding.mutable_binding);
                if (mode==CellMode::Run) arguments.push_back(binding.value);
            }
            candidate.functions.push_back(std::move(cell));
        }
        PrimitiveReceivers owners;
        hir::ReplTypes next_types;
        auto* record=new_declarations || changed?&owners:nullptr;
        auto compile=[&] {
            if (!library.namespaces) return compiler_.compile(candidate,{},record,record?&next_types:nullptr);
            auto combined=candidate;
            auto include=[](auto& target,const auto& additions) {
                target.insert(target.end(),additions.begin(),additions.end());
            };
            include(combined.functions,library.functions);
            include(combined.structures,library.structures);
            include(combined.enums,library.enums);
            include(combined.interfaces,library.interfaces);
            include(combined.method_groups,library.method_groups);
            include(combined.aliases,library.aliases);
            include(combined.constants,library.constants);
            include(combined.array_lengths,library.array_lengths);
            std::vector<hir::Parameter> retained;
            if (reload) for (const auto& binding:bindings_) {
                if (binding.alias) {
                    for (const auto& type:binding.alias->prefix)
                        retained.push_back({binding.name,type,binding.span});
                } else retained.push_back({binding.name,binding.value.type,binding.span});
            }
            return compiler_.compile(combined,retained,record,record?&next_types:nullptr);
        };
        auto compiled=[&] {
            try {
                return compile();
            } catch (const UnknownCellBinding& error) {
                auto hint=error.hint;
                for (const auto& binding:bindings_)
                    if (!binding.alias) hint.consider(binding.name);
                throw Diagnostic(error.code,std::string(error.what())+hint.suffix(),error.span,error.related);
            }
        }();
        if (mode==CellMode::InspectEffects) {
            auto effects=compiled.module.function(cell_function_name).inferred_effects;
            for (const auto& binding:compiled.cell_bindings)
                if (binding.cell_write) effects|=effect_mutate;
            pending_project_.reset();
            std::cout<<effects_str(effects)<<'\n';
            return;
        }
        if (mode==CellMode::InspectType) {
            // A cell returns (display, retained bindings...), wrapped in
            // Result only when the expression itself propagates an error.
            const auto& result=compiled.module.function(cell_function_name).result;
            const auto& snapshot=result.is_result()?result.type_arguments.at(0):result;
            if (!snapshot.is_tuple() || snapshot.elements.empty())
                throw Diagnostic("E_INTERNAL","invalid REPL expression snapshot");
            const auto& type=snapshot.elements.front();
            if (inspect_type) inspect_type(type,library);
            else std::cout<<type.display()<<'\n';
            pending_project_.reset();
            return;
        }
        if (compiled.cell_bindings.size()<selected.size())
            throw Diagnostic("E_INTERNAL","missing REPL binding in cell snapshot",{file,0,0});
        const auto added=compiled.cell_bindings.size()-selected.size()+compiled.cell_aliases.size();
        if (replacement && added!=1)
            throw Diagnostic("E_INTERNAL","invalid replacement binding count",{file,0,0});
        const bool retain_source=new_declarations || !cell_input.imports.empty() || added;
        const bool stable=!new_declarations && !changed && !added;
        if (!stable) evict();
        std::vector<Binding> updated;
        std::optional<ReplCode> next_code;
        std::string display;
        if (input.script_span) {
            const auto& fn=compiled.module.function(cell_function_name);
            if ((fn.inferred_effects&effect_io) && !process_host::prepare_console())
                throw Diagnostic("E_IO","cannot configure console pipe error handling",fn.span);
            if (fn.inferred_effects&effect_io) std::cout.flush();
            const syntrel_console_sink sink{nullptr,&process_host::console_write};
            std::uint32_t slot=1;
            while (code_.modules.contains(slot)) {
                if (slot==UINT32_MAX)
                    throw Diagnostic("E_LIMIT","no free REPL function module identifier",fn.span);
                ++slot;
            }
            auto result=evaluate(compiled.module,arguments,sink,file,source,stable,slot);
            if (fn.result.is_result()) {
                if (result.bits.getZExtValue()!=0) {
                    const auto& error=result.elements.at(0);
                    const auto& cause=inferred_errors(error.type)?error.elements.at(0):error;
                    throw Diagnostic("E_REPL_RESULT",repl_display(cause,library),fn.span);
                }
                auto success=std::move(result.elements.at(0));
                result=std::move(success);
            }
            if (result.elements.size()!=compiled.cell_bindings.size()+1)
                throw Diagnostic("E_INTERNAL","invalid REPL snapshot shape",fn.span);
            if (result.elements.front().type!=Type::unit()) display=repl_display(result.elements.front(),library);
            // Charge all retained values, including those outside the cell
            // ABI. Never publish part of a failed or oversized update.
            ValueResources retained{};
            std::optional<CellCodeRoots> roots;
            if (replacement || fn.result.contains_callable()) roots.emplace();
            auto retain=[&](const Value& value) {
                retained+=value.resources();
                if (roots) roots->retain(value);
            };
            std::size_t cursor=0;
            for (std::size_t i=0;i<bindings_.size();++i) {
                if (cursor<selected.size() && selected[cursor]==i) {
                    if (replacement!=i) retain(result.elements[cursor+1]);
                    ++cursor;
                } else if (replacement!=i) retain(bindings_[i].value);
            }
            for (std::size_t i=selected.size()+1;i<result.elements.size();++i) retain(result.elements[i]);
            const auto& limits=execution_;
            if (retained.list>limits.list_live_bytes || retained.blob>limits.blob_live_bytes ||
                retained.bigint>limits.bigint_live_bytes)
                throw Diagnostic("E_LIMIT","REPL retained value budget exhausted",fn.span);
            updated.reserve(selected.size()+added);
            for (std::size_t i=0;i<compiled.cell_bindings.size();++i) {
                auto& local=compiled.cell_bindings[i];
                updated.push_back({std::move(local.name),local.mutable_binding,std::move(local.span),std::move(result.elements[i+1])});
            }
            for (auto& alias:compiled.cell_aliases) {
                if (replacement) alias.name=bindings_[*replacement].name;
                auto saved=std::make_shared<hir::CellAlias>(std::move(alias));
                updated.push_back({saved->name,false,saved->span,Value::unit(),saved});
            }
            if (!compiled.cell_aliases.empty())
                std::stable_sort(updated.begin()+selected.size(),updated.end(),
                    [](const Binding& a,const Binding& b){return a.span.begin<b.span.begin;});
            if (replacement) updated.back().name=bindings_[*replacement].name;
            if (roots) next_code=roots->snapshot(code_,slot,std::move(compiled.module),
                changed?*pending_project_:project_,file,retain_source?nullptr:&source);
            candidate.functions.pop_back();
        }
        if (retain_source) {
            if (!new_declarations && cell_input.imports.empty()) binding_sources_.insert(file);
            sources_.emplace(file,source);
        }
        if (input.script_span) {
            bindings_.reserve(bindings_.size()+added);
            if (next_code) code_=std::move(*next_code);
            for (std::size_t i=0;i<selected.size();++i) bindings_[selected[i]]=std::move(updated[i]);
            if (replacement) bindings_[*replacement]=std::move(updated.back());
            else for (std::size_t i=selected.size();i<updated.size();++i) bindings_.push_back(std::move(updated[i]));
            if (next_code) prune_sources();
        }
        if (changed) {
            imports_=std::move(imports);
            library_=std::move(updated_library);
            project_=std::move(*pending_project_);
            pending_project_.reset();
        }
        if (new_declarations) {
            if (candidate.namespaces) cell_limits_.emplace(file,imports_.imports.size());
            candidate.namespaces.reset();
            declarations_=std::move(candidate);
        }
        if (record) {
            primitive_receivers_=std::move(owners);
            repl_types_=std::move(next_types);
        }
        if (!display.empty()) std::cout<<display<<'\n';
    }
};

int run_repl(bool jit,const std::string& root,ExecutionLimits limits) {
    Repl repl(jit,root,limits);
    const bool interactive=terminal_input();
    bool failed=false;
    std::string source,documentation;
    ReplEditor editor(interactive,[&](std::string_view before) {
        return repl.complete(source+std::string(before));
    });
    std::size_t cell=1;
    for (;;) {
        auto prompt=source.empty()?">>> ":"... ";
        const auto file="<repl:"+std::to_string(cell)+">";
        InputLine line;
        if (editor.enabled()) {
            line.text=editor.read(prompt);
            line.eof=line.text.empty();
        } else {
            if (interactive) std::cout<<prompt<<std::flush;
            line=read_line(source.max_size()-source.size());
        }
        try {
            if (line.overflow || line.text.size()>source.max_size()-source.size())
                throw Diagnostic("E_LIMIT","REPL input cannot fit in a string",{file,0,0});
            auto command=line.command();
            // Retain adjacent doc lines without turning the next command
            // into a continuation or requiring a blank line after a constant.
            if (source.empty() && command.starts_with("##") && command.find('\n')==command.npos) {
                if (line.text.size()>documentation.max_size()-documentation.size())
                    throw Diagnostic("E_LIMIT","REPL documentation cannot fit in a string",{file,0,0});
                // Keep normal lexical diagnostics even for an unattached comment.
                frontend::parse_cell(line.text,file,frontend::local_input);
                documentation+=line.text;
                ++cell;
                if (line.eof) break;
                continue;
            }
            if (source.empty() && !command.starts_with("const ") && !command.starts_with("function ") &&
                !command.starts_with("type ") && !command.starts_with("distinct ") && !command.starts_with("interface ") &&
                !command.starts_with("struct ") && !command.starts_with("enum "))
                documentation.clear();
            if (source.empty() && command.starts_with(':')) {
                if (command==":quit") break;
                if (command==":reset") repl.reset();
                else if (command.starts_with(":complete ")) {
                    for (auto& name:repl.complete(command.substr(10)).matches) std::cout<<name<<'\n';
                }
                else if (command==":vars") repl.vars();
                else if (command==":replace" || command.starts_with(":replace ") || command.starts_with(":replace\t"))
                    repl.replace(command,file,source);
                else if (Repl::drop_command(command)) repl.drop(command,file);
                else if (command==":modules") repl.modules();
                else if (command==":reload") repl.execute({},file,source,Repl::CellMode::Reload);
                else if (command==":mode") repl.mode();
                else if (command==":mode jit") repl.mode(true);
                else if (command==":mode interpret") repl.mode(false);
                else if (command==":stats") repl.stats();
                else if (command==":limits") repl.limits();
                else if (command.starts_with(":limits ")) repl.limits(command.substr(8));
                else if (command==":steps") repl.steps();
                else if (command.starts_with(":steps ")) repl.steps(command.substr(7));
                else if (command==":type" || command.starts_with(":type ")) repl.inspect(Repl::CellMode::InspectType,command.substr(5),file,source);
                else if (command==":effects" || command.starts_with(":effects ")) repl.inspect(Repl::CellMode::InspectEffects,command.substr(8),file,source);
                else if (command==":help") std::cout<<":help name, :help Type.method, :help expression.method, :complete prefix, :type expression, :effects expression, :mode [interpret|jit], :stats, :steps [N|off], :limits [name N|off], :modules, :reload, :vars, :replace name = expression, :drop name [name ...], :reset, :quit\n";
                else if (command.starts_with(":help ")) repl.help(command.substr(6),file,source);
                else throw Diagnostic("E_REPL_COMMAND","commands are :help, :type expression, :effects expression, :mode [interpret|jit], :stats, :steps [N|off], :limits [name N|off], :modules, :reload, :vars, :replace name = expression, :drop name [name ...], :reset and :quit");
            } else {
                const bool submit=source.empty() || command.find_first_not_of(' ')==std::string_view::npos || line.eof;
                if (!documentation.empty()) {
                    source.swap(documentation);
                    if (line.text.size()>source.max_size()-source.size())
                        throw Diagnostic("E_LIMIT","REPL input cannot fit in a string",{file,0,0});
                }
                source+=line.text;
                if (!submit) continue;
                auto input=frontend::parse_cell(source,file,frontend::local_input);
                if (!input.complete) {
                    repl.validate_prefix(input.program);
                    if (!line.eof) continue;
                    input.program=frontend::parse(source,file,frontend::local_input); // describe the incomplete unit at actual EOF
                }
                repl.execute(std::move(input),file,source);
            }
        } catch (const Diagnostic& error) {
            failed=true;
            repl.diagnostic(error,file,source.empty()?std::string_view(line.text):std::string_view(source));
        }
        documentation.clear();
        source.clear();
        ++cell;
        if (line.eof) break;
    }
    return !interactive && failed?1:0;
}

std::vector<ProcessSourceFile> project_dependencies(const SourceProject& project,const std::string& path) {
    std::vector<ProcessSourceFile> dependencies;
    for (const auto& [file,text]:project.sources()) if (file!=path) dependencies.push_back({file,text});
    return dependencies;
}
std::vector<std::string> test_sources(std::span<char*> inputs,const PackageGraph* packages) {
    namespace fs=std::filesystem;
    std::vector<std::string> paths;
    std::set<fs::path> seen;
    auto add=[&](const fs::path& path) {
        // Use the physical source identity used by SourceProject, but preserve
        // the first spelling in diagnostics. Missing files still reach load().
        std::error_code ec;
        auto physical=fs::canonical(path,ec);
        if (seen.insert(ec?fs::absolute(path):physical).second) paths.push_back(path.string());
    };
    auto discover=[&](const fs::path& directory,bool recursive=true) {
        std::vector<fs::path> matches;
        if (!fs::is_directory(directory))
            throw Diagnostic("E_TEST","no test directory '"+directory.string()+"', specify a test file or directory");
        auto collect=[&](const fs::directory_entry& entry) {
            if (entry.path().filename().string().ends_with("_test.lsyn") && fs::is_regular_file(entry.symlink_status()))
                matches.push_back(entry.path());
        };
        if (recursive) {
            for (const auto& entry:fs::recursive_directory_iterator(directory)) collect(entry);
        } else {
            for (const auto& entry:fs::directory_iterator(directory)) collect(entry);
        }
        if (matches.empty()) {
            if (!recursive)
                throw Diagnostic("E_TEST","no test directory '"+(directory/"tests").string()+
                                 "' or *_test.lsyn files in '"+directory.string()+"', specify a test file or directory");
            throw Diagnostic("E_TEST","no *_test.lsyn files in '"+directory.string()+"', specify a test file or rename it");
        }
        std::sort(matches.begin(),matches.end());
        for (const auto& match:matches) add(match);
    };
    try {
        if (inputs.empty()) {
            const auto root=packages?fs::path(packages->root().directory):fs::path(".");
            const auto tests=packages?root/"tests":fs::path("tests");
            // An existing tests entry always wins, even if empty or invalid.
            // Never descend into unrelated projects during fallback discovery.
            if (fs::exists(fs::symlink_status(tests))) discover(tests);
            else discover(root,false);
        }
        for (const auto* input:inputs) {
            if (fs::is_directory(input)) discover(input);
            else add(input);
        }
    } catch (const fs::filesystem_error& e) {
        throw Diagnostic("E_IO","cannot discover tests: "+std::string(e.what()));
    }
    return paths;
}

int run_proof(SourceProject&,hir::Program,const char*,ProofRequest&);

// A target owns its last successful proof only. Always reload the graph
// and rebuild verified MIR before comparing proof dependencies.
struct ProofTarget {
    const char* path;
    const char* name;
    ProofSnapshot snapshot{};
    std::string_view initial="first request";

    void reset(std::string_view reason="cache reset") {
        snapshot={};
        initial=reason;
    }

    bool run(const PackageGraph* packages,std::size_t budget,ProofChanges* changes,CheckCache* disk=nullptr) {
        SourceProject project;
        try {
            ProofRequest request(snapshot,budget,changes,initial);
            request.disk=disk;
            run_proof(project,project.load(path,frontend::local_input,packages),name,request);
            if (disk) std::cout<<request.reused<<(request.reused==1?" proof reused, ":" proofs reused, ")<<request.checked<<" checked\n";
            snapshot=request.next.results.empty()?ProofSnapshot{}:std::move(request.next);
            initial={};
            if (changes)
                std::cout<<request.reused<<" reused, "<<request.checked<<" checked, "<<snapshot.bytes<<" cache bytes\n";
            return true;
        } catch (const Diagnostic& error) {
            show_project_diagnostic(error,project,false);
            reset("previous request failed");
            return false;
        }
    }
};

struct TestChanges {
    std::string lines;
    std::size_t omitted{};
    void add(const std::string& path,std::string_view reason,std::string_view name={}) {
        constexpr std::size_t limit=64*1024;
        if (omitted || path.size()+reason.size()+name.size()+7>limit-lines.size()) {
            ++omitted;
            return;
        }
        lines+=path;
        lines+=" — ";
        lines+=reason;
        if (!name.empty()) {lines+=' ';lines+=name;}
        lines+='\n';
    }
};

// A query hit may refer to a specialization dormant for several rounds.
// Require residency in the immediately preceding successful round as well.
struct TestBaseline {
    DirectCalls::Names retained,passed;

    DirectCalls::Names select(const Compilation& checked,const SourceProject& project,
                              const std::string& path,TestChanges& changes) const {
        if (passed.empty()) {
            changes.add(path,"no retained test results");
            return {};
        }
        DirectCalls graph(checked.module,CallEdges::TestDependencies);
        DirectCalls::Names stable,changed;
        for (const auto& query:checked.report.functions)
            if (query.reason==QueryReason::Reused && retained.contains(query.function)) {
                stable.insert(query.function);
                stable.insert(query.reused_lambdas.begin(),query.reused_lambdas.end());
            }
        for (const auto& fn:checked.module.get().functions)
            if (!stable.contains(fn.name)) changed.insert(fn.name);
        auto affected=graph.affected(std::move(changed));
        auto reusable=passed;
        for (const auto& name:affected) reusable.erase(name);
        for (const auto& test:project.tests()) {
            const auto symbol=project.name_for_command(test);
            if (!checked.module.function(symbol).parameters.empty()) reusable.erase(symbol);
            if (reusable.contains(symbol)) continue;
            if (!passed.contains(symbol)) changes.add(path,"no retained result for",test);
            else if (!stable.contains(symbol)) changes.add(path,"test recompiled",test);
            else changes.add(path,"dependency recompiled for",test);
        }
        return reusable;
    }
};

struct TestRound {
    std::size_t passed{},failed{},invalid{},reused{};
};

struct TestRoot {
    static constexpr auto input=frontend::local_input;
    CompilerSession compiler;
    TestBaseline baseline;

    explicit TestRoot(std::size_t budget):compiler(SessionLimits{{input.numeric,input.nesting},budget}) {}

    bool run(const std::string& path,const PackageGraph* packages,ExecutionLimits limits,TestMode mode,TestRound& totals,TestChanges& changes) {
        SourceProject project;
        try {
            auto checked=compiler.compile(project.load(path,input,packages));
            if (project.tests().empty()) throw Diagnostic("E_TEST","no @test functions in '"+path+"'");
            auto reusable=baseline.select(checked,project,path,changes);
            TestBaseline next;
            for (const auto& query:checked.report.functions)
                if (query.retained) next.retained.insert(query.function);
            bool ok=true;
            for (const auto& name:project.tests()) {
                auto symbol=project.name_for_command(name);
                if (reusable.contains(symbol)) ++totals.reused;
                else {
                    try {
                        run_test(project,checked.module,name,limits,mode);
                        ++totals.passed;
                        std::cout<<"PASS "<<path<<" "<<name<<'\n';
                    } catch (const Diagnostic& d) {
                        ++totals.failed;
                        ok=false;
                        std::cerr<<"FAIL "<<path<<" "<<name<<'\n';
                        show_project_diagnostic(d,project,limits.trace_calls);
                        continue;
                    }
                }
                if (next.retained.contains(symbol)) next.passed.insert(symbol);
            }
            if (ok) baseline=std::move(next);
            return ok;
        } catch (const Diagnostic& d) {
            changes.add(path,"invalid test file");
            ++totals.invalid;
            std::cerr<<"ERROR "<<path<<'\n';
            show_project_diagnostic(d,project,limits.trace_calls);
            return false;
        }
    }
};

int test_session(std::span<char*> files,std::span<ProofTarget> proofs,std::optional<std::size_t> budget,const std::string& manifest,
                 PackageGraph::Lock lock_mode,ExecutionLimits limits,TestMode mode) {
    std::map<std::string,TestRoot> roots;
    std::size_t requests=0;
    bool failed=false;
    if (terminal_input()) std::cout<<"Press Enter to test changes, :changes for reasons, :resources for usage, :reset to run all, :quit to exit.\n";
    for (;;) {
        ++requests;
        TestChanges changes;
        bool tests_ok=false,ok=false;
        try {
            std::optional<PackageGraph> packages;
            if (!manifest.empty()) packages.emplace(manifest,lock_mode);
            const auto* graph=packages?&*packages:nullptr;
            const auto paths=test_sources(files,graph);
            // Cap every proof independently. Only its retained snapshot counts
            // against the available test cache for this round.
            const auto count=paths.size();
            const auto slots=count+proofs.size();
            auto available=budget.value_or(SessionLimits{}.cache_bytes*std::min<std::size_t>(slots,8));
            const auto proof_limit=available/slots;
            bool proofs_ok=true;
            for (auto& proof:proofs) {
                if (proof.snapshot.bytes>proof_limit) proof.reset("cache budget reduced");
                ProofChanges detail;
                std::cout<<"PROOF "<<proof.path<<" "<<proof.name<<'\n';
                if (!proof.run(graph,proof_limit,&detail)) {
                    changes.add(proof.path,"proof failed",proof.name);
                    proofs_ok=false;
                } else if (!detail.lines.empty() || detail.omitted) {
                    changes.add(proof.path,"proof rechecked",proof.name);
                    if (changes.lines.size()+detail.lines.size()<=64*1024) changes.lines+=detail.lines;
                    else ++changes.omitted;
                    changes.omitted+=detail.omitted;
                }
                available-=proof.snapshot.bytes;
            }
            std::set<std::string> active(paths.begin(),paths.end());
            std::erase_if(roots,[&](const auto& item){return !active.contains(item.first);});
            // Reserve resident entries of later files before growing any cache.
            // Recompute the fair share after each file, passing unused space on
            // without evicting it again at the start of the next round.
            std::size_t reserved=0;
            for (auto& [_,root]:roots) reserved+=root.compiler.cache_bytes();
            // New files must get their initial share even when an older
            // file previously borrowed all spare space.
            const auto newcomers=count-roots.size();
            if (reserved>available-newcomers*(available/count)) {
                reserved=0;
                for (auto& [_,root]:roots) {
                    root.compiler.set_cache_budget(available/count);
                    reserved+=root.compiler.cache_bytes();
                }
            }
            TestRound totals;
            auto remaining=count;
            for (const auto& path:paths) {
                auto& root=roots.try_emplace(path,0).first->second;
                reserved-=root.compiler.cache_bytes();
                root.compiler.set_cache_budget(std::min(available/remaining,available-reserved));
                --remaining;
                if (root.run(path,graph,limits,mode,totals,changes)) available-=root.compiler.cache_bytes();
                else roots.erase(path);
            }
            tests_ok=!totals.failed && !totals.invalid;
            if (count>1 || !totals.invalid) {
                std::cout<<totals.passed<<" passed, "<<totals.failed<<" failed, ";
                if (count>1) std::cout<<totals.invalid<<" invalid files, ";
                std::cout<<totals.reused<<" reused\n";
            }
            ok=tests_ok && proofs_ok;
        } catch (const Diagnostic& d) {
            roots.clear();
            for (auto& proof:proofs) proof.reset("test discovery failed");
            show_error_heading(d);
        }
        if (!ok) failed=true;
        if (!tests_ok) {
            std::cout<<(roots.empty()?"Test baseline cleared.\n":"Failed test files cleared from cache.\n");
        }
        std::cout.flush();
        for (;;) {
            auto line=read_line(64);
            if (line.eof || (!line.overflow && line.command()==":quit")) return failed?1:0;
            if (!line.overflow && line.command().empty()) break;
            if (!line.overflow && line.command()==":reset") {
                roots.clear();
                for (auto& proof:proofs) proof.reset();
                break;
            }
            if (!line.overflow && line.command()==":changes") {
                if (changes.lines.empty() && !changes.omitted)
                    std::cout<<(!ok?"Test discovery failed.\n":proofs.empty()?"All test results reused.\n":
                                "All test results reused. No proofs rechecked.\n");
                else {
                    std::cout<<changes.lines;
                    if (changes.omitted) std::cout<<changes.omitted<<" reasons omitted.\n";
                }
                std::cout.flush();
                continue;
            }
            if (!line.overflow && line.command()==":resources") {
                std::size_t bytes=0;
                for (const auto& [_,root]:roots) bytes+=root.compiler.cache_bytes();
                for (const auto& proof:proofs) bytes+=proof.snapshot.bytes;
                print_session_resources(requests,ok,bytes,0,{});
                continue;
            }
            std::cerr<<"Use Enter to test changes, :changes, :resources, :reset or :quit.\n";
        }
    }
}

int run_tests(std::span<char*> files,const PackageGraph* packages,ExecutionLimits limits,TestMode mode,CheckCache* disk) {
    std::size_t passed=0,failed=0,invalid=0,reused=0;
    for (const auto& path:test_sources(files,packages)) {
        SourceProject project;
        try {
            const auto frontend_limits=frontend::local_input;
            auto program=project.load(path,frontend_limits,packages);
            auto module=hir::compile(program,{frontend_limits.numeric,frontend_limits.nesting});
            if (project.tests().empty())
                throw Diagnostic("E_TEST","no @test functions in '"+std::string(path)+"'");
            NativeTestSuite native;
            std::optional<ExecutableSession> receipt;
            std::string suite;
            const auto prior_failures=failed;
            std::size_t index=0;
            if (mode==TestMode::Aot) {
                std::vector<std::string_view> names;
                for (const auto& name:project.tests()) {
                    const auto& fn=module.function(project.name_for_command(name));
                    if (!(fn.inferred_effects & effect_io)) names.push_back(fn.name);
                }
                // All test roots share one linked image. Only skip the entire
                // suite, never individual entries in its dispatch table.
                if (disk && !limits.wall_ms && names.size()==project.tests().size()) {
                    if (auto inputs=native_test_inputs(project,path)) suite=disk->suite_key(*inputs);
                    if (disk->reuse_suite(suite)) {
                        for (const auto& name:project.tests()) std::cout<<"REUSED "<<path<<" "<<name<<'\n';
                        reused+=names.size();
                        continue;
                    }
                    if (!suite.empty()) receipt.emplace(2*LinkSnapshot::limit);
                }
                if (!names.empty()) {
                    auto dependencies=project_dependencies(project,path);
                    native=build_native_tests(module,names,{path,project.source(path),dependencies},limits,
                                              receipt?&*receipt:nullptr);
                }
            }
            for (const auto& name:project.tests()) {
                try {
                    std::string key;
                    if (disk && mode!=TestMode::Aot) {
                        key=disk->key(module,{project.name_for_command(name)},false);
                        if (disk->hit(key)) {
                            ++reused;
                            disk->passed(key);
                            std::cout<<"REUSED "<<path<<" "<<name<<'\n';
                            continue;
                        }
                    }
                    if (mode==TestMode::Aot) {
                        const auto& fn=module.function(project.name_for_command(name));
                        if (fn.inferred_effects & effect_io)
                            throw Diagnostic("E_TEST","test requires I/O; tests run without external access",fn.span);
                        if (auto failure=native(index++);!failure.empty()) {
                            ++failed;
                            std::cerr<<"FAIL "<<path<<" "<<name<<'\n'<<failure;
                            continue;
                        }
                    } else run_test(project,module,name,limits,mode);
                    if (disk) disk->passed(key);
                    ++passed;
                    std::cout<<"PASS "<<path<<" "<<name<<'\n';
                } catch (const Diagnostic& d) {
                    ++failed;
                    std::cerr<<"FAIL "<<path<<" "<<name<<'\n';
                    show_project_diagnostic(d,project,limits.trace_calls);
                }
            }
            if (failed==prior_failures && receipt && receipt->publication && receipt->publication->inputs_match())
                disk->passed_suite(suite,*receipt->publication);
        } catch (const Diagnostic& d) {
            ++invalid;
            std::cerr<<"ERROR "<<path<<'\n';
            show_project_diagnostic(d,project,limits.trace_calls);
        }
    }
    std::cout<<passed<<" passed, "<<failed<<" failed, "<<invalid<<" invalid files";
    if (disk) std::cout<<", "<<reused<<" reused";
    std::cout<<'\n';
    return failed || invalid ? 1 : 0;
}

BuildResult build_project(const VerifiedModule& module,const SourceProject& project,const std::string& path,
                   const std::string& destination,ExecutableSession* cache,NativeOptions options,bool profile=false) {
    project.protect_output(destination);
    auto dependencies=project_dependencies(project,path);
    return build_executable(module,project,{path,project.source(path),dependencies},destination,cache,options,profile);
}

std::vector<Value> call_arguments(const Function& function,int count,char** args) {
    if (static_cast<std::size_t>(count)!=function.parameters.size())
        throw Diagnostic("E_ARGUMENT","expected "+std::to_string(function.parameters.size())+" arguments for "+function.name,function.span);
    std::vector<Value> values;
    for (std::size_t i=0;i<function.parameters.size();++i)
        values.push_back(argument(args[i],function.parameters[i].type,i));
    return values;
}

int component_session(const Function& function,const SourceProject& project,const std::string& path,
                      std::string_view policy,const std::vector<Value>& arguments,const hir::Program& source) {
    auto retention=ComponentRetention::OneShot;
    std::chrono::milliseconds idle{};
    if (policy=="declared") {
        auto def=std::find_if(source.functions.begin(),source.functions.end(),
            [&](const auto& decl){return decl.name==function.name;});
        if (def==source.functions.end() || !def->load_policy)
            throw Diagnostic("E_LOAD","declared retention requires @load on the expected function",function.span);
        const auto& declared=*def->load_policy;
        switch (declared.kind) {
        case hir::LoadPolicy::Kind::OneShot: break;
        case hir::LoadPolicy::Kind::Cold:
            retention=ComponentRetention::Cold;
            idle=std::chrono::milliseconds(declared.idle_ms);
            break;
        case hir::LoadPolicy::Kind::Hot: retention=ComponentRetention::Pinned;break;
        }
    } else if (policy=="pinned") retention=ComponentRetention::Pinned;
    else if (policy.starts_with("cold=")) {
        auto number=policy.substr(5);
        std::chrono::milliseconds::rep milliseconds{};
        auto [end,error]=std::from_chars(number.data(),number.data()+number.size(),milliseconds);
        if (error!=std::errc{} || end!=number.data()+number.size() || milliseconds<0)
            throw Diagnostic("E_ARGUMENT","cold policy expects a nonnegative timeout in milliseconds");
        retention=ComponentRetention::Cold;
        idle=std::chrono::milliseconds(milliseconds);
    } else if (policy!="one-shot") {
        throw Diagnostic("E_ARGUMENT","expected declared, one-shot, pinned, or cold=MILLISECONDS retention");
    }
    NativeComponent component(function,path,retention,idle);
    bool failed=false;
    if (terminal_input()) std::cout<<"Press Enter to call again. :collect checks idle timeout. :status shows retention. :quit exits.\n";
    for (;;) {
        try {
            std::cout<<component.execute(arguments).str()<<'\n';
        } catch (const Diagnostic& error) {
            failed=true;
            project_diagnostic(error,project);
        }
        for (;;) {
            std::cout.flush();
            auto line=read_line(64);
            const auto command=line.command();
            if (line.eof || (!line.overflow && command==":quit")) return failed?1:0;
            if (!line.overflow && command.empty()) break;
            if (!line.overflow && command==":status") {
                std::cout<<(component.loaded()?"retained":"released")<<'\n';
            } else if (!line.overflow && command==":collect") {
                std::cout<<(component.collect_idle()?"released idle component":"no idle component released")<<'\n';
            } else {
                failed=true;
                std::cerr<<"Use Enter to call again, :collect, :status or :quit.\n";
            }
        }
    }
}

NativeOptimization parse_optimization(std::string_view option) {
    if (option=="-O0") return NativeOptimization::O0;
    if (option=="-O2") return NativeOptimization::O2;
    throw Diagnostic("E_ARGUMENT","expected -O0 or -O2");
}

constexpr const char* project_entries[]={"src/main.lsyn","main.lsyn"};

bool entry_exists(const std::filesystem::path& candidate) {
    std::error_code ec;
    const auto status=std::filesystem::symlink_status(candidate,ec);
    if (ec==std::errc::no_such_file_or_directory || ec==std::errc::not_a_directory) return false;
    if (ec) throw Diagnostic("E_IO","cannot inspect project entry '"+candidate.string()+"'");
    return std::filesystem::exists(status);
}

void init_project(const std::filesystem::path& directory) {
    namespace fs=std::filesystem;
    std::error_code ec;
    fs::create_directories(directory,ec);
    if (ec) throw Diagnostic("E_IO","cannot create project directory '"+directory.string()+"': "+ec.message());
    for (const auto* name:project_entries) {
        const auto candidate=directory/name;
        if (entry_exists(candidate))
            throw Diagnostic("E_IO","project entry already exists: "+candidate.string());
    }
    const auto entry=directory/"main.lsyn";
    // Exclusive creation also protects a file created after the checks above.
    auto* out=std::fopen(entry.string().c_str(),"wbx");
    if (!out) throw Diagnostic("E_IO","cannot create '"+entry.string()+"'");
    constexpr std::string_view code="val name = \"World\"\nconsole.write_line(f\"Hello, {name}!\")?\n";
    const auto written=std::fwrite(code.data(),1,code.size(),out);
    if (std::fclose(out)!=0 || written!=code.size())
        throw Diagnostic("E_IO","cannot finish writing '"+entry.string()+"'");
    std::cout<<"Created "<<entry.string()<<"\nRun 'syntrel start' in the project directory.\n";
}

// A project entry is local to the selected directory. Do not search parents,
// enumerate unrelated files, load a manifest implicitly or change the cwd.
std::string program_path(const char* input,const PackageGraph* packages) {
    namespace fs=std::filesystem;
    std::error_code ec;
    if (input && !fs::is_directory(input,ec)) return input;
    fs::path directory=input?fs::path(input):packages?fs::path(packages->root().directory):fs::path(".");
    const auto root=fs::canonical(directory,ec);
    if (ec) throw Diagnostic("E_IO","cannot open project directory '"+directory.string()+"'");
    for (const auto* name:project_entries) {
        const auto candidate=directory=="."?fs::path(name):directory/name;
        if (!entry_exists(candidate)) continue;
        const auto file=fs::canonical(candidate,ec);
        if (ec || !fs::is_regular_file(file,ec))
            throw Diagnostic("E_IO","cannot open project entry '"+candidate.string()+"'. Specify a source file explicitly");
        if (std::mismatch(root.begin(),root.end(),file.begin(),file.end()).first!=root.end())
            throw Diagnostic("E_IO","project entry '"+candidate.string()+"' resolves outside the project directory. Specify a source file explicitly");
        return candidate.string();
    }
    throw Diagnostic("E_IO","no program entry in '"+directory.string()+
                     "'. Expected src/main.lsyn or main.lsyn. Specify a source file or use syntrel init in an empty project");
}

int run_proof(SourceProject& project,hir::Program functions,const char* name,ProofRequest& request) {
    const auto limits=frontend::local_input;
    auto header=prepare_header_proof(functions,project.name_for_command(name),name,limits);
    auto module=hir::compile_owned(std::move(functions),{limits.numeric,limits.nesting});
    if (header) {
        for (const auto& obligation:header->obligations) {
            const auto& target=obligation.target;
            try {
                if (auto it=header->calls.find(target);it!=header->calls.end()) {
                    HeaderCalls plan{&module.function(project.name_for_command(it->second.callee)),{}};
                    for (const auto& id:it->second.descriptions)
                        plan.descriptions.push_back(&module.function(id));
                    request.run(module,module.function(target),&plan,obligation.origin.path,obligation.label);
                } else request.run(module,module.function(target),nullptr,obligation.origin.path,obligation.label);
            } catch (const Diagnostic& d) {
                throw obligation.failure(d);
            }
        }
        if (header->fold) {
            const auto& fold=*header->fold;
            auto codec=[&](std::string op,const std::string& type)->const Function& {
                return module.function(project.name_for_command(op+type));
            };
            header_fold::reader(codec("scan_",fold.parent),codec("scan_",fold.item),
                                fold.prefix.empty()?nullptr:&codec("scan_",fold.prefix),fold.marker);
            header_fold::writer(codec("encode_",fold.parent),codec("encode_",fold.item),
                                fold.prefix.empty()?nullptr:&codec("encode_",fold.prefix),fold.marker);
            std::cout<<"PROVED: BinaryHeader "<<name<<" ("<<header->bytes
                     <<(fold.marker?" prefix bytes + token + option list + payload), boundary marker, payload suffix, ":
                                     " prefix bytes + tagged record list), ")
                     <<"exact window, strict progress, ordered round trip, "
                       "within list and byte limits, arbitrary start and read budget and arbitrary input bytes\n";
            return 0;
        }
        std::cout<<"PROVED: BinaryHeader "<<name<<" (";
        std::size_t remaining=header->widths.size();
        for (auto bytes:header->widths) {
            std::cout<<bytes;
            if (--remaining) std::cout<<(remaining==1?" or ":", ");
        }
        std::cout<<(*header->widths.rbegin()==1?" byte":" bytes");
        if (header->bounded_records) std::cout<<" + payload + bounded record list + optional record";
        else if (header->list_tail) std::cout<<" + counted list + optional counted record";
        else if (header->switched) std::cout<<" + tagged payload";
        else if (header->child) std::cout<<" + optional field + required field";
        else if (header->rest) std::cout<<" + rest";
        else {
            auto payloads=header->payloads-header->list_count;
            if (payloads>1) std::cout<<" + "<<payloads<<" payloads";
            else if (payloads) std::cout<<" + payload";
            if (header->list_count>1) std::cout<<" + "<<header->list_count<<" counted lists";
            else if (header->records) std::cout<<" + record list";
            else if (header->counted_rows) std::cout<<" + counted record list";
            else if (header->counted) std::cout<<" + counted list";
        }
        const bool mixed=header->list_count && header->payloads>header->list_count;
        std::cout<<(header->child?"), prefix layout, child byte order, conditional presence, error propagation":"), wire layout, round trip")
                 <<(header->switched?", variant selection, length checks, unknown tag preservation":header->child?"":header->rest?", explicit window, incomplete input, read budget":", one-byte truncation and trailing byte")
                 <<(mixed?", payload and list truncation, read budget":
                    header->records?", record alignment, list truncation, read budget, ":header->counted?", list truncation, read budget, ":header->payloads?", payload truncation, read budget and ":"")
                 <<(mixed?", length and count checks":
                    header->prefixed?(header->counted?"count overflow":"length overflow"):"")
                 <<(mixed?"":header->direct?(header->counted?"count mismatch":header->prefixed?", length mismatch":"length mismatch"):"")
                 <<(header->subtracts?", length underflow":"")
                 <<(header->list_tail?", count mismatch, independent list offsets":"")
                 <<(header->list_count>1?", independent list offsets":"")
                 <<(header->bounded_records?", shared count, record signatures, record length overflow":"")
                 <<(header->nested_switch?", nested record boundaries":"")
                 <<(header->prefix_integer?", prefix integer, overflow rejection":header->groups?", canonical ULEB128, overflow rejection":"")
                 <<(header->extensions?", canonical extensions":"")
                 <<(header->conditional?", conditional presence":"")
                 <<(header->positioned?", arbitrary start and read budget":"")
                 <<(header->utf8?", UTF-8 error offset":"")
                 <<(header->framed?", frame boundary, body budget":"")
                 <<(header->raw_input?" and arbitrary input bytes":"")<<'\n';
        return 0;
    }
    const auto& f=module.function(project.name_for_command(name));
    std::cout<<request.run(module,f)<<" for "<<display_symbol(f.name)<<'\n';
    return 0;
}

int proof_session(const char* path,const char* name,std::size_t budget,const std::string& manifest,
                  PackageGraph::Lock lock_mode) {
    ProofTarget target{path,name};
    bool failed=false;
    std::size_t requests=0;
    for (;;) {
        bool ok=false;
        ++requests;
        ProofChanges changes;
        try {
            std::optional<PackageGraph> packages;
            if (!manifest.empty()) packages.emplace(manifest,lock_mode);
            ok=target.run(packages?&*packages:nullptr,budget,&changes);
        } catch (const Diagnostic& error) {
            show_project_diagnostic(error,SourceProject{},false);
            target.reset("previous request failed");
        }
        if (!ok) failed=true;
        std::cout.flush();
        for (;;) {
            auto line=read_line(64);
            if (line.eof || (!line.overflow && line.command()==":quit")) return failed?1:0;
            if (!line.overflow && line.command().empty()) break;
            if (!line.overflow && line.command()==":reset") {target.reset();break;}
            if (!line.overflow && line.command()==":changes") {
                if (!ok) std::cout<<"Last request failed. Cache cleared.\n";
                else if (changes.lines.empty() && !changes.omitted) std::cout<<"No proofs rechecked.\n";
                else {
                    std::cout<<changes.lines;
                    if (changes.omitted)
                        std::cout<<changes.omitted<<(changes.omitted==1?" check omitted.\n":" checks omitted.\n");
                }
                std::cout.flush();
                continue;
            }
            if (!line.overflow && line.command()==":resources") {
                print_session_resources(requests,ok,target.snapshot.bytes,0,{});
                continue;
            }
            std::cerr<<"Use Enter to prove again, :changes, :resources, :reset or :quit.\n";
        }
    }
}

int project_session(const char* input,std::size_t budget,const std::string& manifest,PackageGraph::Lock lock_mode,std::optional<std::string> destination={},NativeOptions options={},bool elide=false,bool profile=false,bool optimize_lengths=false) {
    const auto limits=frontend::local_input;
    const auto object_budget=destination?budget/2:0;
    CompilerSession compiler(SessionLimits{{limits.numeric,limits.nesting},budget});
    ExecutableSession objects(object_budget);
    SourceProject project;
    bool failed=false;
    std::size_t requests=0;
    const auto action=destination?"build":"check";
    if (terminal_input()) std::cout<<"Press Enter to "<<action<<" again. :reset clears the cache. :resources reports usage. :quit exits.\n";
    for (;;) {
        objects.link={};
        bool ok=false;
        ++requests;
        try {
            std::optional<PackageGraph> packages;
            if (!manifest.empty()) packages.emplace(manifest,lock_mode);
            auto path=program_path(input,packages?&*packages:nullptr);
            auto checked=compiler.compile(project.load(path,limits,packages?&*packages:nullptr));
            if (optimize_lengths) detail::optimize_list_lengths(checked.module);
            if (destination) {
                const auto removed=elide?elide_proven_ranges(checked.module):0;
                const auto built=build_project(checked.module,project,path,*destination,&objects,options,profile);
                if (elide) std::cout<<"Proven range postconditions removed: "<<removed<<'\n';
                // Native objects have priority up to half of the session budget.
                // Lend the unused portion to semantic queries between requests.
                compiler.set_cache_budget(budget-objects.charged_bytes());
                std::cout<<"AOT object "<<(built.reused?"reused":"generated")
                         <<(built.linked?", executable linked, ":", executable unchanged, ")
                         <<objects.charged_bytes()<<" object cache bytes, functions: "<<built.reused_functions
                         <<" reused, "<<built.generated_functions<<" generated"
                         <<", linker input: "<<(built.linked?objects.link.transport:"none")<<"\n";
            }
            const auto& report=checked.report;
            std::cout<<"OK: "<<checked.module.get().functions.size()<<" functions, "<<report.hits<<" reused, "
                     <<report.misses<<" checked, "<<compiler.cache_bytes()<<" cache bytes\n";
            for (const auto& query:report.functions) if (query.reason!=QueryReason::Reused) {
                std::cout<<"  "<<display_symbol(query.function)<<" — "<<query_reason(query.reason);
                if (!query.dependency.empty()) std::cout<<" ("<<query.dependency<<')';
                std::cout<<'\n';
            }
            ok=true;
        } catch (const Diagnostic& error) {
            failed=true;
            // A link failure may still leave newly generated objects.
            compiler.set_cache_budget(budget-objects.charged_bytes());
            show_project_diagnostic(error,project,options.process_limits.trace_calls);
        }
        // The next request reloads every source. Do not retain source buffers
        // or the resolved import map while the session is idle.
        project=SourceProject{};
        std::cout.flush();
        for (;;) {
            auto line=read_line(64);
            if (line.eof || (!line.overflow && line.command()==":quit")) return failed?1:0;
            if (!line.overflow && line.command().empty()) break;
            if (!line.overflow && line.command()==":resources") {
                print_session_resources(requests,ok,compiler.cache_bytes(),objects.charged_bytes(),objects.link);
                continue;
            }
            if (!line.overflow && line.command()==":reset") {compiler.clear_cache();objects.clear();compiler.set_cache_budget(budget);break;}
            if (!line.overflow && (line.command()==":trace on" || line.command()==":trace off")) {
                options.process_limits.trace_calls=line.command()==":trace on";
                break;
            }
            if (destination && !line.overflow) {
                const auto cmd=line.command();
                try {
                    if (cmd.starts_with(":opt ")) options.optimization=parse_optimization(cmd.substr(5));
                    else if (cmd.starts_with(":steps ")) options.process_limits.steps=session_steps(cmd.substr(7));
                    else if (cmd.starts_with(":wall-ms ")) {
                        auto value=cmd.substr(9);
                        options.process_limits.wall_ms=value=="off"?0:wall_limit(value);
                    } else if (cmd.starts_with(":limits ")) set_memory_limit(options.process_limits,cmd.substr(8));
                    else if (cmd==":trace" || cmd.starts_with(":trace "))
                        throw Diagnostic("E_ARGUMENT","expected :trace on or :trace off");
                    else throw Diagnostic("E_ARGUMENT","expected Enter, :opt, :trace, :steps, :wall-ms, :limits, :resources, :reset or :quit");
                    break;
                }
                catch (const Diagnostic& error) {failed=true;project_diagnostic(error,project);continue;}
            }
            failed=true;
            std::cerr<<"Use Enter to "<<action<<" again, :trace on/off for caller locations, :resources for usage, :reset to clear the cache, or :quit to exit.\n";
        }
    }
}

std::string component_difference(const Function& old,const Function& next) {
    if (old.name!=next.name) return "entry name changed to "+next.name;
    if (old.published_effects()!=next.published_effects())
        return "published effects changed from "+effects_str(old.published_effects())+" to "+effects_str(next.published_effects());
    if (old.parameters.size()!=next.parameters.size()) return "parameter count changed";
    auto changed=[](std::string label,const Type& a,const Type& b) {
        auto left=a.display(),right=b.display();
        return left==right?label+" definition changed for "+left:label+" changed from "+left+" to "+right;
    };
    for (std::size_t i=0;i<old.parameters.size();++i) {
        auto label="parameter "+std::to_string(i+1);
        if (old.parameter_mode(i)!=next.parameter_mode(i)) return label+" passing mode changed";
        if (old.parameters[i].type!=next.parameters[i].type)
            return changed(label,old.parameters[i].type,next.parameters[i].type);
    }
    if (old.result!=next.result) return changed("result",old.result,next.result);
    return "packed component contract changed";
}

int check_component_api(int argc,char** argv,SourceProject& project) {
    auto compile=[&](const std::string& path) {
        project=SourceProject{};
        const auto limits=frontend::local_input;
        auto program=project.load(path,limits);
        return hir::compile(program,{limits.numeric,limits.nesting});
    };
    auto before=compile(argv[2]);
    auto baseline=std::move(project);
    auto after=compile(argv[3]);
    bool changed=false;
    for (int i=5;i<argc;i+=2) {
        const auto& old=before.function(baseline.name_for_command(argv[i]));
        auto expected=[&] {
            try { return detail::ComponentAbi(old); }
            catch (const Diagnostic&) {
                project=std::move(baseline);
                throw;
            }
        }();
        try {
            const auto& next=after.function(project.name_for_command(argv[i]));
            detail::ComponentAbi candidate(next);
            if (expected.accepts(candidate.entry.args_bytes,candidate.entry.result_bytes,candidate.contract))
                continue;
            std::cout<<"BREAK "<<old.name<<"  "<<component_difference(old,next)<<"\n";
        } catch (const Diagnostic& d) {
            if (d.code!="E_FUNCTION" && d.code!="E_ABI" && d.code!="E_COMPONENT_ABI") throw;
            std::cout<<"BREAK "<<old.name<<"  "<<d.what()<<"\n";
        }
        changed=true;
    }
    if (changed) return 3;
    const int count=(argc-4)/2;
    std::cout<<"OK: checked "<<count<<" component v1 contract"<<(count==1?"":"s")<<"\n";
    return 0;
}

int check_api(int argc,char** argv,SourceProject& project) {
    const auto limits=frontend::local_input;
    hir::Limits semantic{limits.numeric,limits.nesting};
    auto load_api=[&](const std::string& file) {
        project=SourceProject{};
        auto program=project.load(file,limits);
        return hir::public_api(program,std::string(project.root_module()),semantic);
    };
    auto before=load_api(argv[2]);
    auto baseline=std::move(project);
    auto after=load_api(argv[3]);
    auto candidate=std::move(project);
    hir::ApiComparison comparison;
    if (before.exports.empty() || before.module!=after.module)
        return comparison.finish(before,after,std::cout);
    std::vector<std::string> clients;
    for (int i=5;i<argc;i+=2) clients.emplace_back(argv[i]);
    compare_clients(baseline,candidate,clients,comparison,project,project_diagnostic);
    return comparison.finish(before,after,std::cout);
}

constexpr std::string_view test_help="  Without a test path, discover tests/**/*_test.lsyn. If tests/ is absent, use *_test.lsyn in the project root.\n";
constexpr std::string_view entry_help="  A directory selects src/main.lsyn, then main.lsyn.\n";
constexpr std::string_view start_help="  Use 'syntrel start . ARG' to pass arguments from the project root.\n";
void help(std::ostream& out,bool full=false) {
    out<<"syntrel\n";
    if (!full) {
        out
       <<"  syntrel find <term>...                        Find standard APIs and protocol examples\n"
       <<"  syntrel init [directory]                       Create a starter main.lsyn\n"
       <<"  syntrel start [file|directory] [arguments...]   Run a program\n"
       <<"  syntrel build <file|directory> <executable>     Build an executable\n"
       <<"  syntrel check [file|directory]                  Check a program\n"
       <<"  syntrel test [file|directory]...               Run tests\n"
       <<"  syntrel repl                                   Open the interactive prompt\n";
        out<<"  syntrel --help <command>                       Show command usage\n"
           <<"  syntrel --help all                             Show all commands and options\n"
           <<"\n"<<entry_help<<start_help;
        return;
    }
    out<<entry_help<<start_help<<test_help
       <<"\nApplication limits are optional. Place options before the source path.\n"
             <<"  Execution budgets for repl, test, run, jit, start, start-jit, build and build-bundle (before path):\n"
             <<"    --list-elements N --list-live-bytes N --list-work-bytes N --blob-bytes N --blob-live-bytes N --bigint-live-bytes N\n"
             <<"  I/O for start, start-jit, build and build-bundle: --file-io-bytes N --output-bytes N --output-timeout-ms N\n"
             <<"  Optional application limits: --wall-ms N --process-attempts N\n"
             <<"  syntrel init [directory]\n"
             <<"  syntrel find <term>...\n"
             <<"  syntrel find --json [--in <file>] <term>...\n"
             <<"  syntrel find --tsv [term...]\n"
             <<"  syntrel find --example <term>...\n"
             <<"  syntrel --version [--json]\n"
             <<"  --trace on check, repl, test, run, jit, start, start-jit or build shows up to 32 callers on failure\n"
             <<"  syntrel repl [--steps N] [--jit] [--root directory]\n"
             <<"  syntrel fetch [--update] [--ca-file <pem>] [--credential-helper <https-url> <executable>]... <manifest>\n"
             <<"  syntrel registry-add [--client <file>]... [--test-client <file>]... [--target <host|triple>]... [--ca-file <pem>] [--credential-helper <https-url> <executable>]... <registry.nlindex> <git+https-url#commit>\n"
             <<"  syntrel check-registry <previous-index> <next-index>\n"
             <<"  syntrel lock [--check] <manifest>\n"
             <<"  Source commands accept --package <manifest> [--locked] immediately after the command (except check-api)\n"
             <<"  syntrel check-release <old-manifest> <new-manifest> [--client <module> <file>]...\n"
             <<"  syntrel check-api <old-module> <new-module> [--client <file>]...\n"
             <<"  syntrel test --session [--jit | --both] [--cache-bytes N] [--steps N] [--trace] [--prove <file> <function|type>]... [file|directory]...\n"
             <<"  syntrel test [--cached] [--jit | --both | --aot [--wall-ms N]] [--steps N] [--trace] [--prove <file> <function|type>]... [file|directory]...\n"
             <<"  syntrel check --no-list-copy <function> [file|directory]  Check copying or shifting old list slots\n"
             <<"  syntrel check --no-list-buffer <function> [file|directory]  Check list slot allocation\n"
             <<"  syntrel check --no-blob-copy <function> [file|directory]  Check native Text/Bytes payload copies\n"
             <<"  syntrel check [--data-cost [--list-work-bytes N] [--list-elements N] [--blob-bytes N] [--list-live-bytes N] [--blob-live-bytes N] [--bigint-live-bytes N]] [--trace] [file|directory]\n"
             <<"  syntrel check --session [--trace] [--cache-bytes N] [file|directory]\n"
             <<"    :trace on or :trace off rechecks with detailed or compact diagnostics.\n"
             <<"  syntrel check-api <old-source> <new-source> --component <function> [--component <function>]...\n"
             <<"  syntrel prove --checks <file> <function>    Explain native array and 1-64 bit integer guards\n"
             <<"  syntrel prove --model [--depth N|--sample N] [--states N] <file> <name>    Explore name() and name_check(state)\n"
             <<"  syntrel prove --session [--cache-bytes N] <file> <function|type>\n"
             <<"    In prove --session, :changes explains the last recheck.\n"
             <<"  syntrel shrink [--jit | --aot] [--attempts N] [--steps N] <file> <property> <Bytes>   Reduce a failing test to stdout\n"
             <<"  syntrel shrink [--jit | --aot] --samples <type> <file> <property> [test[:tail|:cut=N]]\n"
             <<"  syntrel samples <file> <type> [test]   Emit BinaryHeader regression tests to stdout\n"
             <<"  syntrel prove <file> <function|type>    Check contracts, array bounds or a fixed BinaryHeader\n"
             <<"  syntrel effects <file> [function]\n"
             <<"  syntrel run [--steps N] <file> <function> [typed arguments...]\n"
             <<"  syntrel jit [--steps N] <file> <function> [typed arguments...]\n"
             <<"  syntrel start [--data-cost] [--steps N] [file|directory] [arguments...]\n"
             <<"  syntrel start-jit [--data-cost] [-O0|-O2] [--steps N] [file|directory] [arguments...]\n"
             <<"  syntrel build [--data-cost] [-O0|-O2] [--elide-proven] [--steps N] [--target <name>] <file|directory> <executable>\n"
             <<"  syntrel build [--data-cost] [-O0|-O2] [--elide-proven] [--steps N] --session [--cache-bytes N] <file|directory> <executable>\n"
             <<"    In build --session, :opt -O0 or :opt -O2 changes optimization and rebuilds.\n"
             <<"    :trace on or :trace off rebuilds with or without caller locations.\n"
             <<"  syntrel build-bundle [limits] [--trace] [--cpu-specialized] <new directory> <profile=source.lsyn>...\n"
             <<"  syntrel build-aar <file> <function> <Name.aar>\n"
             <<"  syntrel build-xcframework <file> <function> <Name.xcframework>\n"
             <<"  syntrel build-component [--trace] <file> <function> <library>\n"
             <<"  syntrel check-component <expected source> <function> <library>\n"
             <<"  syntrel run-component <expected source> <function> <library> [typed arguments...]\n"
             <<"  syntrel component-session <expected source> <function> <library> <declared|one-shot|pinned|cold=ms> [typed arguments...]\n"
             <<"  syntrel emit-process [-O0|-O2] [--elide-proven] [limits] <file> <output> [target]\n"
             <<"  syntrel targets                    List packed object targets and LLVM triples\n"
             <<"  syntrel emit-entry <file> <output> [target] [--export label] [--stack-guard] [--report]\n"
             <<"  syntrel step-bound [file|directory] [function]    Bound MIR steps and call depth\n"
             <<"  syntrel step-graph <file> <function>    Show MIR step costs and possible callees\n"
             <<"  syntrel emit-ir <file> <function>\n"
             <<"  syntrel emit-object <file> <function> <output> [target] [--export label] [--stack-guard] [--report]\n";
}
bool command_help(std::ostream& out,std::string_view command) {
    std::ostringstream all;
    help(all,true);
    std::istringstream lines(all.str());
    const auto prefix="  syntrel "+std::string(command)+" ";
    bool found=false;
    for (std::string line;std::getline(lines,line);) {
        if (!line.starts_with(prefix)) continue;
        out<<line<<'\n';
        found=true;
    }
    if (command=="start" || command=="start-jit" || command=="check" || command=="build")
        out<<entry_help;
    if (command=="check" || command=="start" || command=="start-jit" || command=="build")
        out<<"  --optimize-data saves list lengths and enables eligible native buffer reservations.\n"
           <<"  Resource costs can change. Use --data-cost to compare. The interpreter only saves lengths.\n"
           <<"  --optimize-list-lengths saves old lengths before eligible list updates.\n";
    if (command=="check" || command=="start-jit" || command=="build")
        out<<"  --reserve-list-growth requests one native buffer for eligible range appends (check with --data-cost).\n"
           <<"  --reserve-blob-growth reuses native storage for linear Text/Bytes concatenation in range loops.\n";
    if (command=="check") out<<"  --data-cost explains storage reuse and materialization without running the program.\n  --list-work-bytes N compares entry and range estimates with a list work budget.\n  --list-elements N bounds predicted list growth and native buffer reservations.\n  --blob-bytes N checks known Text/Bytes concatenation, join and conversion sizes.\n  --list-live-bytes N, --blob-live-bytes N and --bigint-live-bytes N check known live peaks across branches, bounded loops, calls and closures.\n";
    if (command=="build") out<<"  --data-cost builds an executable that reports data costs on stderr at each run.\n";
    if (command=="start-jit") out<<"  --data-cost reports logical work, output sizes, copies and shared bytes by source site on stderr.\n";
    if (command=="start") out<<"  --data-cost reports logical list work, concat/join/slice and UTF-8 range output, and peak payloads on stderr.\n";
    if (command=="start" || command=="start-jit")
        out<<"  Use 'syntrel "<<command<<" . ARG' to pass arguments from the project root.\n";
    if (command=="build" || command=="emit-process")
        out<<"  --elide-proven removes directly proven iter.all and iter.any range postconditions. Other checks remain enabled.\n";
    if (command=="build") out<<"  --target accepts linux-* and windows-* (Zig), android-* (Android NDK), macos-arm64, macos-x64 or macos-universal (Apple Command Line Tools), plan9-* (Clang and LLD) or openbsd-x64 (Clang, LLD and OPENBSD_SYSROOT).\n";
    if (command=="build-aar")
        out<<"  Package an Android library for Java and Kotlin with the NDK and JDK.\n";
    if (command=="build-xcframework")
        out<<"  Create a new iOS device and simulator framework on macOS with Xcode.\n";
    if (command=="emit-object" || command=="emit-entry")
        out<<"  --stack-guard checks the stack bottom passed as argument 8 on freestanding RV64.\n"
             "  --export label appends _as_label to the ABI symbol for linking multiple objects.\n"
             "  Use a name from 'syntrel targets' or an LLVM triple. The default is the host.\n"
             "  --report lists ABI, runtime requirements and undefined symbols. No linking is performed.\n";
    if (command=="find") out<<"  Search public standard declarations and protocol examples offline. All terms must match.\n"
        "  Use --example to print one runnable program without executing it.\n"
        "  --json --in adds direct callers, tests, inferred effects and static data checks for a source file.\n"
        "  Kinds: std, method, associated, core (no import), profile. Search for Map.put or Option.map.\n"
        "  TSV columns: kind, name, import or path, declaration or scope, note or exclusions.\n";
    if (command=="init") out<<"  Create main.lsyn here or in a new directory. Existing entries are preserved.\n";
    if (command=="test") out<<test_help;
    return found;
}
}
int main(int argc,char** argv) {
    using namespace lang;
    std::string path;
    SourceProject project;
    process_host::ProcessDeadline process_deadline;
    process_host::ProcessOutput process_output;
    const std::string_view driver=argc>1?argv[1]:"";
    ExecutionLimits execution;
    auto usage=[&] {
        if (driver.empty() || !command_help(std::cerr,driver)) help(std::cerr);
    };
    try {
        if (argc>=2 && std::string_view(argv[1])=="--help") {
            if (argc==2 || (argc==3 && std::string_view(argv[2])=="all")) help(std::cout,argc==3);
            else if (argc!=3 || !command_help(std::cout,argv[2]))
                throw Diagnostic("E_ARGUMENT","expected --help, --help <command> or --help all");
            return 0;
        }
        if (argc>=2 && std::string_view(argv[1])=="--version") {
            if (argc>3 || (argc==3 && std::string_view(argv[2])!="--json"))
                throw Diagnostic("E_ARGUMENT","expected --version or --version --json");
            unsigned major=0,minor=0,patch=0;
            LLVMGetVersion(&major,&minor,&patch);
            std::string runtime=std::to_string(major)+"."+std::to_string(minor)+"."+std::to_string(patch);
            if (argc==3) {
                static_assert(sdk::component==detail::component_symbol);
                static_assert(sdk::bundle_entry==SYNTREL_BUNDLE_ENTRY_SYMBOL);
                static_assert(sdk::bundle_info==SYNTREL_BUNDLE_INFO_SYMBOL);
                static_assert(sdk::bundle_timed==SYNTREL_BUNDLE_TIMED_SYMBOL);
                std::cout<<"{\"llvm_runtime\":\""<<runtime<<"\",\"release\":"<<sdk::metadata<<"}\n";
            } else std::cout<<"LLVM headers: "<<LLVM_VERSION_STRING<<"; LLVM runtime: "<<runtime<<'\n';
            return runtime==std::to_string(LLVM_VERSION_MAJOR)+"."+std::to_string(LLVM_VERSION_MINOR)+"."+std::to_string(LLVM_VERSION_PATCH)?0:1;
        }
        if (driver=="targets") {
            if (argc!=2) { usage(); return 2; }
            for (auto target:objects::targets) std::cout<<target.name<<'\t'<<target.triple<<'\n';
            return 0;
        }
        if (driver=="find") {
            const bool tsv=argc>2 && std::string_view(argv[2])=="--tsv";
            const bool example=argc>2 && std::string_view(argv[2])=="--example";
            const bool json=argc>2 && std::string_view(argv[2])=="--json";
            int first=(tsv || example || json)?3:2;
            if (json && first<argc && std::string_view(argv[first])=="--in") {
                if (++first>=argc || !*argv[first] || argv[first][0]=='-') {usage(); return 2;}
                path=argv[first++];
            }
            std::vector<std::string> terms;
            for (int i=first;i<argc;++i) {
                if (!*argv[i] || argv[i][0]=='-') { usage(); return 2; }
                std::istringstream words(argv[i]);
                std::string word;
                if (!(words>>word)) { usage(); return 2; }
                do { terms.push_back(catalog::fold(word)); } while (words>>word);
            }
            if (terms.empty() && !tsv) { usage(); return 2; }
            if (json) catalog::find_json(std::cout,terms,project,path);
            else catalog::find(std::cout,terms,tsv,example);
            return 0;
        }
        if (driver=="init") {
            if (argc>3 || (argc==3 && (!*argv[2] || argv[2][0]=='-'))) {
                usage();
                return 2;
            }
            init_project(argc==3?argv[2]:".");
            return 0;
        }
        bool data_cost=false;
        std::map<detail::DataBound,std::string> bounds;
        auto data_check=[](std::string_view option)->const detail::DataCheck* {
            for (const auto& check:detail::data_checks) if (option==check.option) return &check;
            return nullptr;
        };
        std::set<std::string_view> budgets;
        // Package parsing shifts argv, so keep the original command for budget checks.
        const bool application=driver=="start" || driver=="start-jit" || driver=="build" ||
                               driver=="build-bundle" || driver=="emit-process";
        const bool local=application || driver=="run" || driver=="jit" || driver=="repl" || driver=="test";
        if (local) execution=ExecutionLimits::application();
        auto read_budget=[&](int& index) {
            std::string_view option=argv[index];
            if (!option.starts_with("--")) return false;
            auto name=option.substr(2);
            if (name=="data-cost") {
                if (driver!="start" && driver!="start-jit" && driver!="build" && driver!="check") throw Diagnostic("E_ARGUMENT","--data-cost requires check, start, start-jit or build");
                if (data_cost) throw Diagnostic("E_ARGUMENT","duplicate --data-cost");
                data_cost=true;
                return true;
            }
            if (name=="trace") {
                if (execution.trace_calls) throw Diagnostic("E_ARGUMENT","duplicate --trace");
                execution.trace_calls=true;
                return true;
            }
            auto memory=memory_option(name);
            const bool process_option=name=="file-io-bytes" || name=="output-bytes" ||
                name=="output-timeout-ms" || name=="wall-ms" || name=="process-attempts";
            if (!memory && name!="steps" && !process_option) return false;
            if (process_option && !application)
                throw Diagnostic("E_ARGUMENT",std::string(option)+" requires start, start-jit, build, build-bundle or emit-process");
            if (!budgets.insert(name).second || index+1>=argc)
                throw Diagnostic("E_ARGUMENT","expected one "+std::string(option)+" N option");
            std::string_view value=argv[++index];
            if (memory) set_memory_limit(execution,*memory,value);
            else if (name=="process-attempts") execution.process_attempts=positive_budget(value);
            else if (name=="file-io-bytes") execution.file_io_bytes=positive_budget(value);
            else if (name=="output-bytes") execution.io_bytes=positive_budget(value);
            else if (name=="wall-ms") execution.wall_ms=wall_limit(value);
            else if (name=="output-timeout-ms") {
#ifdef _WIN32
                throw Diagnostic("E_ARGUMENT","--output-timeout-ms requires a POSIX host");
#else
                auto ms=positive_budget(value);
                if (ms>UINT32_MAX) throw Diagnostic("E_ARGUMENT","output timeout must fit UInt[32]");
                execution.output_timeout_ms=static_cast<uint32_t>(ms);
#endif
            } else execution.steps=positive_budget(value);
            return true;
        };
        if (argc>=2 && std::string_view(argv[1])=="repl") {
            bool jit=false;
            std::optional<std::string> root;
            for (int i=2;i<argc;++i) {
                std::string_view option=argv[i];
                if (option=="--jit" && !jit) jit=true;
                else if (read_budget(i)) continue;
                else if (option=="--root" && !root && i+1<argc) root=argv[++i];
                else { usage();return 2; }
            }
            return run_repl(jit,root.value_or("."),execution);
        }
        const bool optional_entry=driver=="step-bound" || driver=="check" || driver=="start" || driver=="start-jit";
        const bool optional_input=optional_entry || driver=="test";
        if (argc<3 && !optional_input) { usage(); return 2; }
        std::string_view command=driver;
        if (command=="check-registry") {
            if (argc!=4) {usage(); return 2;}
            const auto added=check_registry(argv[2],argv[3]);
            std::cout<<"Verified registry, new releases: "<<added<<'\n';
            return 0;
        }
        if (command=="fetch" || command=="registry-add") {
            bool update=false;
            GitFetchOptions options;
            ReleaseChecks checks;
            int i=2;
            while (i<argc && std::string_view(argv[i]).starts_with("--")) {
                std::string_view flag=argv[i++];
                if (flag=="--") break;
                if (command=="fetch" && flag=="--update" && !update) update=true;
                else if (command=="registry-add" && (flag=="--target" || flag=="--client" || flag=="--test-client") && i<argc && *argv[i]) {
                    auto& values=flag=="--target"?checks.targets:flag=="--client"?checks.clients:checks.test_clients;
                    std::string value=argv[i++];
                    if (flag=="--target" && value=="host") value.clear();
                    if (std::find(values.begin(),values.end(),value)==values.end()) values.push_back(std::move(value));
                }
                else if (flag=="--ca-file" && options.ca_file.empty() && i<argc && *argv[i])
                    options.ca_file=argv[i++];
                else if (flag=="--credential-helper" && i+1<argc &&
                         options.helpers.emplace(argv[i],argv[i+1]).second) i+=2;
                else {usage(); return 2;}
            }
            if (command=="registry-add") {
                if (i!=argc-2) {usage(); return 2;}
                if (checks.targets.empty()) checks.targets.emplace_back();
                bool added=PackageGraph::add_release(argv[i],argv[i+1],std::move(options),project,checks);
                std::cout<<(added?"Added release":"Release unchanged")<<'\n';
                return 0;
            }
            if (i!=argc-1) {usage(); return 2;}
            PackageGraph graph(argv[i],update?PackageGraph::Lock::Update:PackageGraph::Lock::Fetch,
                               std::move(options));
            std::cout<<(graph.fetch()?"Updated Git sources":"Git sources unchanged")<<'\n';
            return 0;
        }
        if (command=="lock") {
            const bool check=std::string_view(argv[2])=="--check";
            if (argc!=(check?4:3)) {usage(); return 2;}
            PackageGraph graph(argv[check?3:2],check?PackageGraph::Lock::Required:PackageGraph::Lock::Refresh);
            const bool changed=graph.lock(check);
            std::cout<<(changed?"Updated ":"Verified ")<<graph.lock_path()<<'\n';
            return 0;
        }
        if (command=="check-release") {
            if (argc<4 || (argc-4)%3) {usage(); return 2;}
            ReleaseClients clients;
            for (int i=4;i<argc;i+=3) {
                if (std::string_view(argv[i])!="--client") {usage(); return 2;}
                clients[argv[i+1]].emplace_back(argv[i+2]);
            }
            return check_release(argv[2],argv[3],clients,project,project_diagnostic);
        }
        if (command=="check-api") {
            if (argc<4 || argc%2) {usage(); return 2;}
            const bool components=argc>4 && std::string_view(argv[4])=="--component";
            for (int i=4;i<argc;i+=2)
                if (std::string_view(argv[i])!=(components?"--component":"--client")) {usage(); return 2;}
            return components?check_component_api(argc,argv,project):check_api(argc,argv,project);
        }
        auto lock_mode=PackageGraph::Lock::Auto;
        std::string manifest;
        if (argc>=3 && std::string_view(argv[2])=="--package") {
            if (argc<(optional_input?4:5) || !*argv[3]) {usage(); return 2;}
            manifest=argv[3];
            argc-=2;
            argv+=2;
            if (argc>=3 && std::string_view(argv[2])=="--locked") {
                if (argc<4 && !optional_input) {usage(); return 2;}
                lock_mode=PackageGraph::Lock::Required;
                --argc;
                ++argv;
            }
        }
        const bool emit_process=command=="emit-process";
        bool elide=false;
        bool optimize_data=false,optimize_lengths=false;
        bool reserve_growth=false,reserve_blobs=false;
        std::string build_target;
        std::optional<NativeOptimization> optimization;
        bool session=false;
        ModelOptions model;
        bool explain_checks=false;
        auto test_mode=TestMode::Interpret;
        std::optional<std::uint64_t> shrink_attempts;
        std::optional<std::string_view> sample_type;
        std::optional<std::size_t> cache_budget;
        std::vector<ProofTarget> proofs;
        bool cached=false;
        if (emit_process || command=="shrink" || command=="prove" || command=="test" || command=="check" || command=="start" || command=="start-jit" || command=="run" || command=="jit" || command=="build") {
            // Consume only driver options before the source. Everything
            // after the path belongs to the invoked program or function.
            int first=2;
            for (;first<argc;++first) {
                std::string_view option=argv[first];
                if (command=="test" && option=="--cached") {
                    if (cached) throw Diagnostic("E_ARGUMENT","duplicate --cached");
                    cached=true;
                    continue;
                }
                if (command=="test" && option=="--prove") {
                    if (first+2>=argc || !*argv[first+1] || !*argv[first+2] ||
                        std::string_view(argv[first+1]).starts_with("--") ||
                        std::string_view(argv[first+2]).starts_with("--"))
                        throw Diagnostic("E_ARGUMENT","expected --prove <file> <function|type>");
                    proofs.push_back({argv[first+1],argv[first+2]});
                    first+=2;
                    continue;
                }
                if (command=="prove" && option=="--checks") {
                    if (explain_checks) throw Diagnostic("E_ARGUMENT","duplicate --checks");
                    explain_checks=true;
                    continue;
                }
                if (command=="prove" && option=="--model") {
                    if (model.enabled) throw Diagnostic("E_ARGUMENT","duplicate --model");
                    model.enabled=true;
                    continue;
                }
                if (command=="prove" && (option=="--states" || option=="--depth" || option=="--sample")) {
                    auto& slot=option=="--states"?model.states:option=="--depth"?model.depth:model.sample;
                    if (slot || ++first>=argc) throw Diagnostic("E_ARGUMENT","expected one "+std::string(option)+" N");
                    slot=positive_budget(argv[first]);
                    continue;
                }
                if (command=="shrink" && option=="--samples") {
                    if (sample_type || ++first>=argc || !*argv[first])
                        throw Diagnostic("E_ARGUMENT","expected one --samples type");
                    sample_type=argv[first];
                    continue;
                }
                if (command=="shrink" && option=="--attempts") {
                    if (shrink_attempts || ++first>=argc) throw Diagnostic("E_ARGUMENT","expected one --attempts N");
                    shrink_attempts=positive_budget(argv[first]);
                    continue;
                }
                if (command=="build" && option=="--target") {
                    if (!build_target.empty() || ++first>=argc)
                        throw Diagnostic("E_ARGUMENT","expected one --target name");
                    std::string_view name=argv[first];
                    build_target=objects::resolve_process(name);
                    const bool platform=name.starts_with("linux-") || name.starts_with("windows-") ||
                        name.starts_with("android-") || name.starts_with("plan9-") ||
                        name.starts_with("macos-") || name=="openbsd-x64";
                    if (name!="macos-universal" && (!platform || build_target==name))
                        throw Diagnostic("E_TARGET","unsupported build target (see syntrel build --help)");
                } else if (auto* check=data_check(option);command=="check" && check) {
                    if (bounds.contains(check->bound) || ++first>=argc || !*argv[first] || argv[first][0]=='-')
                        throw Diagnostic("E_ARGUMENT","expected one "+std::string(option)+" <function>");
                    bounds.emplace(check->bound,argv[first]);
                } else if ((command=="check" || command=="start" || command=="start-jit" || command=="build") &&
                           (option=="--optimize-data" || option=="--optimize-list-lengths")) {
                    auto& enabled=option=="--optimize-data"?optimize_data:optimize_lengths;
                    if (enabled) throw Diagnostic("E_ARGUMENT","duplicate "+std::string(option));
                    enabled=true;
                } else if ((command=="check" || command=="start-jit" || command=="build") &&
                           option=="--reserve-list-growth") {
                    if (reserve_growth) throw Diagnostic("E_ARGUMENT","duplicate --reserve-list-growth");
                    reserve_growth=true;
                } else if ((command=="check" || command=="start-jit" || command=="build") &&
                           option=="--reserve-blob-growth") {
                    if (reserve_blobs) throw Diagnostic("E_ARGUMENT","duplicate --reserve-blob-growth");
                    reserve_blobs=true;
                } else if ((emit_process || command=="build") && option=="--elide-proven") {
                    if (elide) throw Diagnostic("E_ARGUMENT","duplicate --elide-proven");
                    elide=true;
                } else if ((emit_process || command=="build" || command=="start-jit") && option.starts_with("-O")) {
                    if (optimization) throw Diagnostic("E_ARGUMENT","duplicate optimization level");
                    optimization=parse_optimization(option);
                } else if (option=="--cache-bytes") {
                    if (cache_budget || first+1>=argc)
                        throw Diagnostic("E_ARGUMENT","expected one --cache-bytes N option");
                    std::string_view text=argv[++first];
                    std::size_t bytes{};
                    auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),bytes);
                    if (error!=std::errc{} || end!=text.data()+text.size())
                        throw Diagnostic("E_ARGUMENT","cache budget must be a nonnegative decimal integer fitting the host size");
                    cache_budget=bytes;
                } else if ((command=="test" || command=="shrink") &&
                           (option=="--jit" || option=="--aot" || (command=="test" && option=="--both"))) {
                    if (test_mode!=TestMode::Interpret)
                        throw Diagnostic("E_ARGUMENT",command=="shrink"?"select at most one of --jit and --aot":
                                         "select at most one of --jit, --both and --aot");
                    test_mode=option=="--jit"?TestMode::Jit:option=="--both"?TestMode::Both:TestMode::Aot;
                } else if (command=="test" && option=="--wall-ms") {
                    if (execution.wall_ms || first+1>=argc) throw Diagnostic("E_ARGUMENT","expected one --wall-ms N");
                    execution.wall_ms=wall_limit(argv[++first]);
                } else if (command!="prove" && (command!="check" || option=="--trace" || option=="--data-cost" ||
                           (option.starts_with("--") && memory_option(option.substr(2)))) && read_budget(first)) continue;
                else if (option=="--session" && (command=="test" || command=="build" || command=="check" || command=="prove") && !session) session=true;
                else if (option=="--") {
                    if (optional_entry && first+1==argc) {usage(); return 2;}
                    ++first;
                    break;
                }
                else break;
            }
            argc-=first-2;
            argv+=first-2;
            if (argc<3 && !optional_input) {usage(); return 2;}
        }
        if (explain_checks && (model.enabled || session))
            throw Diagnostic("E_ARGUMENT","use prove --checks without --model or --session");
        if ((!model.enabled && (model.states || model.depth || model.sample)) ||
            (model.enabled && (session || (model.sample && model.depth))))
            throw Diagnostic("E_ARGUMENT","use prove --model [--depth N|--sample N] [--states N] without --session");
        NativeOptions process_options;
        if (command=="check" && !data_cost)
            for (const auto& option:memory_options)
                if (budgets.contains(option.name))
                    throw Diagnostic("E_ARGUMENT","check --"+std::string(option.name)+" requires --data-cost");
        if (session && !bounds.empty())
            throw Diagnostic("E_ARGUMENT","data bounds require a single check without --session");
        if (session && !build_target.empty())
            throw Diagnostic("E_ARGUMENT","--target cannot be combined with --session");
        if (command=="check" && reserve_growth && !data_cost)
            throw Diagnostic("E_ARGUMENT","check --reserve-list-growth requires --data-cost");
        if (command=="check" && reserve_blobs && !data_cost)
            throw Diagnostic("E_ARGUMENT","check --reserve-blob-growth requires --data-cost");
        // Expand once after parsing so overlapping switches are order-independent.
        // The interpreter shares the MIR pass but has no native buffers.
        if (optimize_data) {
            optimize_lengths=true;
            if (command=="start-jit" || command=="build" || (command=="check" && data_cost))
                reserve_growth=reserve_blobs=true;
        }
        process_options.reserve_list_growth=reserve_growth;
        process_options.reserve_blob_growth=reserve_blobs;
        process_options.target=build_target;
        process_options.process_limits=execution;
        if (data_cost && command=="build") process_options.process_limits.trace_calls=true;
        if (optimization) process_options.optimization=*optimization;
        if (cached && session)
            throw Diagnostic("E_ARGUMENT","use test --cached without --session");
        if (cache_budget && !session)
            throw Diagnostic("E_ARGUMENT","--cache-bytes requires test --session, check --session, prove --session or build --session");
        if (session) {
            if (data_cost && command=="check") throw Diagnostic("E_ARGUMENT","--data-cost requires a single check without --session");
            auto budget=cache_budget.value_or(SessionLimits{}.cache_bytes);
            if (command=="test") {
                if (test_mode==TestMode::Aot || execution.wall_ms)
                    throw Diagnostic("E_ARGUMENT","use test --session without --aot or --wall-ms");
                return test_session({argv+2,static_cast<std::size_t>(argc-2)},proofs,cache_budget,manifest,lock_mode,execution,test_mode);
            }
            if (command=="prove" && argc==4) return proof_session(argv[2],argv[3],budget,manifest,lock_mode);
            if (command=="check" && argc<=3) return project_session(argc==3?argv[2]:nullptr,budget,manifest,lock_mode,{},process_options,false,false,optimize_lengths);
            if (command=="build" && argc==4) return project_session(argv[2],budget,manifest,lock_mode,argv[3],process_options,elide,data_cost,optimize_lengths);
            usage();
            return 2;
        }
        std::optional<PackageGraph> packages;
        if (!manifest.empty()) packages.emplace(manifest,lock_mode);
        if (command=="test" && execution.wall_ms && test_mode!=TestMode::Aot)
            throw Diagnostic("E_ARGUMENT","test --wall-ms requires --aot");
        if (command=="test") {
            const auto* graph=packages?&*packages:nullptr;
            std::optional<CheckCache> cache;
            if (cached) cache.emplace(execution,static_cast<unsigned>(test_mode),test_mode==TestMode::Aot);
            auto* disk=cache?&*cache:nullptr;
            int status=run_tests({argv+2,static_cast<std::size_t>(argc-2)},graph,execution,test_mode,disk);
            for (auto& proof:proofs) {
                std::cout<<"PROOF "<<proof.path<<" "<<proof.name<<'\n';
                if (!proof.run(graph,0,nullptr,disk)) status=1;
            }
            if (disk) disk->save();
            return status;
        }
        bool specialize=false;
        if (command=="build-bundle" || command=="build-component") {
            int first=2;
            for (;first<argc;++first) {
                std::string_view option=argv[first];
                if (command=="build-bundle" && read_budget(first)) continue;
                if (option=="--trace") {
                    if (execution.trace_calls) throw Diagnostic("E_ARGUMENT","duplicate --trace");
                    execution.trace_calls=true;
                } else if (command=="build-bundle" && option=="--cpu-specialized") {
                    if (specialize) throw Diagnostic("E_ARGUMENT","duplicate --cpu-specialized");
                    specialize=true;
                } else if (option=="--") {++first;break;}
                else break;
            }
            argc-=first-2;
            argv+=first-2;
        }
        if (command=="build-bundle") {
            const int output=2;
            if (argc<=output+1) {usage(); return 2;}
            if (argc-output-1>SYNTREL_BUNDLE_MAX_PROFILES)
                throw Diagnostic("E_ARGUMENT","too many bundle profiles");
            std::vector<std::string_view> profiles(argv+output+1,argv+argc);
            build_bundle(argv[output],profiles,project,packages?&*packages:nullptr,specialize,execution);
            return 0;
        }
        bool report=false,stack_guard=false;
        std::optional<std::string_view> export_label;
        if (command=="emit-object" || command=="emit-entry") {
            const int first=command=="emit-object"?5:4;
            if (argc>=first && (std::string_view(argv[first-1])=="--report" ||
                               std::string_view(argv[first-1])=="--stack-guard" ||
                               std::string_view(argv[first-1])=="--export"))
                throw Diagnostic("E_ARGUMENT","missing object output path");
            int positional=first;
            for (int i=first;i<argc;++i) {
                const std::string_view arg=argv[i];
                if (arg=="--report") {
                    if (report) throw Diagnostic("E_ARGUMENT","duplicate --report");
                    report=true;
                } else if (arg=="--stack-guard") {
                    if (stack_guard) throw Diagnostic("E_ARGUMENT","duplicate --stack-guard");
                    stack_guard=true;
                } else if (arg=="--export") {
                    if (export_label) throw Diagnostic("E_ARGUMENT","duplicate --export");
                    if (++i==argc) throw Diagnostic("E_ARGUMENT","missing --export label");
                    export_label=argv[i];
                } else argv[positional++]=argv[i];
            }
            if (argc>=first) argc=positional;
        }
        const bool mobile=command=="build-xcframework" || command=="build-aar";
        const bool component=mobile || command=="check-component" || command=="build-component" || command=="run-component" || command=="component-session";
        if (((mobile || command=="build-component" || command=="check-component") && argc!=5)
            || (command=="run-component" && argc<5)
            || (command=="component-session" && argc<6)
            || (command=="check" && argc>3)
            || (command=="shrink" && argc!=5 && !(sample_type && argc==4))
            || (command=="samples" && argc!=4 && argc!=5)
            || (command=="prove" && argc!=4)
            || ((command=="effects" || command=="step-bound") && argc>4)
            || ((command=="run" || command=="jit") && argc<4)
            || ((command=="emit-ir" || command=="step-graph") && argc!=4)
            || (command=="emit-object" && (argc<5 || argc>6))
            || ((emit_process || command=="emit-entry") && (argc<4 || argc>5))
            || (command=="build" && argc!=4)
            || (!emit_process && !component && command!="shrink" && command!="samples" && command!="check" && command!="prove" && command!="effects" && command!="run" && command!="jit" && command!="emit-ir" && command!="step-graph" && command!="step-bound" && command!="emit-object" && command!="emit-entry" && command!="start" && command!="start-jit" && command!="build")) {
            usage(); return 2;
        }
        path=optional_entry || command=="build"
            ?program_path(argc>=3?argv[2]:nullptr,packages?&*packages:nullptr):argv[2];
        const auto limits=frontend::local_input;
        auto functions=project.load(path,limits,packages?&*packages:nullptr);
        if (command=="prove") {
            if (explain_checks) {
                auto module=hir::compile(functions,{limits.numeric,limits.nesting});
                const auto& fn=module.function(project.name_for_command(argv[3]));
                std::vector<detail::CheckExplanation> checks;
                detail::verify_native_checks(fn,&checks);
                std::map<std::string,std::vector<std::size_t>> lines;
                auto position=[&](const Span& span) {
                    auto source=project.sources().find(span.file);
                    if (source==project.sources().end() || span.begin>source->second.size())
                        return span.file+"@"+std::to_string(span.begin);
                    auto& starts=lines[span.file];
                    if (starts.empty()) {
                        starts.push_back(0);
                        for (std::size_t i=0;i<source->second.size();++i)
                            if (source->second[i]=='\n') starts.push_back(i+1);
                    }
                    const auto line=std::upper_bound(starts.begin(),starts.end(),span.begin)-starts.begin();
                    const auto column=span.begin-starts[line-1]+1;
                    return span.file+":"+std::to_string(line)+":"+std::to_string(column);
                };
                for (const auto& item:checks) {
                    std::cout<<position(item.site)<<" "<<(item.removed?"removed ":"kept ")<<item.kind<<" ("<<item.reason<<")";
                    for (const auto& contract:item.contracts) std::cout<<" requires at "<<position(contract);
                    for (const auto& branch:item.branches) std::cout<<" branch at "<<position(branch);
                    std::cout<<'\n';
                }
                if (checks.empty()) std::cout<<"no supported native checks in "<<argv[3]<<'\n';
                return 0;
            }
            if (model.enabled)
                return prove_model(hir::compile(functions,{limits.numeric,limits.nesting}),project,argv[3],model,
                    [&](const Diagnostic& d){show_project_diagnostic(d,project,execution.trace_calls);});
            ProofSnapshot empty;
            ProofRequest request(empty,0);
            return run_proof(project,std::move(functions),argv[3],request);
        }
        auto module=hir::compile(functions,{limits.numeric,limits.nesting});
        if (command=="samples") {
            header_samples(std::cout,functions,project.root_module(),argv[3],
                           argc==5?std::optional<std::string_view>{argv[4]}:std::nullopt);
            return 0;
        }
        if (optimize_lengths) detail::optimize_list_lengths(module);
        if (command=="check") {
            for (const auto& check:detail::data_checks) if (bounds.contains(check.bound)) {
                const auto& root=module.function(project.name_for_command(bounds.at(check.bound)));
                auto count=detail::check_data_bound(module,root,check);
                std::cout<<check.summary<<": "<<display_symbol(root.name)
                         <<" (functions checked: "<<count<<")\n";
            }
            auto live_limits=ExecutionLimits::application();
            for (const auto& option:memory_options)
                if (budgets.contains(option.name)) live_limits.*option.field=execution.*option.field;
            if (data_cost) show_data_plan(module,project,budgets.contains("list-work-bytes")?
                std::optional{execution.list_work_bytes}:std::nullopt,
                budgets.contains("list-elements")?std::optional{execution.list_elements}:std::nullopt,reserve_growth,
                budgets.contains("blob-bytes")?std::optional{execution.blob_bytes}:std::nullopt,reserve_blobs,optimize_lengths,live_limits);
            std::cout<<"OK: "<<module.get().functions.size()<<" functions\n";
            return 0;
        }
        if (command=="effects") {
            auto show=[](const Function& f) {
                std::cout<<display_symbol(f.name)<<": inferred "<<effects_str(f.inferred_effects)<<"; "
                    <<(f.effect_upper?"upper bound ":"published ")<<effects_str(f.published_effects())<<'\n';
            };
            if (argc==4) show(module.function(project.name_for_command(argv[3])));
            else for (const auto& f:module.get().functions) show(f);
            return 0;
        }
        const auto removed=elide?elide_proven_ranges(module):0;
        if (command=="build") {
            build_project(module,project,path,argv[3],nullptr,process_options,data_cost);
            if (elide) std::cout<<"Proven range postconditions removed: "<<removed<<'\n';
            return 0;
        }
        if (command=="start" || command=="start-jit") {
            const auto& f=module.entrypoint();
            const int first_arg=std::min(argc,3);
            auto valid=validate_entry_arguments(f,argc-first_arg,argv+first_arg);
            process_output.enable(execution.output_timeout_ms);
            const auto sink=process_output.sink();
            auto prepare=[] {
                if (!process_host::prepare_console()) throw Diagnostic("E_IO","cannot configure console pipe error handling");
            };
            if (command=="start-jit") {
                if (data_cost) process_options.process_limits.trace_calls=true;
                auto program=data_cost?JitProgram::compile_profiled_process(module,process_options):
                                       JitProgram::compile_process(module,process_options);
                DataCosts costs;
                std::vector<uint8_t> packed;
                if (!f.parameters.empty()) packed=process_host::pack_argv(argc-first_arg,argv+first_arg,valid);
                if (program.entry().io_runtime) prepare();
                process_deadline.start(execution.wall_ms);
                ExecutionMetrics metrics;
                syntrel_process_outcome outcome{};
                try {
                    outcome=program.execute_process(packed,program.entry().io_runtime?&sink:nullptr,
                                                    data_cost?&metrics:nullptr,data_cost?&costs:nullptr);
                } catch (const Diagnostic&) {
                    process_deadline.stop();
                    if (data_cost) show_data_costs(costs,metrics,project,true,true);
                    throw;
                }
                process_deadline.stop();
                if (data_cost) show_data_costs(costs,metrics,project,false,true);
                return entry_status(f.result,outcome);
            }
            auto args=entry_arguments(f,argc-first_arg,argv+first_arg);
            if (f.inferred_effects&effect_io) prepare();
            process_deadline.start(execution.wall_ms);
            if (data_cost) execution.trace_calls=true;
            ExecutionMetrics metrics;
            DataCosts costs;
            auto run=[&] {
                try {
                    return interpret(module,f.name,args,execution,data_cost?&metrics:nullptr,&sink,
                                     FileAccess::LocalWithStdin,ProcessAccess::Local,data_cost?&costs:nullptr);
                } catch (const Diagnostic&) {
                    process_deadline.stop();
                    if (data_cost) show_data_costs(costs,metrics,project,true);
                    throw;
                }
            };
            auto value=run();
            auto status=entry_status(f.result,entry_projection(value));
            process_deadline.stop();
            if (data_cost) show_data_costs(costs,metrics,project,false);
            return status;
        }
        if (command=="step-bound") {
            const auto name=argc==4?project.name_for_command(argv[3]):module.entrypoint().name;
            const auto bound=step_bound(module,name);
            std::cout<<"steps\t"<<bound.steps<<"\ncall_depth\t"<<bound.call_depth<<'\n';
            return 0;
        }
        const bool entry=emit_process || command=="emit-entry";
        auto name=entry?module.entrypoint().name:project.name_for_command(argv[3]);
        const auto& f=module.function(name);
        if (f.implicit_script && !entry)
            throw Diagnostic("E_FUNCTION","root script has no named callable entry; use start, start-jit or build",f.span);
        check_entry_identity(f);
        if (command=="shrink") {
            ShrinkInput input;
            input.type=sample_type;
            if (!sample_type) input.bytes=argument(argv[4],Type::bytes(),0).data.bytes();
            else if (argc==5) input.selector=argv[4];
            auto dependencies=test_mode==TestMode::Aot?project_dependencies(project,path):std::vector<ProcessSourceFile>{};
            shrink_property(std::cout,std::cerr,module,functions,project.root_module(),f,argv[3],
                            std::move(input),execution,shrink_attempts.value_or(4096),test_mode,
                            {path,project.source(path),dependencies});
            return 0;
        }
        if (mobile) {
            project.protect_output(argv[4]);
            build_mobile(command=="build-aar",module,name,argv[4]);
        } else if (command=="build-component") {
            project.protect_output(argv[4]);
            auto dependencies=project_dependencies(project,path);
            build_component(module,name,{path,project.source(path),dependencies},argv[4],execution.trace_calls);
        } else if (command=="check-component") {
            check_component(f,argv[4]);
            std::cout<<"OK: checked 1 component v1 contract\n";
        } else if (command=="run-component") {
            auto args=call_arguments(f,argc-5,argv+5);
            std::cout<<NativeComponent(f,argv[4]).execute(args).str()<<'\n';
        } else if (command=="component-session") {
            return component_session(f,project,argv[4],argv[5],call_arguments(f,argc-6,argv+6),functions);
        } else if (command=="run" || command=="jit") {
            auto args=call_arguments(f,argc-4,argv+4);
            if (command=="jit")
                std::cout<<JitProgram::compile(module,name,process_options).execute(args,execution).str()<<'\n';
            else std::cout<<interpret(module,name,args,execution).str()<<'\n';
        } else if (command=="step-graph") {
            std::cout<<step_graph(module,name);
        } else if (command=="emit-ir") {
            std::cout<<emit_llvm_ir(module,name).text;
        } else {
            auto options=process_options;
            int output_index=entry?3:4;
            if (argc==output_index+2)
                options.target=emit_process?objects::resolve_process(argv[output_index+1]):
                                            objects::resolve(argv[output_index+1]);
            project.protect_output(argv[output_index]);
            std::ostringstream details;
            auto bytes=[&] {
                if (!emit_process) {
                    auto object=stack_guard?emit_stack_object(module,name,options,export_label):
                                export_label?emit_named_object(module,name,*export_label,options):
                                emit_object(module,name,options);
                    if (report) objects::report(details,object);
                    return std::move(object.object);
                }
                auto dependencies=project_dependencies(project,path);
                return emit_process_object(module,options,{path,project.source(path),dependencies}).object;
            }();
            std::ofstream out(argv[output_index],std::ios::binary|std::ios::trunc);
            if (!out) throw Diagnostic("E_IO","cannot open object output");
            out.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
            out.close();
            if (!out) throw Diagnostic("E_IO","cannot write object output");
            if (report) std::cout<<details.str();
        }
        return 0;
    } catch (const Diagnostic& d) {
        show_project_diagnostic(d,project,execution.trace_calls);
        return 1;
    } catch (const std::exception& e) {
        std::cerr<<"error[E_INTERNAL]: "<<e.what()<<'\n';
        return 1;
    }
}
