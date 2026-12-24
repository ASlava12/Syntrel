#include "inferred_errors.hpp"
#include "lang/call_trace.hpp"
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
    add("new_lang_trace_exchange",&detail::CallTrace::exchange);
    add("new_lang_stack_floor",&detail::stack_floor);
    add("new_lang_trace_join",&detail::CallTrace::join);
    add("new_lang_trace_frame",&detail::CallTrace::record);
    add("new_lang_jit_result",&detail::new_lang_jit_result);
    if (bigint) {
#define REGISTER(name) add(#name,&name)
        REGISTER(new_lang_big_context_create);
        REGISTER(new_lang_big_context_destroy);
        REGISTER(new_lang_big_status);
        REGISTER(new_lang_big_live);
        REGISTER(new_lang_big_peak);
        REGISTER(new_lang_big_payload);
        REGISTER(new_lang_big_encoded_size);
        REGISTER(new_lang_big_from_bits);
        REGISTER(new_lang_big_decode);
        REGISTER(new_lang_big_encode);
        REGISTER(new_lang_big_unary);
        REGISTER(new_lang_big_binary);
        REGISTER(new_lang_big_shift);
        REGISTER(new_lang_big_compare);
        REGISTER(new_lang_big_compare_constant);
        REGISTER(new_lang_big_write_fixed);
        REGISTER(new_lang_big_range_advance);
        REGISTER(new_lang_big_range_advance_fixed);
        REGISTER(new_lang_big_negative);
        REGISTER(new_lang_big_to_decimal);
        REGISTER(new_lang_big_count);
        REGISTER(new_lang_big_transfer);
        if (list) REGISTER(new_lang_big_domain);
#undef REGISTER
    }
    if (blob) {
#define REGISTER(name) add(#name,&name)
        REGISTER(new_lang_blob_context_create);
        REGISTER(new_lang_blob_context_destroy);
        REGISTER(new_lang_blob_status);
        REGISTER(new_lang_blob_live);
        REGISTER(new_lang_blob_peak);
        REGISTER(new_lang_blob_payload);
        REGISTER(new_lang_blob_encoded_size);
        REGISTER(new_lang_blob_from_bytes);
        REGISTER(new_lang_blob_decode);
        REGISTER(new_lang_blob_encode);
        REGISTER(new_lang_blob_concat);
        REGISTER(new_lang_blob_join_list);
        REGISTER(new_lang_blob_join);
        REGISTER(new_lang_blob_from_integer);
        REGISTER(new_lang_blob_index);
        REGISTER(new_lang_blob_slice);
        REGISTER(new_lang_blob_from_scalar);
        REGISTER(new_lang_blob_compare);
        REGISTER(new_lang_blob_byte_length);
        REGISTER(new_lang_blob_find);
        REGISTER(new_lang_blob_find_any);
        REGISTER(new_lang_blob_skip_any);
        REGISTER(new_lang_blob_json_quote);
        REGISTER(new_lang_blob_json_read);
        REGISTER(new_lang_blob_count_byte);
        REGISTER(new_lang_blob_data);
        REGISTER(new_lang_blob_scalar_length);
        REGISTER(new_lang_blob_text_next);
        REGISTER(new_lang_blob_text_bounds);
        REGISTER(new_lang_blob_text_bounds_wide);
        REGISTER(new_lang_blob_text_next_wide);
        REGISTER(new_lang_blob_is_utf8);
        REGISTER(new_lang_blob_utf8_error_offset);
        REGISTER(new_lang_blob_transfer);
        if (list) REGISTER(new_lang_blob_domain);
#undef REGISTER
    }
    if (list) {
#define REGISTER(name) add(#name,&name)
        REGISTER(new_lang_list_context_create);
        REGISTER(new_lang_list_context_destroy);
        REGISTER(new_lang_list_status);
        REGISTER(new_lang_list_live);
        REGISTER(new_lang_list_peak);
        REGISTER(new_lang_list_work);
        REGISTER(new_lang_list_physical);
        REGISTER(new_lang_list_length);
        REGISTER(new_lang_list_encoded_size);
        REGISTER(new_lang_list_charge);
        REGISTER(new_lang_list_at);
        REGISTER(new_lang_list_preflight_value);
        REGISTER(new_lang_list_preflight);
        REGISTER(new_lang_list_measure_slot);
        REGISTER(new_lang_list_begin);
        REGISTER(new_lang_list_put);
        REGISTER(new_lang_list_finish);
        REGISTER(new_lang_list_create);
        REGISTER(new_lang_list_repeat);
        REGISTER(new_lang_shared_create);
        REGISTER(new_lang_shared_get);
        REGISTER(new_lang_list_concat);
        REGISTER(new_lang_list_append);
        REGISTER(new_lang_list_append_owned);
        REGISTER(new_lang_list_append_cow);
        REGISTER(new_lang_list_concat_cow);
        REGISTER(new_lang_list_replace_cow);
        REGISTER(new_lang_list_replace);
        REGISTER(new_lang_list_slice);
        REGISTER(new_lang_array_slice);
        REGISTER(new_lang_list_transfer);
        REGISTER(new_lang_list_compare_work);
        REGISTER(new_lang_list_prescan);
#undef REGISTER
    }
    if (io) {
        add("new_lang_console_init",&new_lang_console_init);
        add("new_lang_console_write_to",&new_lang_console_write_to);
        add("new_lang_console_write",&new_lang_console_write);
    }
    if (capture) {
        add("new_lang_child_pipeline_optional",&new_lang_child_pipeline_optional);
        add("new_lang_child_capture_optional",&new_lang_child_capture_optional);
        add("new_lang_child_pipeline",&new_lang_child_pipeline);
        add("new_lang_child_capture",&new_lang_child_capture);
        add("new_lang_child_capture_input",&new_lang_child_capture_input);
    }
    add("new_lang_task_cancelled",&new_lang_task_cancelled);
    add("new_lang_tasks_managed",&new_lang_tasks_managed);
    add("new_lang_task_context",&new_lang_task_context);
    add("new_lang_task_copy",&new_lang_task_copy);
    add("new_lang_task_copy_status",&new_lang_task_copy_status);
    if (bigint) add("new_lang_big_task_ops",&new_lang_big_task_ops);
    if (blob) add("new_lang_blob_task_ops",&new_lang_blob_task_ops);
    if (list) add("new_lang_list_task_ops",&new_lang_list_task_ops);
    add("new_lang_tasks_run",&new_lang_tasks_run);
    if (files) {
        add("new_lang_files_group_masked",&new_lang_files_group_masked);
        add("new_lang_files_group",&new_lang_files_group);
        add("new_lang_stream_default_size",&new_lang_stream_default_size);
        add("new_lang_stdin_begin_timed",&new_lang_stdin_begin_timed);
        add("new_lang_stdin_begin",&new_lang_stdin_begin);
        add("new_lang_stream_bind",&new_lang_stream_bind);
        add("new_lang_reader_next",&new_lang_reader_next);
        add("new_lang_stream_pull",&new_lang_stream_pull);
        add("new_lang_stream_begin",&new_lang_stream_begin);
        add("new_lang_stream_line_limited",&new_lang_stream_line_limited);
        add("new_lang_stream_line_next",&new_lang_stream_line_next);
        add("new_lang_stream_text_next",&new_lang_stream_text_next);
        add("new_lang_stream_next",&new_lang_stream_next);
        add("new_lang_stream_end",&new_lang_stream_end);
        add("new_lang_stream_end_parent",&new_lang_stream_end_parent);
        add("new_lang_files_read",&new_lang_files_read);
        add("new_lang_files_read_limited",&new_lang_files_read_limited);
        add("new_lang_files_write",&new_lang_files_write);
        add("new_lang_files_write_with_sync",&new_lang_files_write_with_sync);
    }
    if (floating) {
        add("new_lang_float_enter",&new_lang_float_enter);
        add("new_lang_float_leave",&new_lang_float_leave);
        add("new_lang_float_pow",&new_lang_float_pow);
        add("new_lang_float_parse",&new_lang_float_parse);
        add("new_lang_float_format",&new_lang_float_format);
    }
    if (auto error=jit.getMainJITDylib().define(llvm::orc::absoluteSymbols(std::move(symbols))))
        jit_error("register runtime symbols",std::move(error));
}
}

struct JitProgram::Impl {
    std::shared_ptr<MemoryState> memory;
    std::unique_ptr<llvm::orc::LLJIT> engine;
    NativeEntry entry;
    void* address{};
    new_lang_process_entry_fn process{};
    std::uint64_t result_limit{};
};

JitProgram::JitProgram(std::unique_ptr<Impl> impl):impl_(std::move(impl)) {}
JitProgram::~JitProgram()=default;
JitProgram::JitProgram(JitProgram&&) noexcept=default;
JitProgram& JitProgram::operator=(JitProgram&&) noexcept=default;

JitProgram JitProgram::compile(const VerifiedModule& module,std::string_view name,NativeOptions options,JitLimits limits) {
    return compile_impl(module,name,options,limits,false);
}
JitProgram JitProgram::compile_process(const VerifiedModule& module,NativeOptions options,JitLimits limits) {
    return compile_impl(module,module.entrypoint().name,options,limits,true);
}
JitProgram JitProgram::compile_impl(const VerifiedModule& module,std::string_view name,NativeOptions options,JitLimits limits,bool process) {
    auto host=llvm::Triple::normalize(llvm::sys::getDefaultTargetTriple());
    if (!options.target.empty() && llvm::Triple::normalize(options.target)!=host)
        throw Diagnostic("E_TARGET","in-process JIT requires the host target; use AOT for cross-compilation");
    options.target=host;
    auto prepared=process?detail::prepare_process(module,options):detail::prepare_native(module,name,options,detail::ResultBuffer::Jit);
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
    auto impl=std::make_unique<Impl>();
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
        {reinterpret_cast<const char*>(bytes.data()),bytes.size()},"new_lang");
    if (auto error=impl->engine->addObjectFile(std::move(object)))
        jit_error("add verified native object",std::move(error),impl->entry.span);
    auto address=impl->engine->lookup(process?"new_lang_process_entry":detail::native_entry_symbol(impl->entry));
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
    if (process) impl->process=address->toPtr<new_lang_process_entry_fn>();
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
    impl_->address=nullptr;
    impl_->process=nullptr;
    impl_->engine.reset();
    auto stats=memory();
    if (stats.charged_bytes || stats.live_allocations)
        throw Diagnostic("E_JIT","JIT executable mappings were not fully released",impl_->entry.span);
    return stats;
}
Value JitProgram::execute(const std::vector<Value>& arguments,ExecutionLimits limits,ExecutionMetrics* metrics,const new_lang_console_sink* sink) const {
    if (metrics) *metrics={};
    const auto& info=entry();
    if (!impl_->engine) throw Diagnostic("E_JIT","JIT program has been unloaded",info.span);
    if (impl_->process) throw Diagnostic("E_JIT","process JIT does not return a packed value",info.span);
    return detail::execute_native(info,impl_->address,arguments,limits,metrics,sink,impl_->result_limit);
}

new_lang_process_outcome JitProgram::execute_process(std::span<const uint8_t> packed_args,
                                                     const new_lang_console_sink* sink) const {
    const auto& info=entry();
    if (!impl_->engine) throw Diagnostic("E_JIT","JIT program has been unloaded",info.span);
    if (!impl_->process) throw Diagnostic("E_JIT","ordinary JIT has no process entry",info.span);
    uint32_t site=0;
    detail::CallTrace trace;
    new_lang_process_outcome outcome{};
    auto status=impl_->process(packed_args.data(),packed_args.size(),&outcome,&site,sink);
    if (status!=NEW_LANG_OK) native_failure(info,status,site);
    const Type* error=info.result.is_result()?&info.result.type_arguments[1]:nullptr;
    ProcessErrors layout(error);
    if (site || !valid_process_outcome(outcome,error!=nullptr,layout.variants.size(),layout.console))
        throw Diagnostic("E_INTERNAL","invalid native process outcome");
    return outcome;
}
} // namespace lang
