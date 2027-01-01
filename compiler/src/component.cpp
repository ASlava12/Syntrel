#include "lang/component.hpp"
#include "lang/dynamic_library.hpp"
#include "component_internal.hpp"
#include "native_call.hpp"

#include <llvm/ADT/SmallString.h>
#include <filesystem>
#include <map>
#include <mutex>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h>
#endif

namespace lang {
namespace {
class ContractWriter {
    std::string bytes_;
    const Span& span_;
public:
    explicit ContractWriter(const Span& span):span_(span) {}
    void number(std::uint32_t n) {
        for (unsigned shift=0;shift<32;shift+=8) bytes_.push_back(static_cast<char>(n>>shift));
        check_size();
    }
    void string(std::string_view s) {
        if (s.size()>detail::component_contract_limit-bytes_.size()) too_large();
        number(static_cast<std::uint32_t>(s.size()));
        bytes_.append(s);
        check_size();
    }
    void integer(const std::optional<llvm::APInt>& value) {
        number(value?value->getBitWidth():0);
        if (!value) return;
        llvm::SmallString<64> digits;
        value->toString(digits,16,false);
        string(digits.str());
    }
    void names(const std::vector<std::string>& values) {
        number(static_cast<std::uint32_t>(values.size()));
        for (const auto& value:values) string(value);
    }
    void type(const Type& t) {
        number(static_cast<std::uint32_t>(t.kind));
        number(t.bits);
        number(static_cast<std::uint32_t>(t.overflow));
        number(t.extent);
        string(t.nominal);
        names(t.fields);
        number(static_cast<std::uint32_t>(t.mutable_fields.size()));
        for (bool mut:t.mutable_fields) number(mut);
        number(static_cast<std::uint32_t>(t.variant_fields.size()));
        for (const auto& fields:t.variant_fields) names(fields);
        number(static_cast<std::uint32_t>(t.elements.size()));
        for (const auto& element:t.elements) type(element);
        number(static_cast<std::uint32_t>(t.type_arguments.size()));
        for (const auto& argument:t.type_arguments) type(argument);
        number(static_cast<std::uint32_t>(t.callable_modes.size()));
        for (auto mode:t.callable_modes) number(static_cast<std::uint32_t>(mode));
        number(t.callable_effects);
        number(t.range.has_value());
        if (t.range) {integer(t.range->low);integer(t.range->high);}
        number(static_cast<std::uint32_t>(t.invariants.size()));
        for (const auto& invariant:t.invariants) {
            number(invariant.left);
            number(invariant.right.value_or(UINT32_MAX));
            integer(invariant.constant);
            // Preserve the encoding for existing, unmeasured relations.
            number(static_cast<std::uint32_t>(invariant.relation) |
                   (static_cast<std::uint32_t>(invariant.left_measure)<<8) |
                   (static_cast<std::uint32_t>(invariant.right_measure)<<16));
        }
    }
    std::string finish() && {return std::move(bytes_);}
private:
    void check_size() const {if (bytes_.size()>detail::component_contract_limit) too_large();}
    [[noreturn]] void too_large() const {throw Diagnostic("E_LIMIT","component contract exceeds metadata budget",span_);}
};
}

std::string detail::component_contract(const Function& function,bool process) {
    if ((!process && function.implicit_script) || function.capture_count)
        throw Diagnostic("E_COMPONENT_ABI","select a concrete named function for the component",function.span);
    ContractWriter out(function.span);
    out.string(function.name);
    out.number(function.published_effects());
    out.number(static_cast<std::uint32_t>(function.parameters.size()));
    for (std::size_t i=0;i<function.parameters.size();++i) {
        out.number(static_cast<std::uint32_t>(function.parameter_mode(i)));
        out.type(function.parameters[i].type);
    }
    out.type(function.result);
    return std::move(out).finish();
}
detail::ComponentAbi::ComponentAbi(const Function& function)
    :entry(describe_native_entry(function)),contract(component_contract(function)) {}

bool detail::ComponentAbi::accepts(std::uint64_t args_bytes,std::uint64_t result_bytes,std::string_view bytes) const {
    return entry.args_bytes==args_bytes && entry.result_bytes==result_bytes && contract==bytes;
}

std::uint32_t detail::component_flags(const NativeEntry& entry) {
    std::uint32_t flags=0;
    if (entry.bigint_runtime) flags|=ComponentBigint;
    if (entry.blob_runtime) flags|=ComponentBlob;
    if (entry.list_runtime) flags|=ComponentList;
    if (entry.io_runtime) flags|=ComponentIO;
    if (entry.float_runtime) flags|=ComponentFloat;
    return flags;
}

#if defined(__APPLE__) || defined(__linux__)
namespace {
struct FileIdentity {
    dev_t device;
    ino_t inode;
    off_t size;
    time_t modified_seconds,changed_seconds;
    long modified_nanoseconds,changed_nanoseconds;
    friend bool operator==(const FileIdentity&,const FileIdentity&)=default;
};
FileIdentity identity(const std::string& path) {
    struct stat value{};
    if (::stat(path.c_str(),&value) || !S_ISREG(value.st_mode))
        throw Diagnostic("E_COMPONENT_LOAD","cannot read component file '"+path+"'");
#ifdef __APPLE__
    const auto modified=value.st_mtimespec,changed=value.st_ctimespec;
#else
    const auto modified=value.st_mtim,changed=value.st_ctim;
#endif
    return {value.st_dev,value.st_ino,value.st_size,modified.tv_sec,changed.tv_sec,modified.tv_nsec,changed.tv_nsec};
}

struct LoadedPaths {
    struct Path {FileIdentity generation;std::size_t handles{};};
    std::mutex mutex;
    std::map<std::string,Path,std::less<>> paths;
};
std::shared_ptr<LoadedPaths> loaded_paths() {
    static const auto registry=std::make_shared<LoadedPaths>();
    return registry;
}

class Library {
    std::shared_ptr<LoadedPaths> registry_{loaded_paths()};
    std::string path_;
    std::optional<detail::DynamicLibrary> handle_;
public:
    Library(const std::string& path,FileIdentity generation) {
        std::error_code error;
        path_=std::filesystem::canonical(path,error).string();
        if (error || identity(path_)!=generation)
            throw Diagnostic("E_COMPONENT_CHANGED","component path changed while loading");
        std::lock_guard lock(registry_->mutex);
        auto [at,inserted]=registry_->paths.try_emplace(path_,LoadedPaths::Path{generation});
        if (!inserted && at->second.generation!=generation)
            throw Diagnostic("E_COMPONENT_CHANGED","a previous version of this component path is still loaded");
        try {handle_.emplace(path_);}
        catch (const detail::DynamicLoadError& e) {
            if (inserted) registry_->paths.erase(at);
            throw Diagnostic(e.code,e.what());
        } catch (...) {
            if (inserted) registry_->paths.erase(at);
            throw;
        }
        ++at->second.handles;
    }
    Library(const Library&)=delete;
    ~Library() {
        std::lock_guard lock(registry_->mutex);
        handle_.reset();
        auto at=registry_->paths.find(path_);
        if (!--at->second.handles) registry_->paths.erase(at);
    }
    void* symbol(const char* name) const {
        try {return handle_->symbol(name);}
        catch (const detail::DynamicLoadError& e) {throw Diagnostic(e.code,e.what());}
    }
};

struct Image {
    Library library;
    NativeEntry entry;
    const detail::ComponentMetadata* metadata;
    void* address;
    detail::TraceExchange trace_exchange{};

    Image(const std::string& path,FileIdentity generation,const detail::ComponentAbi& expected)
        :library(path,generation),entry(expected.entry) {
        using namespace detail;
        metadata=static_cast<const ComponentMetadata*>(library.symbol(component_symbol));
        if (!valid_component_header(metadata->size,metadata->flags,metadata->site_count,metadata->reserved,metadata->contract.size)
            || (metadata->site_count && !metadata->sites) || !metadata->contract.data)
            throw Diagnostic("E_COMPONENT_ABI","invalid component v1 descriptor",entry.span);
        if (!expected.accepts(metadata->args_bytes,metadata->result_bytes,
            std::string_view(metadata->contract.data,static_cast<std::size_t>(metadata->contract.size))))
            throw Diagnostic("E_COMPONENT_ABI","component signature does not match '"+entry.name+"'",entry.span);
        apply_component_flags(entry,metadata->flags);
        address=library.symbol(native_entry_symbol(entry));
        if (metadata->flags&ComponentTrace)
            trace_exchange=reinterpret_cast<TraceExchange>(library.symbol(trace_exchange_symbol));
    }
};
}

struct NativeComponent::Impl {
    using Clock=std::chrono::steady_clock;
    const std::string path;
    const detail::ComponentAbi expected;
    const ComponentRetention retention;
    const std::chrono::milliseconds idle;
    mutable std::mutex mutex;
    std::optional<FileIdentity> generation;
    std::shared_ptr<Image> retained;
    Clock::time_point last_use{};

    Impl(const Function& function,std::string file,ComponentRetention policy,std::chrono::milliseconds delay)
        :path(std::move(file)),expected(function),retention(policy),idle(delay) {}

    bool expires() const {
        return retention==ComponentRetention::Cold && retained && retained.use_count()==1
            && std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-last_use)>=idle;
    }
    std::shared_ptr<Image> acquire() {
        std::lock_guard lock(mutex);
        if (expires()) retained.reset();
        if (retained) return retained;
        const auto current=identity(path);
        if (generation && *generation!=current)
            throw Diagnostic("E_COMPONENT_CHANGED","component file changed; start a new component session",expected.entry.span);
        auto loaded=std::make_shared<Image>(path,current,expected);
        if (identity(path)!=current)
            throw Diagnostic("E_COMPONENT_CHANGED","component file changed while loading",expected.entry.span);
        generation=current;
        if (retention!=ComponentRetention::OneShot) retained=loaded;
        return loaded;
    }
};

NativeComponent::NativeComponent(const Function& expected,std::string path,ComponentRetention retention,
                                 std::chrono::milliseconds idle) {
    std::error_code error;
    auto absolute=std::filesystem::absolute(path,error);
    if (path.empty() || error) throw Diagnostic("E_COMPONENT_LOAD","invalid component library path");
    if (idle.count()<0) throw Diagnostic("E_ARGUMENT","component idle timeout must be nonnegative");
    impl_=std::make_shared<Impl>(expected,absolute.string(),retention,idle);
}
NativeComponent::~NativeComponent()=default;
Value NativeComponent::execute(const std::vector<Value>& arguments,ExecutionLimits limits,
                               ExecutionMetrics* metrics,const syntrel_console_sink* sink) {
    if (metrics) *metrics={};
    struct Lease {
        std::shared_ptr<Impl> owner;
        std::shared_ptr<Image> image;
        ~Lease() {
            if (owner->retention==ComponentRetention::Cold) {
                std::lock_guard lock(owner->mutex);
                owner->last_use=Impl::Clock::now();
                image.reset();
            }
        }
    } lease{impl_,impl_->acquire()};
    const auto& image=*lease.image;
    const auto& metadata=*image.metadata;
    return detail::execute_native(image.entry,image.address,arguments,limits,metrics,sink,std::nullopt,&metadata.entry,
                                  {metadata.sites,metadata.site_count},image.trace_exchange);
}
bool NativeComponent::collect_idle() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->expires()) return false;
    impl_->retained.reset();
    return true;
}
bool NativeComponent::loaded() const {
    std::lock_guard lock(impl_->mutex);
    return static_cast<bool>(impl_->retained);
}
#else
struct NativeComponent::Impl {};
NativeComponent::NativeComponent(const Function&,std::string,ComponentRetention,std::chrono::milliseconds) {
    throw Diagnostic("E_TARGET","native components currently require macOS or Linux");
}
NativeComponent::~NativeComponent()=default;
Value NativeComponent::execute(const std::vector<Value>&,ExecutionLimits,ExecutionMetrics*,const syntrel_console_sink*) {
    throw Diagnostic("E_TARGET","native components currently require macOS or Linux");
}
bool NativeComponent::collect_idle() {return false;}
bool NativeComponent::loaded() const {return false;}
#endif
}
