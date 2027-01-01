#include "inferred_errors.hpp"
#include "lang/call_trace.hpp"
#include "lang/native_status.hpp"
#include "lang/jit.hpp"
#include "lang/bigint_runtime.h"
#include "lang/float_runtime.h"
#include "lang/blob_runtime.h"
#include "lang/file_runtime.h"
#include "lang/task_runtime.h"
#include "lang/child_process.h"
#include "lang/console_runtime.h"
#include "lang/list_runtime.h"
#include "native_internal.hpp"
#include "native_call.hpp"

#include <llvm/ExecutionEngine/Orc/AbsoluteSymbols.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include "lang/stack_bounds.hpp"
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/Support/Process.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/Error.h>

#include <cstring>
#include <limits>
#include <mutex>

namespace lang {
namespace {
[[noreturn]] void jit_error(std::string phase,llvm::Error error,Span span={}) {
    throw Diagnostic("E_JIT",std::move(phase)+": "+llvm::toString(std::move(error)),std::move(span));
}
struct MemoryState {
    const std::uint64_t limit;
    mutable std::mutex mutex;
    JitMemoryStats stats;
    bool rejected{};
    std::string last_error;
    explicit MemoryState(std::uint64_t max):limit(max) {}
    bool reserve(std::uint64_t bytes) {
        std::lock_guard lock(mutex);
        if (bytes>limit-stats.charged_bytes) { rejected=true; return false; }
        stats.charged_bytes+=bytes;
        stats.peak_bytes=std::max(stats.peak_bytes,stats.charged_bytes);
        ++stats.live_allocations;
        return true;
    }
    void release(std::uint64_t bytes,std::uint64_t count=1) {
        std::lock_guard lock(mutex);
        stats.charged_bytes-=bytes;
        stats.live_allocations-=count;
    }
    JitMemoryStats snapshot() const {
        std::lock_guard lock(mutex);
        return stats;
    }
    void report(llvm::Error error) {
        auto text=llvm::toString(std::move(error));
        std::lock_guard lock(mutex);
        last_error=std::move(text);
    }
};
class BoundedMemory final : public llvm::jitlink::JITLinkMemoryManager {
    struct Record {
        FinalizedAlloc allocation;
        std::uint64_t bytes{};
    };
    class Flight final : public InFlightAlloc {
        std::shared_ptr<MemoryState> state_;
        std::unique_ptr<Record> record_;
        bool reserved_{true};
        void release_charge() {
            if (reserved_) { state_->release(record_->bytes); reserved_=false; }
        }
    public:
        std::unique_ptr<InFlightAlloc> delegate;
        Flight(std::shared_ptr<MemoryState> state,std::uint64_t bytes)
            :state_(std::move(state)),record_(std::make_unique<Record>()) { record_->bytes=bytes; }
        ~Flight() override { release_charge(); }
        void abandon(OnAbandonedFunction callback) override {
            delegate->abandon([this,callback=std::move(callback)](llvm::Error error) mutable {
                // An unsuccessful release is not evidence that the mapping
                // was reclaimed. Keep its charge conservative.
                if (error) reserved_=false;
                else release_charge();
                callback(std::move(error));
            });
        }
        void finalize(OnFinalizedFunction callback) override {
            delegate->finalize([this,callback=std::move(callback)](llvm::Expected<FinalizedAlloc> result) mutable {
                if (!result) {
                    release_charge();
                    callback(result.takeError());
                    return;
                }
                record_->allocation=std::move(*result);
                reserved_=false;
                // FinalizedAlloc is an opaque token: wrap the real allocator
                // token so the charge can be reclaimed on deallocation.
                callback(FinalizedAlloc(llvm::orc::ExecutorAddr::fromPtr(record_.release())));
            });
        }
    };
    std::shared_ptr<MemoryState> state_;
    std::uint64_t page_;
    llvm::jitlink::InProcessMemoryManager delegate_;
public:
    BoundedMemory(std::shared_ptr<MemoryState> state,std::uint64_t page)
        :state_(std::move(state)),page_(page),delegate_(page) {}
    void allocate(const llvm::jitlink::JITLinkDylib* jd,llvm::jitlink::LinkGraph& graph,
                  OnAllocatedFunction callback) override {
        llvm::jitlink::BasicLayout layout(graph);
        auto sizes=layout.getContiguousPageBasedLayoutSizes(page_);
        if (!sizes) { callback(sizes.takeError()); return; }
        auto bytes=sizes->total();
        if (!state_->reserve(bytes)) {
            callback(llvm::createStringError("JIT mapped segment budget exhausted"));
            return;
        }
        std::unique_ptr<Flight> flight;
        try { flight=std::make_unique<Flight>(state_,bytes); }
        catch (const std::bad_alloc&) {
            state_->release(bytes);
            callback(llvm::createStringError("cannot allocate JIT accounting record"));
            return;
        }
        delegate_.allocate(jd,graph,[flight=std::move(flight),callback=std::move(callback)](AllocResult allocation) mutable {
            if (!allocation) { callback(allocation.takeError()); return; }
            flight->delegate=std::move(*allocation);
            callback(std::unique_ptr<InFlightAlloc>(std::move(flight)));
        });
    }
    void deallocate(std::vector<FinalizedAlloc> allocations,OnDeallocatedFunction callback) override {
        std::vector<FinalizedAlloc> underlying;
        underlying.reserve(allocations.size());
        std::uint64_t bytes=0,count=0;
        for (auto& allocation:allocations) if (allocation) {
            auto record=std::unique_ptr<Record>(allocation.release().toPtr<Record*>());
            bytes+=record->bytes;
            ++count;
            underlying.push_back(std::move(record->allocation));
        }
        delegate_.deallocate(std::move(underlying),[state=state_,bytes,count,callback=std::move(callback)](llvm::Error error) mutable {
            if (!error) state->release(bytes,count);
            callback(std::move(error));
        });
    }
};
void zero_memory(void* dst,std::size_t size) { std::memset(dst,0,size); }
// A synchronous invocation owns its recorder, even when a console callback
// enters another JIT. Worker threads have their own payload contexts and
// their parent records only the task group's combined list work.
struct CostScope {
    static inline thread_local CostScope* current{};
    CostScope* previous=current;
    const NativeEntry& entry;
    DataCosts* costs;
    CostCallers callers;
    bool failed{};
    CostScope(const NativeEntry& info,DataCosts* output):entry(info),costs(output) {
        if (costs) costs->sites.clear();
        current=costs?this:nullptr;
    }
    ~CostScope() {current=previous;}
    static uint64_t push(uint32_t site) noexcept {
        return current?current->callers.push(site):0;
    }
    static void pop(uint64_t old) noexcept {
        if (current) current->callers.pop(old);
    }
    static void record(uint32_t site,const char* operation,uint32_t kind,uint64_t bytes,
                       uint64_t capacity,uint64_t copied) noexcept {
        auto* scope=current;
        if (!scope || scope->failed) return;
        // Never unwind through generated machine code.
        try {
            using K=detail::CostKind;
            auto category=static_cast<K>(kind);
            const auto& sites=scope->entry.sites;
            const auto& span=sites.at(site-1).span;
            if (bytes || category==K::Text || category==K::Bytes) {
                const auto& raw=sites.at(site-1).diagnostic;
                bool parameter=category==K::DetachNonlocal && raw.starts_with(list_parameter_tag);
                auto caller=parameter?scope->callers.origin(raw,[&](uint32_t id)->std::string_view {
                    return sites.at(id-1).diagnostic;
                }):scope->callers.nearest;
                auto* origin=caller?&sites.at(caller-1).span:nullptr;
                auto& row=scope->costs->record(span,operation,detail::cost_mode(category),bytes,origin,parameter);
                row.buffers.add(category,bytes,capacity,copied);
                if (category==K::DetachShared || category==K::DetachNonlocal || category==K::Materialize)
                    row.explain(sites.at(site-1).list_hints(category==K::DetachNonlocal));
            }
        } catch (...) {scope->failed=true;}
    }
};
void register_symbols(llvm::orc::LLJIT& jit,bool bigint,bool blob,bool list,bool io,bool floating,bool files,bool capture) {
    llvm::orc::SymbolMap symbols;
    auto add=[&](const char* name,auto* function) {
        symbols[jit.mangleAndIntern(name)]={llvm::orc::ExecutorAddr::fromPtr(function),
            llvm::JITSymbolFlags::Exported|llvm::JITSymbolFlags::Callable};
    };
    // Explicit, small allowlist of possible target codegen helpers. No
    // arbitrary process-symbol generator or user FFI in this MIR fragment.
    add("memcpy",&std::memcpy);
    add("memmove",&std::memmove);
    add("memset",&std::memset);
    add("memcmp",&std::memcmp);
    add("bzero",&zero_memory);
    add("syntrel_profile_cost",&CostScope::record);
    add("syntrel_profile_push",&CostScope::push);
    add("syntrel_profile_pop",&CostScope::pop);
    add("syntrel_process_failure_v2",&detail::ProcessFailure::record);
    add("syntrel_trace_exchange",&detail::CallTrace::exchange);
    add("syntrel_stack_floor",&detail::stack_floor);
    add("syntrel_trace_join",&detail::CallTrace::join);
    add("syntrel_trace_frame",&detail::CallTrace::record);
    add("syntrel_jit_result",&detail::syntrel_jit_result);
    if (bigint) {
#define REGISTER(name) add(#name,&name)
        REGISTER(syntrel_big_context_create);
        REGISTER(syntrel_big_context_bits);
        REGISTER(syntrel_big_context_destroy);
        REGISTER(syntrel_big_status);
        REGISTER(syntrel_big_live_error);
        REGISTER(syntrel_big_live);
        REGISTER(syntrel_big_peak);
        REGISTER(syntrel_big_payload);
        REGISTER(syntrel_big_encoded_size);
        REGISTER(syntrel_big_from_bits);
        REGISTER(syntrel_big_decode);
        REGISTER(syntrel_big_encode);
        REGISTER(syntrel_big_unary);
        REGISTER(syntrel_big_add_constant);
        REGISTER(syntrel_big_product_or_division_constant);
        REGISTER(syntrel_big_division_finish);
        REGISTER(syntrel_big_binary);
        REGISTER(syntrel_big_shift);
        REGISTER(syntrel_big_compare);
        REGISTER(syntrel_big_compare_constant);
        REGISTER(syntrel_big_write_fixed);
        REGISTER(syntrel_big_range_advance);
        REGISTER(syntrel_big_range_advance_fixed);
        REGISTER(syntrel_big_range_advance_by);
        REGISTER(syntrel_big_range_advance_fixed_by);
        REGISTER(syntrel_big_negative);
        REGISTER(syntrel_big_to_decimal);
        REGISTER(syntrel_big_count);
        REGISTER(syntrel_big_transfer);
        if (list) REGISTER(syntrel_big_domain);
#undef REGISTER
    }
    if (blob) {
#define REGISTER(name) add(#name,&name)
        REGISTER(syntrel_blob_context_create_v2);
        REGISTER(syntrel_blob_context_destroy);
        REGISTER(syntrel_blob_status);
        REGISTER(syntrel_blob_byte_error);
        REGISTER(syntrel_blob_live_error);
        REGISTER(syntrel_blob_live);
        REGISTER(syntrel_blob_peak);
        REGISTER(syntrel_blob_payload);
        REGISTER(syntrel_blob_encoded_size);
        REGISTER(syntrel_blob_from_bytes);
        REGISTER(syntrel_blob_decode);
        REGISTER(syntrel_blob_encode);
        REGISTER(syntrel_blob_concat);
        REGISTER(syntrel_blob_concat_reserved);
        REGISTER(syntrel_blob_join_list);
        REGISTER(syntrel_blob_join);
        REGISTER(syntrel_blob_from_integer);
        REGISTER(syntrel_blob_index);
        REGISTER(syntrel_blob_slice);
        REGISTER(syntrel_blob_decode_range);
        REGISTER(syntrel_blob_from_scalar);
        REGISTER(syntrel_blob_compare);
        REGISTER(syntrel_blob_byte_length);
        REGISTER(syntrel_blob_find);
        REGISTER(syntrel_blob_find_range);
        REGISTER(syntrel_blob_find_range_literal);
        REGISTER(syntrel_blob_find_byte_range);
        REGISTER(syntrel_blob_find_text_offset);
        REGISTER(syntrel_blob_rfind);
        REGISTER(syntrel_blob_find_any);
        REGISTER(syntrel_blob_find_any_range);
        REGISTER(syntrel_blob_skip_any);
        REGISTER(syntrel_blob_skip_any_range);
        REGISTER(syntrel_blob_json_quote);
        REGISTER(syntrel_blob_json_read);
        REGISTER(syntrel_blob_count_byte);
        REGISTER(syntrel_blob_data);
        REGISTER(syntrel_blob_capacity);
        REGISTER(syntrel_blob_shares_storage);
        REGISTER(syntrel_blob_scalar_length);
        REGISTER(syntrel_blob_text_next);
        REGISTER(syntrel_blob_parse_int);
        REGISTER(syntrel_blob_matches_edge);
        REGISTER(syntrel_blob_strip);
        REGISTER(syntrel_blob_split_once);
        REGISTER(syntrel_blob_text_slice);
        REGISTER(syntrel_blob_trim);
        REGISTER(syntrel_blob_ascii_lower);
        REGISTER(syntrel_blob_eq_ignore_ascii_case);
        REGISTER(syntrel_blob_find_literal);
        REGISTER(syntrel_blob_matches_literal);
        REGISTER(syntrel_blob_strip_literal);
        REGISTER(syntrel_blob_split_literal);
        REGISTER(syntrel_blob_eq_ascii_range);
        REGISTER(syntrel_blob_eq_ascii_range_literal);
        REGISTER(syntrel_blob_eq_literal);
        REGISTER(syntrel_blob_eq_ascii_literal);
        REGISTER(syntrel_blob_text_bounds);
        REGISTER(syntrel_blob_text_bounds_wide);
        REGISTER(syntrel_blob_previous_field);
        REGISTER(syntrel_blob_text_next_wide);
        REGISTER(syntrel_blob_is_utf8);
        REGISTER(syntrel_blob_utf8_error_offset);
        REGISTER(syntrel_blob_retain_one);
        REGISTER(syntrel_blob_release_one);
        REGISTER(syntrel_blob_retain_pair);
        REGISTER(syntrel_blob_release_pair);
        REGISTER(syntrel_blob_acquire_four);
        REGISTER(syntrel_blob_release_four);
        REGISTER(syntrel_blob_transfer);
        if (list) REGISTER(syntrel_blob_domain);
#undef REGISTER
    }
    if (list) {
#define REGISTER(name) add(#name,&name)
        REGISTER(syntrel_list_context_create);
        REGISTER(syntrel_list_context_destroy);
        REGISTER(syntrel_list_status);
        REGISTER(syntrel_list_live_error);
        REGISTER(syntrel_list_live);
        REGISTER(syntrel_list_peak);
        REGISTER(syntrel_list_work);
        REGISTER(syntrel_list_work_error);
        REGISTER(syntrel_list_blob_live_error);
        REGISTER(syntrel_list_slot_bytes);
        REGISTER(syntrel_list_detach_mode);
        REGISTER(syntrel_list_physical);
        REGISTER(syntrel_list_length);
        REGISTER(syntrel_list_encoded_size);
        REGISTER(syntrel_list_charge);
        REGISTER(syntrel_list_at);
        REGISTER(syntrel_list_project);
        REGISTER(syntrel_list_preflight_value);
        REGISTER(syntrel_list_preflight);
        REGISTER(syntrel_list_measure_slot);
        REGISTER(syntrel_list_begin);
        REGISTER(syntrel_list_put);
        REGISTER(syntrel_list_finish);
        REGISTER(syntrel_list_create);
        REGISTER(syntrel_list_repeat);
        REGISTER(syntrel_shared_create);
        REGISTER(syntrel_shared_get);
        REGISTER(syntrel_list_concat);
        REGISTER(syntrel_list_append);
        REGISTER(syntrel_list_append_owned);
        REGISTER(syntrel_list_append_reserved);
        REGISTER(syntrel_list_append_cow);
        REGISTER(syntrel_list_remove_at);
        REGISTER(syntrel_list_remove_at_cow);
        REGISTER(syntrel_list_insert);
        REGISTER(syntrel_list_insert_cow);
        REGISTER(syntrel_list_concat_cow);
        REGISTER(syntrel_list_replace_cow);
        REGISTER(syntrel_list_replace);
        REGISTER(syntrel_list_slice);
        REGISTER(syntrel_array_slice);
        REGISTER(syntrel_list_retain_one);
        REGISTER(syntrel_list_release_one);
        REGISTER(syntrel_list_retain_pair);
        REGISTER(syntrel_list_release_pair);
        REGISTER(syntrel_list_retain_triple);
        REGISTER(syntrel_list_release_triple);
        REGISTER(syntrel_list_exchange);
        REGISTER(syntrel_list_retain_mixed);
        REGISTER(syntrel_list_release_mixed);
        REGISTER(syntrel_list_transfer);
        REGISTER(syntrel_list_compare_work);
        REGISTER(syntrel_list_prescan);
#undef REGISTER
    }
    if (io) {
        add("syntrel_console_init",&syntrel_console_init);
        add("syntrel_console_write_to",&syntrel_console_write_to);
        add("syntrel_console_write",&syntrel_console_write);
    }
    if (capture) {
        add("syntrel_child_start",&syntrel_child_start);
        add("syntrel_child_pull",&syntrel_child_pull);
        add("syntrel_child_release",&syntrel_child_release);
        add("syntrel_child_pipeline_optional",&syntrel_child_pipeline_optional);
        add("syntrel_child_pipeline_bounded",&syntrel_child_pipeline_bounded);
        add("syntrel_child_capture_optional",&syntrel_child_capture_optional);
        add("syntrel_child_capture_bounded",&syntrel_child_capture_bounded);
        add("syntrel_child_pipeline",&syntrel_child_pipeline);
        add("syntrel_child_capture",&syntrel_child_capture);
        add("syntrel_child_capture_input",&syntrel_child_capture_input);
    }
    add("syntrel_task_cancel_flag",&syntrel_task_cancel_flag);
    add("syntrel_task_cancelled",&syntrel_task_cancelled);
    add("syntrel_tasks_managed",&syntrel_tasks_managed);
    add("syntrel_task_context",&syntrel_task_context);
    add("syntrel_task_copy",&syntrel_task_copy);
    add("syntrel_task_copy_status",&syntrel_task_copy_status);
    if (bigint) add("syntrel_big_task_ops",&syntrel_big_task_ops);
    if (blob) add("syntrel_blob_task_ops",&syntrel_blob_task_ops);
    if (list) add("syntrel_list_task_ops",&syntrel_list_task_ops);
    add("syntrel_tasks_run",&syntrel_tasks_run);
    if (files) {
        add("syntrel_files_group_masked",&syntrel_files_group_masked);
        add("syntrel_files_group",&syntrel_files_group);
        add("syntrel_stream_default_size",&syntrel_stream_default_size);
        add("syntrel_stdin_begin_timed",&syntrel_stdin_begin_timed);
        add("syntrel_stdin_begin",&syntrel_stdin_begin);
        add("syntrel_tcp_pair",&syntrel_tcp_pair);
        add("syntrel_tcp_blocks",&syntrel_tcp_blocks);
        add("syntrel_tcp_range",&syntrel_tcp_range);
        add("syntrel_tcp_io",&syntrel_tcp_io);
        add("syntrel_tcp_exchange",&syntrel_tcp_exchange);
        add("syntrel_stream_bind",&syntrel_stream_bind);
        add("syntrel_reader_next",&syntrel_reader_next);
        add("syntrel_stream_pull",&syntrel_stream_pull);
        add("syntrel_stream_begin",&syntrel_stream_begin);
        add("syntrel_stream_line_limited",&syntrel_stream_line_limited);
        add("syntrel_stream_line_next",&syntrel_stream_line_next);
        add("syntrel_stream_text_next",&syntrel_stream_text_next);
        add("syntrel_stream_next",&syntrel_stream_next);
        add("syntrel_stream_end",&syntrel_stream_end);
        add("syntrel_stream_end_parent",&syntrel_stream_end_parent);
        add("syntrel_files_read",&syntrel_files_read);
        add("syntrel_files_read_at",&syntrel_files_read_at);
        add("syntrel_files_read_limited",&syntrel_files_read_limited);
        add("syntrel_files_write",&syntrel_files_write);
        add("syntrel_files_commit_blocks",&syntrel_files_commit_blocks);
        add("syntrel_files_write_blocks",&syntrel_files_write_blocks);
        add("syntrel_files_commit",&syntrel_files_commit);
        add("syntrel_files_append",&syntrel_files_append);
        add("syntrel_files_write_with_sync",&syntrel_files_write_with_sync);
    }
    if (floating) {
        add("syntrel_float_enter",&syntrel_float_enter);
        add("syntrel_float_leave",&syntrel_float_leave);
        add("syntrel_float_pow",&syntrel_float_pow);
        add("syntrel_float_parse",&syntrel_float_parse);
        add("syntrel_float_format",&syntrel_float_format);
    }
    if (auto error=jit.getMainJITDylib().define(llvm::orc::absoluteSymbols(std::move(symbols))))
        jit_error("register runtime symbols",std::move(error));
}
}

struct JitProgram::Impl {
    // Synchronize admission with unload, but never hold the lock over
    // generated code. A sink may call back into this program or drop it.
    std::mutex lifecycle;
    std::size_t active{};
    struct Invocation {
        std::shared_ptr<Impl> owner;
        explicit Invocation(const std::shared_ptr<Impl>& impl):owner(impl) {
            std::lock_guard lock(owner->lifecycle);
            if (!owner->engine) throw Diagnostic("E_JIT","JIT program has been unloaded",owner->entry.span);
            ++owner->active;
        }
        ~Invocation() {
            std::lock_guard lock(owner->lifecycle);
            --owner->active;
        }
        Invocation(const Invocation&)=delete;
        Invocation& operator=(const Invocation&)=delete;
    };
    std::shared_ptr<MemoryState> memory;
    std::unique_ptr<llvm::orc::LLJIT> engine;
    NativeEntry entry;
    void* address{};
    detail::JitProcess process{};
    bool profiled{};
    std::uint64_t result_limit{};
};

JitProgram::JitProgram(std::shared_ptr<Impl> impl):impl_(std::move(impl)) {}
JitProgram::~JitProgram()=default;
JitProgram::JitProgram(JitProgram&&) noexcept=default;
JitProgram& JitProgram::operator=(JitProgram&&) noexcept=default;

JitProgram JitProgram::compile(const VerifiedModule& module,std::string_view name,NativeOptions options,JitLimits limits) {
    return compile_impl(module,name,options,limits,false);
}
JitProgram JitProgram::compile_process(const VerifiedModule& module,NativeOptions options,JitLimits limits) {
    return compile_impl(module,module.entrypoint().name,options,limits,true);
}
JitProgram JitProgram::compile_profiled_process(const VerifiedModule& module,NativeOptions options,JitLimits limits) {
    return compile_impl(module,module.entrypoint().name,options,limits,true,true);
}
JitProgram JitProgram::compile_impl(const VerifiedModule& module,std::string_view name,NativeOptions options,JitLimits limits,bool process,bool profile) {
    auto host=llvm::Triple::normalize(llvm::sys::getDefaultTargetTriple());
    if (!options.target.empty() && llvm::Triple::normalize(options.target)!=host)
        throw Diagnostic("E_TARGET","in-process JIT requires the host target; use AOT for cross-compilation");
    options.target=host;
    auto prepared=process?detail::prepare_jit_process(module,options,profile):detail::prepare_native(module,name,options,detail::ResultBuffer::Jit);
    auto tm=llvm::orc::JITTargetMachineBuilder(prepared.target->getTargetTriple());
    tm.setCPU("generic").setRelocationModel(llvm::Reloc::PIC_);
    tm.setCodeGenOptLevel(options.optimization==NativeOptimization::O0?
                          llvm::CodeGenOptLevel::None:llvm::CodeGenOptLevel::Default);
    auto page=llvm::sys::Process::getPageSize();
    if (!page) jit_error("query host page size",page.takeError(),prepared.entry.span);
    auto accounting=std::make_shared<MemoryState>(limits.mapped_bytes);
    // Scalar modules have no global constructors or implicit platform
    // initialization. Runtime functions are already native host code.
    auto engine=llvm::orc::LLJITBuilder()
        .setJITTargetMachineBuilder(std::move(tm))
        .setDataLayout(prepared.module->getDataLayout())
        .setLinkProcessSymbolsByDefault(false)
        .setMemoryManagerCreator([accounting,page_size=*page](llvm::orc::ExecutionSession&)
            -> llvm::Expected<std::unique_ptr<llvm::jitlink::JITLinkMemoryManager>> {
            return std::unique_ptr<llvm::jitlink::JITLinkMemoryManager>(new BoundedMemory(accounting,page_size));
        })
        .setPlatformSetUp(llvm::orc::setUpInactivePlatform)
        .setNumCompileThreads(0)
        .create();
    if (!engine) jit_error("create ORC session",engine.takeError(),prepared.entry.span);
    auto impl=std::make_shared<Impl>();
    impl->memory=accounting;
    impl->result_limit=limits.result_bytes;
    impl->engine=std::move(*engine);
    impl->engine->getExecutionSession().setErrorReporter([accounting](llvm::Error error) {
        accounting->report(std::move(error));
    });
    impl->entry=std::move(prepared.entry);
    register_symbols(*impl->engine,impl->entry.bigint_runtime,impl->entry.blob_runtime,impl->entry.list_runtime,impl->entry.io_runtime,impl->entry.float_runtime,impl->entry.files_runtime,impl->entry.capture_runtime);
    // Share final machine-frame accounting with AOT before ORC links the image.
    auto bytes=detail::native_object_bytes(prepared);
    auto object=llvm::MemoryBuffer::getMemBufferCopy(
        {reinterpret_cast<const char*>(bytes.data()),bytes.size()},"syntrel");
    if (auto error=impl->engine->addObjectFile(std::move(object)))
        jit_error("add verified native object",std::move(error),impl->entry.span);
    auto address=impl->engine->lookup(process?detail::jit_process_symbol:detail::native_entry_symbol(impl->entry));
    if (!address) {
        auto message=llvm::toString(address.takeError());
        std::lock_guard lock(accounting->mutex);
        if (accounting->rejected) throw Diagnostic("E_LIMIT","JIT mapped segment budget exhausted",impl->entry.span);
        if (!accounting->last_error.empty()) message+="; "+accounting->last_error;
        throw Diagnostic("E_JIT","materialize native entry: "+message,impl->entry.span);
    }
    if (!*address) throw Diagnostic("E_JIT","null native entry address",impl->entry.span);
    if (!accounting->snapshot().charged_bytes)
        throw Diagnostic("E_JIT","native entry bypassed JIT mapped segment accounting",impl->entry.span);
    impl->profiled=profile;
    if (process) impl->process=address->toPtr<detail::JitProcess>();
    else impl->address=address->toPtr<void*>();
    return JitProgram(std::move(impl));
}
const NativeEntry& JitProgram::entry() const {
    if (!impl_) throw Diagnostic("E_JIT","JIT program has been moved");
    return impl_->entry;
}
JitMemoryStats JitProgram::memory() const {
    (void)entry();
    return impl_->memory->snapshot();
}
JitMemoryStats JitProgram::unload() {
    (void)entry();
    std::lock_guard lock(impl_->lifecycle);
    if (impl_->active) throw Diagnostic("E_JIT","cannot unload a running JIT program",impl_->entry.span);
    impl_->address=nullptr;
    impl_->process=nullptr;
    impl_->engine.reset();
    auto stats=memory();
    if (stats.charged_bytes || stats.live_allocations)
        throw Diagnostic("E_JIT","JIT executable mappings were not fully released",impl_->entry.span);
    return stats;
}
Value JitProgram::execute(const std::vector<Value>& arguments,ExecutionLimits limits,ExecutionMetrics* metrics,const syntrel_console_sink* sink) const {
    if (metrics) *metrics={};
    const auto& info=entry();
    Impl::Invocation invocation(impl_);
    if (impl_->process) throw Diagnostic("E_JIT","process JIT does not return a packed value",info.span);
    return detail::execute_native(info,impl_->address,arguments,limits,metrics,sink,impl_->result_limit);
}

syntrel_process_outcome JitProgram::execute_process(std::span<const uint8_t> packed_args,
                                                     const syntrel_console_sink* sink) const {
    return execute_process(packed_args,sink,nullptr);
}
syntrel_process_outcome JitProgram::execute_process(std::span<const uint8_t> packed_args,
                                                     const syntrel_console_sink* sink,ExecutionMetrics* metrics) const {
    return execute_process(packed_args,sink,metrics,nullptr);
}
syntrel_process_outcome JitProgram::execute_process(std::span<const uint8_t> packed_args,
                                                     const syntrel_console_sink* sink,ExecutionMetrics* metrics,DataCosts* costs) const {
    const auto& info=entry();
    if (costs && !impl_->profiled) throw Diagnostic("E_JIT","data costs require compile_profiled_process",info.span);
    Impl::Invocation invocation(impl_);
    CostScope scope(info,costs);
    if (!impl_->process) throw Diagnostic("E_JIT","ordinary JIT has no process entry",info.span);
    uint32_t site=0;
    detail::CallTrace trace;
    detail::ProcessFailure failure_details(&site);
    syntrel_process_outcome outcome{};
    uint64_t big=0,blob=0,list=0,work=0,written=0;
    auto status=impl_->process(packed_args.data(),packed_args.size(),&outcome,&site,sink,
                               metrics?&big:nullptr,metrics?&blob:nullptr,
                               metrics?&list:nullptr,metrics?&work:nullptr,metrics?&written:nullptr);
    // Cleanup captures counters before destroying runtime contexts, even on failure.
    if (metrics) {
        *metrics={};
        metrics->peak_bigint_bytes=big;
        metrics->peak_blob_bytes=blob;
        metrics->peak_list_bytes=list;
        metrics->list_work_bytes=work;
        metrics->io_written_bytes=written;
    }
    if (status!=SYNTREL_OK) native_failure(info,status,site);
    if (scope.failed) throw Diagnostic("E_JIT","incomplete data cost report",info.span);
    const Type* error=info.result.is_result()?&info.result.type_arguments[1]:nullptr;
    ProcessErrors layout(error);
    if (site || !valid_process_outcome(outcome,error!=nullptr,layout.variants.size(),layout.console))
        throw Diagnostic("E_INTERNAL","invalid native process outcome");
    return outcome;
}
} // namespace lang
