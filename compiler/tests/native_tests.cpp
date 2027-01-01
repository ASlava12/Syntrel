#include "lang/native.hpp"
#include "../src/rv64_stack.hpp"
#include "lang/component.hpp"
#include "lang/jit.hpp"
#include "lang/interpreter.hpp"
#include "lang/hir.hpp"
#include "lang/frontend.hpp"
#include "lang/numeric.hpp"

#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cfenv>
#include <dlfcn.h>
#include <functional>
#include <iostream>
#include <filesystem>
#include <variant>
#include <fstream>
#include <sstream>
#include <thread>
#include <map>

using namespace lang;
namespace {
const Span site{"native.lsyn",10,11};
const Span add_site{"native.lsyn",20,23};
const Span call_site{"native.lsyn",30,35};
const Span ret_site{"native.lsyn",40,44};
const Type B=Type::boolean();
const Type U=Type::unit();
const Type I=Type::integer(16);
const Type I8=Type::integer(8);
const Type U8=Type::natural(8);
std::size_t checks{};
std::size_t libraries{};
std::size_t jit_checks{},jit_programs{};
void check(bool ok,std::string_view reason) {
    ++checks;
    if (!ok) throw std::runtime_error(std::string(reason));
}
void rv64_stack_calls() {
    // Halfwords from llvm-mc -triple=riscv64 -mattr=+c. Include unaligned
    // 32-bit instructions and both signs of the split PC-relative offsets.
    auto scan=[](std::initializer_list<uint16_t> words,bool ok,std::vector<uint64_t> expected={}) {
        std::string bytes;
        for (auto half:words) {
            bytes.push_back(char(half));
            bytes.push_back(char(half>>8));
        }
        std::vector<uint64_t> edges;
        check(lang::detail::rv64::calls(bytes,8192,edges).empty()==ok && edges==expected,"RV64 machine edges");
    };
    scan({0x8082,0x8067,0},true); // C.RET, RET
    scan({0x0001,0xf0ef,0xff9f,0x006f,0x0010},true,{8186,10246}); // JAL -8, J +2048
    scan({0xbfed},true,{8186}); // C.J -6
    scan({1,1,1,0xbfed,0xfc6d},true); // local C.J, C.BNEZ
    scan({0xfc6d},false);
    scan({0xf097,0xffff,0x80e7,0xff80},true,{4088}); // AUIPC -4096, JALR -8
    scan({0x0097,0,1,0x80e7,0xff80},false); // non-adjacent
    scan({0x0117,0,0x80e7,0xff80},false); // different base
    scan({0x8282},false);
    scan({0x9082},false);
    scan({0x006f},false);
    scan({0x001f,0},false);
    std::vector<std::vector<int>> graph{{1,2,1,4},{3},{1},{},{}};
    std::vector<uint64_t> weights{16,32,48,0,256};
    auto path=[&] { return lang::detail::stack_path(0,[&](int i,auto& out,uint64_t& frame) {
        out=graph.at(i);
        frame=weights.at(i);
        return std::string_view{};
    },[](int i) { return std::to_string(i); }); };
    check(path().depth==4 && path().bytes==272,"RV64 heavy sibling beats deepest path");
    check(path().symbols==std::vector<std::string>{"0","4"},"RV64 heaviest witness");
    weights[4]=16;
    check(path().symbols==std::vector<std::string>{"0","2","1","3"},"RV64 zero frame leaf");
    check(path().bytes==96,"RV64 shared callee charged once per path");
    weights[4]=80;
    check(path().symbols==std::vector<std::string>{"0","2","1","3"},"RV64 stable equal path");
    weights[4]=UINT64_MAX;
    check(!path().depth && path().issue=="stack size overflow","RV64 path overflow");
    weights[4]=16;
    graph[3]={2};
    auto cycle=path();
    check(!cycle.depth && !cycle.bytes && cycle.issue=="recursive call" &&
          cycle.symbols==std::vector<std::string>{"0","1","3","2","1"},"RV64 recursive call graph");
    using lang::detail::rv64::read_stack_size;
    std::string records(17,0);
    records+="\xc0\x08"; // zero and 1088, each after an eight-byte placeholder
    llvm::StringRef remaining(records);
    check(read_stack_size(remaining)==0 && read_stack_size(remaining)==1088 && remaining.empty(),
          "RV64 explicit zero and multi-byte stack sizes");
    for (auto bad:{std::string(8,0),std::string(8,0)+"\x80",std::string(8,0)+"\x03",
                   std::string(8,0)+std::string("\x80\0",2),std::string(9,1),
                   std::string(8,0)+std::string(10,char(0xff))}) {
        llvm::StringRef input(bad);
        check(!read_stack_size(input) && input.size()==bad.size(),"RV64 invalid stack-size row");
    }
    lang::detail::StackFrames frames{{{"small",16},{"leaf",0}},256};
    check(frames.size("small")==16 && !frames.size("leaf") && frames.size("missing")==256,
          "RV64 missing frame uses largest known size");
}
void reject(std::string_view code,const std::function<void()>& test) {
    ++checks;
    try { test(); }
    catch (const Diagnostic& d) { if (d.code==code) return; throw; }
    throw std::runtime_error("expected diagnostic "+std::string(code));
}
Value number(Type type, std::uint64_t n) {
    return Value::integer(type,llvm::APInt(type.bits,n,false,true));
}
Instruction constant(Reg r, Value v, Span s=site) { return {{r,v.type},Op::Constant,{},std::move(v),{},std::move(s)}; }
Instruction op(Reg r,Type type,Op opcode,std::vector<Reg> args,Span s=site,std::string target={}) {
    return {{r,type},opcode,std::move(args),{},std::move(target),std::move(s)};
}
Terminator ret(Reg r,Span s=ret_site) { return {ExitKind::Return,r,{},std::move(s)}; }
Terminator jump(BlockId target,std::vector<Reg> args) { return {ExitKind::Jump,{},{{target,std::move(args)}},site}; }
Terminator branch(Reg cond,Edge yes,Edge no) { return {ExitKind::Branch,cond,{std::move(yes),std::move(no)},site}; }
Function binary(std::string name,Type type,Op opcode) {
    Type result=opcode==Op::Equal || opcode==Op::Less?B:type;
    return {std::move(name),{{0,type},{1,type}},result,
            {{{},{op(2,result,opcode,{0,1},add_site)},ret(2)}},site};
}
class Temp {
    std::filesystem::path path_;
public:
    Temp() {
        llvm::SmallString<128> path;
        if (auto ec=llvm::sys::fs::createUniqueDirectory("syntrel-native-tests",path))
            throw std::runtime_error(ec.message());
        path_=path.str().str();
    }
    ~Temp() {
        std::error_code ignored;
        std::filesystem::remove_all(path_,ignored);
    }
    std::string path(std::string_view name) const { return (path_/name).string(); }
};
void write_file(std::string_view path,llvm::StringRef bytes) {
    std::error_code ec;
    llvm::raw_fd_ostream out(llvm::StringRef(path),ec);
    if (ec) throw std::runtime_error(ec.message());
    out.write(bytes.data(),bytes.size());
    out.close();
    if (out.has_error()) throw std::runtime_error("failed to write native test file");
}
void write_object(std::string_view path,const NativeObject& object) {
    write_file(path,llvm::StringRef(reinterpret_cast<const char*>(object.object.data()),object.object.size()));
}
void run_command(const std::string& executable,const std::vector<std::string>& args) {
    std::vector<llvm::StringRef> refs;
    refs.push_back(executable);
    for (auto& arg : args) refs.push_back(arg);
    std::string error;
    int status=llvm::sys::ExecuteAndWait(executable,refs,std::nullopt,{},60,0,&error);
    if (status!=0) throw std::runtime_error("command failed ("+std::to_string(status)+"): "+executable+" "+error);
}
#if defined(__APPLE__) || defined(__linux__)
void components(const std::string& cli) {
    Temp temp;
    constexpr std::string_view one="function value() -> Int[16]:\n    return 17\n";
    constexpr std::string_view two="function value() -> Int[16]:\n    return 23\n";
    constexpr std::string_view console=R"(function emit() -> Result[Unit, ConsoleError]:
    return console.write("abc")
)";
    const auto source=temp.path("module.lsyn");
    const auto image=temp.path("first.component");
    const auto replacement=temp.path("second.component");
    const auto console_image=temp.path("console.component");
    const auto expected=hir::compile(frontend::parse(one,"contract.lsyn"));
    const auto& fn=expected.function("value");
    write_file(source,one);
    run_command(cli,{"build-component",source,"value",image});
    write_file(source,two);
    run_command(cli,{"build-component",source,"value",replacement});
    const auto rewritten=temp.path("rewritten.component");
    std::filesystem::copy_file(image,rewritten);
    {
        NativeComponent one_shot(fn,rewritten);
        check(one_shot.execute({})==number(I,17),"component copy has the wrong behavior");
        const auto mtime=std::filesystem::last_write_time(rewritten);
        // A filesystem can assign the same ctime to writes within one clock tick.
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        std::filesystem::copy_file(replacement,rewritten,std::filesystem::copy_options::overwrite_existing);
        std::filesystem::last_write_time(rewritten,mtime);
        reject("E_COMPONENT_CHANGED",[&] {one_shot.execute({});});
    }
    write_file(source,console);
    run_command(cli,{"build-component",source,"emit",console_image});
    {
        NativeComponent pinned(fn,image,ComponentRetention::Pinned);
        NativeComponent other(fn,replacement,ComponentRetention::Pinned);
        check(!pinned.loaded(),"pinned component loaded before demand");
        check(pinned.execute({})==number(I,17) && other.execute({})==number(I,23),
              "two simultaneously loaded components must resolve their own entry");
        check(pinned.loaded() && !pinned.collect_idle(),"pinned component was evicted");
        NativeComponent cold(fn,image,ComponentRetention::Cold,std::chrono::milliseconds(0));
        check(cold.execute({})==number(I,17) && cold.collect_idle() && !cold.loaded(),"cold component must release after idle timeout");
        NativeComponent one_shot(fn,image);
        check(one_shot.execute({})==number(I,17) && !one_shot.loaded(),"one-shot must release after invocation");
        std::filesystem::rename(replacement,image);
        check(pinned.execute({})==number(I,17),"pinned component lost its loaded generation after replacement");
        reject("E_COMPONENT_CHANGED",[&] {cold.execute({});});
        reject("E_COMPONENT_CHANGED",[&] {one_shot.execute({});});
        reject("E_COMPONENT_CHANGED",[&] {NativeComponent(fn,image).execute({});});
    }
    check(NativeComponent(fn,image).execute({})==number(I,23),"new instance must find the replacement after prior handles release");

    const auto console_contract=hir::compile(frontend::parse(console,"contract.lsyn"));
    NativeComponent active(console_contract.function("emit"),console_image,ComponentRetention::Cold,std::chrono::milliseconds(0));
    struct SinkState {NativeComponent* component; bool called{},evicted{};} state{&active};
    const syntrel_console_sink sink{&state,[](void* user,uint32_t,const uint8_t*,uint64_t size,uint64_t* written)->int32_t {
        auto& state=*static_cast<SinkState*>(user);
        state.called=true;
        state.evicted=state.component->collect_idle();
        *written=size;
        return 0;
    }};
    ExecutionMetrics metrics;
    check(active.execute({}, {}, &metrics,&sink).bits.isZero() && metrics.io_written_bytes==3 && state.called && !state.evicted,
          "an active component must keep its lease through a native callback");
    check(active.collect_idle(),"cold component should be eligible after lease release");
    ExecutionLimits limits;
    limits.io_bytes=0;
    reject("E_LIMIT",[&]{active.execute({},limits,&metrics,&sink);});
    check(active.collect_idle(),"a failed call must also release its active lease");
    for (auto policy:{ComponentRetention::Cold,ComponentRetention::Pinned,ComponentRetention::OneShot}) {
        auto handle=std::make_unique<NativeComponent>(console_contract.function("emit"),console_image,policy);
        const syntrel_console_sink release{&handle,[](void* user,uint32_t,const uint8_t*,uint64_t size,uint64_t* written)->int32_t {
            static_cast<std::unique_ptr<NativeComponent>*>(user)->reset();
            *written=size;
            return 0;
        }};
        auto value=handle->execute({}, {}, &metrics,&release);
        check(!handle && value.bits.isZero() && metrics.io_written_bytes==3,
              "component and owner survive callback until result decode and lease cleanup");
        handle=std::make_unique<NativeComponent>(console_contract.function("emit"),console_image,policy);
        const syntrel_console_sink invalid{&handle,[](void* user,uint32_t,const uint8_t*,uint64_t,uint64_t* written)->int32_t {
            static_cast<std::unique_ptr<NativeComponent>*>(user)->reset();
            *written=0; // A successful write must report the complete size.
            return 0;
        }};
        reject("E_IO_PROTOCOL",[&]{handle->execute({}, {}, &metrics,&invalid);});
        check(!handle && !metrics.io_written_bytes,"failed sink releases owner after component diagnostics");
    }
}
#endif
class Loaded {
    Temp temp_;
    void* handle_{};
public:
    NativeObject object;
    syntrel_entry_fn invoke{};
    syntrel_entry_big_fn invoke_big{};
    syntrel_entry_values_fn invoke_values{};
    syntrel_entry_lists_fn invoke_lists{};
    syntrel_entry_io_fn invoke_io{};
    std::optional<JitProgram> jit;
    Loaded(const VerifiedModule& m,std::string_view name,NativeOptimization optimization)
        : object(emit_object(m,name,NativeOptions{{},optimization})) {
        auto obj=temp_.path("entry.o");
#if defined(__APPLE__)
        auto dylib=temp_.path("entry.dylib");
        const char* flag="-dynamiclib";
#else
        auto dylib=temp_.path("entry.so");
        const char* flag="-shared";
#endif
        write_object(obj,object);
        if (object.entry.bigint_runtime || object.entry.blob_runtime || object.entry.list_runtime || object.entry.float_runtime) {
            std::vector<std::string> args{flag,obj};
            if (object.entry.bigint_runtime) args.push_back(LANG_BIGINT_RUNTIME);
            if (object.entry.blob_runtime) args.push_back(LANG_BLOB_RUNTIME);
            if (object.entry.list_runtime) args.push_back(LANG_LIST_RUNTIME);
            if (object.entry.io_runtime) args.push_back(LANG_CONSOLE_RUNTIME);
            if (object.entry.float_runtime) args.push_back(LANG_FLOAT_RUNTIME);
            args.insert(args.end(),{"-o",dylib});
            run_command(LANG_TEST_CXX,args);
        } else run_command(LANG_TEST_CC,{flag,obj,"-o",dylib});
        handle_=dlopen(dylib.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!handle_) throw std::runtime_error(dlerror());
        if (object.entry.io_runtime) invoke_io=reinterpret_cast<syntrel_entry_io_fn>(dlsym(handle_,"syntrel_entry_io"));
        else if (object.entry.list_runtime) invoke_lists=reinterpret_cast<syntrel_entry_lists_fn>(dlsym(handle_,"syntrel_entry_lists"));
        else if (object.entry.blob_runtime) invoke_values=reinterpret_cast<syntrel_entry_values_fn>(dlsym(handle_,"syntrel_entry_values"));
        else if (object.entry.bigint_runtime) invoke_big=reinterpret_cast<syntrel_entry_big_fn>(dlsym(handle_,"syntrel_entry_big"));
        else invoke=reinterpret_cast<syntrel_entry_fn>(dlsym(handle_,"syntrel_entry"));
        if (!invoke && !invoke_big && !invoke_values && !invoke_lists && !invoke_io) {
            auto message=std::string(name)+" ("+dylib+"): "+dlerror();
            dlclose(handle_); handle_=nullptr;
            throw std::runtime_error(message);
        }
        ++libraries;
        try {
            jit.emplace(JitProgram::compile(m,name,NativeOptions{{},optimization}));
            if (jit->entry()!=object.entry) throw std::runtime_error("JIT and AOT entry metadata differ");
            ++jit_programs; ++jit_checks;
        } catch (...) {
            dlclose(handle_); handle_=nullptr;
            throw;
        }
    }
    Loaded(const Loaded&)=delete;
    ~Loaded() { if (handle_) dlclose(handle_); }

    Value execute(const std::vector<Value>& args,ExecutionLimits limits={},std::uint64_t* peak=nullptr,
                  std::uint64_t* blob_peak=nullptr,std::uint64_t* list_peak=nullptr,std::uint64_t* list_work=nullptr,
                  const syntrel_console_sink* sink=nullptr,std::uint64_t* io_written=nullptr) const {
        auto packed=pack_arguments(object.entry,args);
        auto capacity=native_result_capacity(object.entry,limits.bigint_bits,limits.bigint_live_bytes,
            limits.blob_bytes,limits.blob_live_bytes,limits.list_elements,limits.list_live_bytes);
        if (capacity>128ull*1024*1024 || capacity>std::vector<std::uint8_t>().max_size())
            throw Diagnostic("E_LIMIT","native result wire buffer exceeds host capacity budget",object.entry.span);
        std::vector<std::uint8_t> output(static_cast<std::size_t>(capacity),0xd7);
        auto unchanged=output;
        std::uint32_t site_id=0xffffffff;
        int32_t status=invoke_io?invoke_io(packed.data(),packed.size(),output.data(),output.size(),
                       limits.steps,limits.call_depth,limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                       limits.list_elements,limits.list_live_bytes,limits.list_work_bytes,peak,blob_peak,list_peak,list_work,
                       sink,limits.io_bytes,io_written,&site_id):invoke_lists?invoke_lists(packed.data(),packed.size(),output.data(),output.size(),
                       limits.steps,limits.call_depth,limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                       limits.list_elements,limits.list_live_bytes,limits.list_work_bytes,peak,blob_peak,list_peak,list_work,&site_id):
            invoke_values?invoke_values(packed.data(),packed.size(),output.data(),output.size(),
                       limits.steps,limits.call_depth,limits.bigint_bits,limits.bigint_live_bytes,limits.blob_bytes,limits.blob_live_bytes,
                       peak,blob_peak,&site_id):invoke_big?invoke_big(packed.data(),packed.size(),output.data(),output.size(),
                       limits.steps,limits.call_depth,limits.bigint_bits,limits.bigint_live_bytes,peak,&site_id):
            invoke(packed.data(),packed.size(),output.data(),output.size(),limits.steps,limits.call_depth,&site_id);
        if (status!=SYNTREL_OK) {
            check(output==unchanged,"native failure wrote result");
            native_failure(object.entry,status,site_id);
        }
        check(site_id==0,"native success kept error site");
        return unpack_result(object.entry,output);
    }
};
void float_native(NativeOptimization optimization) {
    constexpr std::string_view program=R"(
function float_power(a: Float[32], b: Float[32]) -> Float[32]:
    return a ** b

function round_once() -> Float[32]:
    return 1.0000000596046448

function add(a: Float[32], b: Float[32]) -> Float[32]:
    return a + b

function fused(a: Float[64], b: Float[64], c: Float[64]) -> Float[64]:
    return a * b + c

function widen(a: Float[32]) -> Float[64]:
    return a as Float[64]

function inspect(x: Float[32]) -> (Bool, Bool, Bool, Bool, Float[32], Float[32]):
    val items = [x]
    val zero: Float[32] = 0.0
    return (items == items, [zero] == [-zero], x <= x, x != x, 1.0 / -zero, x + zero)

function packed(values: List[Float[64]]) -> List[Float[64]]:
    return values

function parse_text(text: Text) -> Result[Float[32], FloatParseError]:
    return text.parse_float()

function format_text(value: Float[64]) -> Text:
    return f"{value}"

function roundtrip(value: Float[64]) -> Result[Float[64], FloatParseError]:
    return value.to_text().parse_float()

function relay(a: Float[32], b: Float[32]) -> Result[Float[32], ConsoleError]:
    console.write("!")?
    return Ok(a + b)
)";
    const auto verified=hir::compile(frontend::parse(program,"float.lsyn"));
    const auto f32=Type::floating(32),f64=Type::floating(64);
    auto bits=[](const Type& type,uint64_t value){return Value::floating(type,llvm::APInt(type.bits,value));};
    const auto one=bits(f32,0x3f800000),half=bits(f32,0x33800000),tiny=bits(f32,1);
    const auto nan=bits(f32,0x7f800123);
    const auto canonical=bits(f32,0x7fc00000);
    struct RestoreEnvironment {
        std::fenv_t saved{};
        RestoreEnvironment() {if (std::fegetenv(&saved)!=0) throw std::runtime_error("cannot save test fenv");}
        ~RestoreEnvironment() {std::fesetenv(&saved);}
    } restore;
    auto control=[] {
#if defined(__aarch64__)
        uint64_t value;
        __asm__ volatile("mrs %0, fpcr":"=r"(value));
        return value;
#elif defined(__x86_64__)
        uint32_t value;
        __asm__ volatile("stmxcsr %0":"=m"(value));
        return uint64_t(value);
#else
        return uint64_t{};
#endif
    };
    auto flush=[&] {
#if defined(__aarch64__)
        const auto value=control()|(1ull<<24);
        __asm__ volatile("msr fpcr, %0"::"r"(value):"memory");
#elif defined(__x86_64__)
        const auto value=static_cast<uint32_t>(control())|(1u<<15)|(1u<<6);
        __asm__ volatile("ldmxcsr %0"::"m"(value):"memory");
#endif
    };
    check(std::fesetround(FE_UPWARD)==0,"cannot configure caller rounding");
    flush();
    check(std::feraiseexcept(FE_INVALID)==0,"cannot configure caller FP status");
    auto parity=[&](const Loaded& loaded,const std::vector<Value>& args,const Value& expected) {
        const auto before=control();
        const auto flags=std::fetestexcept(FE_ALL_EXCEPT);
        check(interpret(verified,loaded.object.entry.name,args)==expected,"interpreter Float result differs");
        check(loaded.execute(args)==expected,"AOT Float result differs");
        check(control()==before && std::fetestexcept(FE_ALL_EXCEPT)==flags,"AOT did not restore caller FP state");
        check(loaded.jit->execute(args)==expected,"JIT Float result differs");
        check(control()==before && std::fetestexcept(FE_ALL_EXCEPT)==flags,"JIT did not restore caller FP state");
    };
    Loaded power(verified,"float_power",optimization);
    parity(power,{bits(f32,0xc0800000),bits(f32,0x3f000000)},canonical);
    parity(power,{bits(f32,0x40000000),bits(f32,0x3f000000)},bits(f32,0x3fb504f3));
    parity(power,{tiny,one},tiny);
    parity(power,{bits(f32,0x80000000),bits(f32,0xc0400000)},bits(f32,0xff800000));
    Loaded literal(verified,"round_once",optimization);
    parity(literal,{},bits(f32,0x3f800001));
    Loaded add(verified,"add",optimization);
    parity(add,{one,half},one);
    parity(add,{tiny,tiny},bits(f32,2));
    {
        const auto before=control();
        const auto flags=std::fetestexcept(FE_ALL_EXCEPT);
        ExecutionLimits limits;
        limits.steps=0;
        reject("E_LIMIT",[&]{add.execute({one,half},limits);});
        check(control()==before && std::fetestexcept(FE_ALL_EXCEPT)==flags,"failed AOT did not restore caller FP state");
        reject("E_LIMIT",[&]{add.jit->execute({one,half},limits);});
        check(control()==before && std::fetestexcept(FE_ALL_EXCEPT)==flags,"failed JIT did not restore caller FP state");
    }
    Loaded fused(verified,"fused",optimization);
    parity(fused,{bits(f64,0x3ff0000002000000),bits(f64,0x3feffffffc000000),bits(f64,0xbff0000000000000)},bits(f64,0));
    Loaded widen(verified,"widen",optimization);
    parity(widen,{tiny},bits(f64,0x36a0000000000000));
    Loaded inspect(verified,"inspect",optimization);
    parity(inspect,{nan},Value::tuple({Value::boolean(false),Value::boolean(true),Value::boolean(false),
        Value::boolean(true),bits(f32,0xff800000),canonical}));
    Loaded packed(verified,"packed",optimization);
    auto packed_values=Value::list(Type::list(f64),{bits(f64,0x8000000000000000),bits(f64,0x7ff0000000000001)});
    parity(packed,{packed_values},packed_values);
    auto text=[](std::string value){return Value::blob(Type::text(),std::move(value));};
    Loaded parse_text(verified,"parse_text",optimization);
    const auto parsed32=Type::float_parse_result(f32);
    const auto parsed64=Type::float_parse_result(f64);
    parity(parse_text,{text("1.000000059604644775390625")},Value::variant(parsed32,0,{one}));
    parity(parse_text,{text("1.0000000596046448")},Value::variant(parsed32,0,{bits(f32,0x3f800001)}));
    parity(parse_text,{text("1e-45")},Value::variant(parsed32,0,{tiny}));
    parity(parse_text,{text("-1e-90")},Value::variant(parsed32,0,{bits(f32,0x80000000)}));
    parity(parse_text,{text("0_1.0")},Value::variant(parsed32,1,{Value::variant(Type::float_parse_error(),0,{})}));
    parity(parse_text,{text("3.5e38")},Value::variant(parsed32,1,{Value::variant(Type::float_parse_error(),1,{})}));
    parity(parse_text,{text(std::string(4097,'9'))},Value::variant(parsed32,1,{Value::variant(Type::float_parse_error(),1,{})}));

    Loaded format_text(verified,"format_text",optimization);
    parity(format_text,{bits(f64,0x3fb999999999999a)},text("0.1"));
    parity(format_text,{bits(f64,0x8000000000000000)},text("-0.0"));
    parity(format_text,{bits(f64,0x7ff0000000000000)},text("inf"));
    parity(format_text,{bits(f64,0x7ff0000000000123)},text("nan"));
    ExecutionLimits text_limit;
    text_limit.blob_bytes=2;
    reject("E_LIMIT",[&]{format_text.execute({bits(f64,0x8000000000000000)},text_limit);});
    reject("E_LIMIT",[&]{format_text.jit->execute({bits(f64,0x8000000000000000)},text_limit);});

    Loaded roundtrip(verified,"roundtrip",optimization);
    for (auto raw:{1ull,0x0010000000000001ull,0x3fd5555555555555ull,
                  0x7fefffffffffffffull,0x8000000000000000ull,0xfff0000000000000ull}) {
        auto value=bits(f64,raw);
        parity(roundtrip,{value},Value::variant(parsed64,0,{value}));
    }
    Loaded relay(verified,"relay",optimization);
    struct Callback {int seen{};} state;
    const syntrel_console_sink sink{&state,[](void* user,uint32_t,const uint8_t*,uint64_t size,uint64_t* written)->int32_t {
        static_cast<Callback*>(user)->seen=std::fegetround();
        (void)std::fesetround(FE_DOWNWARD);
        *written=size;
        return 0;
    }};
    const auto expected=Value::variant(Type::result(f32,Type::console_error()),0,{one});
    check(relay.execute({one,half},{},nullptr,nullptr,nullptr,nullptr,&sink)==expected,
          "console callback changed AOT rounding");
    check(state.seen==FE_UPWARD && std::fegetround()==FE_DOWNWARD,"AOT callback did not run in caller environment");
    (void)std::fesetround(FE_UPWARD);
    check(relay.jit->execute({one,half},{},nullptr,&sink)==expected,
          "console callback changed JIT rounding");
    check(state.seen==FE_UPWARD && std::fegetround()==FE_DOWNWARD,"JIT callback did not run in caller environment");
}
struct Failure {
    std::string code,message;
    Span span;
    friend bool operator==(const Failure&,const Failure&)=default;
};
using Outcome=std::variant<Value,Failure>;
Outcome capture(const std::function<Value()>& f) {
    try { return f(); }
    catch (const Diagnostic& d) { return Failure{d.code,d.what(),d.span}; }
}
void compare(const VerifiedModule& module,const Loaded& native,const std::vector<Value>& args,
             ExecutionLimits limits={}) {
    ExecutionMetrics metrics;
    std::uint64_t peak=0,blob_peak=0,list_peak=0,list_work=0;
    auto expected=capture([&]{return interpret(module,native.object.entry.name,args,limits,&metrics);});
    auto actual=capture([&]{return native.execute(args,limits,&peak,&blob_peak,&list_peak,&list_work);});
    auto text=[](const Outcome& o) {
        if (auto* value=std::get_if<Value>(&o)) return value->str();
        const auto& f=std::get<Failure>(o); return f.code+": "+f.message+" @"+std::to_string(f.span.begin);
    };
    if (expected!=actual)
        throw std::runtime_error("native and interpreter mismatch: expected "+text(expected)+", found "+text(actual));
    if (native.object.entry.bigint_runtime && std::holds_alternative<Value>(expected))
        check(peak==metrics.peak_bigint_bytes,"native and interpreter peak live Int payload differ");
    if (native.object.entry.blob_runtime && std::holds_alternative<Value>(expected))
        check(blob_peak==metrics.peak_blob_bytes,"native and interpreter peak live Text/Bytes payload differ");
    if (native.object.entry.list_runtime && std::holds_alternative<Value>(expected)) {
        check(list_peak==metrics.peak_list_bytes,"native and interpreter peak live List payload differ");
        check(list_work==metrics.list_work_bytes,"native and interpreter cumulative List work differ");
    }
    ++checks;
    ExecutionMetrics jit_metrics;
    auto compiled=capture([&]{return native.jit->execute(args,limits,&jit_metrics);});
    if (compiled!=expected)
        throw std::runtime_error("JIT and interpreter mismatch: expected "+text(expected)+", found "+text(compiled));
    ++jit_checks;
    if (native.object.entry.bigint_runtime && std::holds_alternative<Value>(expected)) {
        if (jit_metrics.peak_bigint_bytes!=metrics.peak_bigint_bytes)
            throw std::runtime_error("JIT and interpreter peak live Int payload differ");
        ++jit_checks;
    }
    if (native.object.entry.blob_runtime && std::holds_alternative<Value>(expected)) {
        if (jit_metrics.peak_blob_bytes!=metrics.peak_blob_bytes)
            throw std::runtime_error("JIT and interpreter peak live Text/Bytes payload differ");
        ++jit_checks;
    }
    if (native.object.entry.list_runtime && std::holds_alternative<Value>(expected)) {
        if (jit_metrics.peak_list_bytes!=metrics.peak_list_bytes)
            throw std::runtime_error("JIT and interpreter peak live List payload differ");
        ++jit_checks;
        if (jit_metrics.list_work_bytes!=metrics.list_work_bytes)
            throw std::runtime_error("JIT and interpreter cumulative List work differ");
        ++jit_checks;
    }
}
void small_arithmetic(NativeOptimization optimization) {
    for (Type type : {Type::integer(4),Type::natural(4),Type::integer(1),Type::natural(1)}) {
        auto cardinality=1u<<type.bits;
        for (auto opcode : {Op::Add,Op::Sub,Op::Mul,Op::Equal,Op::Less}) {
            auto m=VerifiedModule::verify({{binary("calc",type,opcode)}});
            Loaded native(m,"calc",optimization);
            for (unsigned a=0;a<cardinality;++a) for (unsigned b=0;b<cardinality;++b)
                compare(m,native,{number(type,a),number(type,b)});
        }
    }
}
bool comparison(Op code) {
    return code==Op::Equal || code==Op::NotEqual || code==Op::Less
        || code==Op::LessEqual || code==Op::Greater || code==Op::GreaterEqual;
}
// One object per type/policy and result family. A runtime opcode
// selects independent MIR blocks so every test exercises native operations
// without generating a separate shared library per operator.
Function dispatch(std::string name,Type type,Type count,std::vector<Op> codes,Type result) {
    Function f{std::move(name),{{0,U8},{1,type},{2,count}},result,{},site};
    Reg next=3;
    for (std::size_t i=0;i<codes.size();++i) {
        Reg selector=next++,equal=next++;
        BlockId selected=static_cast<BlockId>(2*i+1);
        BlockId fallback=static_cast<BlockId>(2*i+2);
        if (i+1<codes.size()) {
            f.blocks.push_back({{}, {constant(selector,number(U8,i)),op(equal,B,Op::Equal,{0,selector})},
                               branch(equal,{selected,{}},{fallback,{}})});
        } else f.blocks.push_back({{}, {}, jump(selected,{})});
        auto code=codes[i];
        std::vector<Reg> operands{1};
        if (code!=Op::Neg && code!=Op::BitNot && code!=Op::ConvertExact) operands.push_back(2);
        Reg calculated=next++;
        f.blocks.push_back({{}, {op(calculated,result,code,std::move(operands),add_site)},ret(calculated)});
    }
    return f;
}
void all_policies(NativeOptimization optimization) {
    const std::vector<Op> arithmetic_codes{Op::Add,Op::Sub,Op::Mul,Op::Neg,Op::FloorDiv,Op::Mod,
        Op::BitNot,Op::BitAnd,Op::BitOr,Op::BitXor,Op::Shl,Op::Shr};
    const std::vector<Op> compare_codes{Op::Equal,Op::NotEqual,Op::Less,Op::LessEqual,Op::Greater,Op::GreaterEqual};
    for (unsigned width : {1u,4u})
        for (auto policy : {OverflowPolicy::Checked,OverflowPolicy::Wrapping,OverflowPolicy::Saturating})
            for (auto type : {Type::integer(width,policy),Type::natural(width,policy)}) {
                for (const auto& codes : {arithmetic_codes,compare_codes}) {
                    Type result=comparison(codes[0])?B:type;
                    auto m=VerifiedModule::verify({{dispatch("numeric",type,type,codes,result)}});
                    Loaded native(m,"numeric",optimization);
                    for (std::size_t k=0;k<codes.size();++k)
                        for (unsigned a=0;a<(1u<<width);++a)
                            for (unsigned b=0;b<(1u<<width);++b)
                                compare(m,native,{number(U8,k),number(type,a),number(type,b)});
                }
            }
}
void wide_division_and_shifts(NativeOptimization optimization) {
    const std::vector<Op> divisions{Op::FloorDiv,Op::Mod};
    for (unsigned bits : {65u,257u,4096u}) {
        for (auto t : {Type::integer(bits),Type::natural(bits)}) {
            auto m=VerifiedModule::verify({{dispatch("wide_div",t,t,divisions,t)}});
            Loaded native(m,"wide_div",optimization);
            auto a=Value::integer(t,llvm::APInt::getOneBitSet(bits,bits-2)+llvm::APInt(bits,12345));
            auto max=Value::integer(t,t.is_signed()?llvm::APInt::getSignedMaxValue(bits):llvm::APInt::getMaxValue(bits));
            auto min=Value::integer(t,t.is_signed()?llvm::APInt::getSignedMinValue(bits):llvm::APInt(bits,0));
            auto negative_one=Value::integer(t,llvm::APInt::getAllOnes(bits));
            for (unsigned k=0;k<divisions.size();++k) {
                for (const auto& pair : std::vector<std::vector<Value>>{
                    {a,number(t,1234567)},{max,a},{max,number(t,1)},{min,negative_one},{a,negative_one},
                    {negative_one,a},{a,number(t,0)},{min,a},{number(t,0),max}})
                    compare(m,native,{number(U8,k),pair[0],pair[1]});
            }
        }
    }
    const std::vector<Op> shifts{Op::Shl,Op::Shr};
    for (auto policy : {OverflowPolicy::Checked,OverflowPolicy::Wrapping,OverflowPolicy::Saturating}) {
        auto t=Type::integer(257,policy);
        auto count=Type::integer(4096);
        auto m=VerifiedModule::verify({{dispatch("wide_shift",t,count,shifts,t)}});
        Loaded native(m,"wide_shift",optimization);
        auto max=Value::integer(t,llvm::APInt::getSignedMaxValue(t.bits));
        auto min=Value::integer(t,llvm::APInt::getSignedMinValue(t.bits));
        auto negative=Value::integer(count,llvm::APInt::getAllOnes(count.bits));
        auto big=Value::integer(count,llvm::APInt::getOneBitSet(count.bits,4000));
        for (unsigned k=0;k<shifts.size();++k)
            for (const auto& a : {number(t,0),number(t,1),max,min})
                for (const auto& c : {number(count,0),number(count,1),number(count,256),number(count,257),negative,big})
                    compare(m,native,{number(U8,k),a,c});
    }
}
void native_conversion(NativeOptimization optimization) {
    for (auto [s,t] : std::vector<std::pair<Type,Type>>{
             {Type::integer(8),Type::integer(65)},{Type::natural(8),Type::integer(9)},
             {Type::natural(257),Type::natural(4096,OverflowPolicy::Saturating)},
             {Type::integer(13),Type::integer(13,OverflowPolicy::Wrapping)}}) {
        Function f{"cast",{{0,s}},t,{{{}, {op(1,t,Op::ConvertExact,{0},add_site)},ret(1)}},site};
        auto m=VerifiedModule::verify({{f}});
        Loaded native(m,"cast",optimization);
        auto max=Value::integer(s,s.is_signed()?llvm::APInt::getSignedMaxValue(s.bits):llvm::APInt::getMaxValue(s.bits));
        auto min=Value::integer(s,s.is_signed()?llvm::APInt::getSignedMinValue(s.bits):llvm::APInt(s.bits,0));
        for (const auto& a : {max,min,number(s,0),number(s,1)}) compare(m,native,{a});
    }
}
void wide_arithmetic(NativeOptimization optimization) {
    for (auto width : {13u,64u,65u,257u}) {
        for (auto type : {Type::integer(width),Type::natural(width)}) {
            auto m=VerifiedModule::verify({{binary("wide",type,Op::Mul)}});
            Loaded native(m,"wide",optimization);
            auto a=Value::integer(type,llvm::APInt::getOneBitSet(width,width/2-1));
            auto max=Value::integer(type,type.is_signed()?llvm::APInt::getSignedMaxValue(width):llvm::APInt::getMaxValue(width));
            auto min=Value::integer(type,type.is_signed()?llvm::APInt::getSignedMinValue(width):llvm::APInt(width,0));
            for (auto args : std::vector<std::vector<Value>>{{a,a},{max,number(type,2)},{min,number(type,2)},
                      {max,number(type,0)},{min,number(type,1)},{number(type,7),number(type,9)}})
                compare(m,native,args);
        }
    }
    auto type=Type::integer(4096);
    auto m=VerifiedModule::verify({{binary("large",type,Op::Add)}});
    Loaded native(m,"large",optimization);
    auto x=Value::integer(type,llvm::APInt::getOneBitSet(4096,3001));
    compare(m,native,{x,x});
    auto max=Value::integer(type,llvm::APInt::getSignedMaxValue(4096));
    compare(m,native,{max,number(type,1)});
}
Module program() {
    Function sum{"sum",{{0,I}},I,{
        {{},{constant(1,number(I,0)),constant(2,number(I,1))},jump(1,{0,1,2})},
        {{{3,I},{4,I},{5,I}},
          {constant(6,number(I,0)),op(7,B,Op::Equal,{3,6})},branch(7,{2,{4}},{3,{3,4,5}})},
        {{{8,I}},{},ret(8)},
        {{{9,I},{10,I},{11,I}},
          {op(12,I,Op::Add,{10,9},add_site),op(13,I,Op::Sub,{9,11})},jump(1,{13,12,11})}
    },site};
    Function entry{"start",{{0,I}},I,{{{}, {op(1,I,Op::Call,{0},call_site,"sum")},ret(1)}},site};
    Function unused{"unused",{},B,{{{}, {constant(0,Value::boolean(true),{"unused.lsyn",0,1})},ret(0)}},site};
    return {{entry,sum,unused}};
}
void control(NativeOptimization optimization) {
    {
        auto at=[](unsigned n){return Span{"meter.lsyn",n,n+1};};
        Function helper{"increment",{{0,I}},I,{{{}, {
            constant(1,number(I,1),at(6)),op(2,I,Op::Add,{0,1},at(7))},ret(2,at(8))}},site};
        Function entry{"meter",{{0,I},{1,I}},I,{{{}, {
            constant(2,number(I,32767),at(1)),op(3,I,Op::BitAnd,{0,2},at(2)),
            op(4,Type::tuple({I,I}),Op::Tuple,{1,3},at(3)),
            Instruction{{5,I},Op::Project,{4},{},{},at(4),1},
            op(6,I,Op::Call,{5},at(5),"increment"),
            op(7,I,Op::BitNot,{6},at(9)),op(8,I,Op::Shr,{7,1},at(10)),
            op(9,I,Op::BitOr,{8,3},at(11))},ret(9,at(12))}},site};
        auto module=VerifiedModule::verify({{entry,helper}});
        Loaded meter(module,"meter",optimization);
        // Exhaust the budget at each distinct site, including both returns.
        // A paid overflow, negative shift or depth error must win over later sites.
        for (unsigned budget=0;budget<=13;++budget) {
            compare(module,meter,{number(I,5),number(I,1)},{budget,2});
            compare(module,meter,{number(I,32767),number(I,1)},{budget,2});
            compare(module,meter,{number(I,5),number(I,65535)},{budget,2});
            compare(module,meter,{number(I,5),number(I,1)},{budget,1});
        }
        compare(module,meter,{number(I,5),number(I,1)},{UINT64_MAX,2});
    }
    auto m=VerifiedModule::verify(program());
    Loaded native(m,"start",optimization);
    for (unsigned i=0;i<20;++i) compare(m,native,{number(I,i)});
    for (unsigned steps=0;steps<90;++steps)
        compare(m,native,{number(I,6)},ExecutionLimits{steps,7});
    for (unsigned depth=0;depth<4;++depth)
        compare(m,native,{number(I,6)},ExecutionLimits{1000,depth});
    compare(m,native,{number(I,1000)}); // checked overflow in a called function
    check(std::none_of(native.object.entry.sites.begin(),native.object.entry.sites.end(),
                      [](const NativeSite& s){return s.function=="unused";}),"unreachable function emitted");
    auto ir=emit_llvm_ir(m,"start",NativeOptions{{},optimization});
    check(!ir.entry.bigint_runtime && ir.text.find("syntrel_big_")==std::string::npos,
          "fixed-only module contains no BigInt runtime calls");
    check(ir.entry==native.object.entry,"IR and object diagnostic maps differ");
    if (optimization==NativeOptimization::O0) {
        check(ir.text.find("llvm.sadd.with.overflow.i16")!=std::string::npos,"checked intrinsic missing");
        check(ir.text.find("lang.fn.2")==std::string::npos,"unreachable function present in unoptimized IR");
    }
    Function parallel{"choose",{{0,B},{1,U8},{2,U8}},U8,
        {{{},{},branch(0,{1,{1}},{1,{2}})},{{{3,U8}},{},ret(3)}},site};
    auto choices=VerifiedModule::verify({{parallel}});
    Loaded chooser(choices,"choose",optimization);
    compare(choices,chooser,{Value::boolean(true),number(U8,10),number(U8,20)});
    compare(choices,chooser,{Value::boolean(false),number(U8,10),number(U8,20)});
    // A verified but disconnected MIR block must not emit a fictitious
    // predecessor, source site, or its otherwise-unused call target.
    parallel.blocks.push_back({{{5,U8}},
        {op(6,U8,Op::Call,{5},call_site,"unreachable")},ret(6)});
    Function dead{"unreachable",{{0,U8}},U8,{{{},{},ret(0)}},site};
    auto disconnected=VerifiedModule::verify({{parallel,dead}});
    auto disconnected_ir=emit_llvm_ir(disconnected,"choose",NativeOptions{{},optimization});
    check(disconnected_ir.entry==chooser.object.entry,"disconnected CFG changed reachability");
}
Value big(std::string_view s) { return numeric::parse_integer(s); }
Value big(int n) { return Value::big_integer(llvm::APInt(64,static_cast<std::uint64_t>(n),true)); }
VerifiedModule source_program(std::string_view source) {
    return hir::compile(frontend::parse(source,"native-source.lsyn"));
}
void bigint_native(NativeOptimization optimization) {
    const auto A=Type::big_integer();
    const std::vector<Op> arithmetic_codes{Op::Add,Op::Sub,Op::Mul,Op::Neg,Op::FloorDiv,Op::Mod,
        Op::BitNot,Op::BitAnd,Op::BitOr,Op::BitXor,Op::Shl,Op::Shr};
    const std::vector<Op> compare_codes{Op::Equal,Op::NotEqual,Op::Less,Op::LessEqual,Op::Greater,Op::GreaterEqual};
    auto arithmetic=VerifiedModule::verify({{dispatch("big_arithmetic",A,A,arithmetic_codes,A)}});
    auto comparison=VerifiedModule::verify({{dispatch("big_compare",A,A,compare_codes,B)}});
    Loaded calc(arithmetic,"big_arithmetic",optimization);
    Loaded cmp(comparison,"big_compare",optimization);
    check(calc.object.entry.bigint_runtime && cmp.object.entry.bigint_runtime,"Int selects modular runtime");
    for (int a=-8;a<=8;++a) for (int b=-8;b<=8;++b) {
        for (std::size_t k=0;k<arithmetic_codes.size();++k) compare(arithmetic,calc,{number(U8,k),big(a),big(b)});
        for (std::size_t k=0;k<compare_codes.size();++k) compare(comparison,cmp,{number(U8,k),big(a),big(b)});
    }
    std::map<std::string,Op> codes{{"add",Op::Add},{"sub",Op::Sub},{"mul",Op::Mul},{"div",Op::FloorDiv},
        {"mod",Op::Mod},{"and",Op::BitAnd},{"or",Op::BitOr},{"xor",Op::BitXor},{"eq",Op::Equal},
        {"ne",Op::NotEqual},{"lt",Op::Less},{"le",Op::LessEqual},{"gt",Op::Greater},{"ge",Op::GreaterEqual},
        {"shl",Op::Shl},{"shr",Op::Shr},{"neg",Op::Neg},{"not",Op::BitNot}};
    std::ifstream corpus(LANG_BIGINT_ORACLE);
    if (!corpus) throw std::runtime_error("cannot read arbitrary Int oracle");
    std::string line;
    unsigned cases=0;
    while (std::getline(corpus,line)) {
        if (line.empty() || line.starts_with('#')) continue;
        std::istringstream row(line);
        std::string name,a,b,wanted;
        if (!(row>>name>>a>>b>>wanted)) throw std::runtime_error("invalid arbitrary oracle row");
        auto code=codes.at(name);
        auto found=std::find(arithmetic_codes.begin(),arithmetic_codes.end(),code);
        if (found!=arithmetic_codes.end()) {
            std::vector<Value> args{number(U8,found-arithmetic_codes.begin()),big(a),b=="-"?big(0):big(b)};
            compare(arithmetic,calc,args);
            check(calc.execute(args).str()==wanted,"independent Python runtime oracle");
        } else {
            auto k=std::find(compare_codes.begin(),compare_codes.end(),code)-compare_codes.begin();
            std::vector<Value> args{number(U8,k),big(a),big(b)};
            compare(comparison,cmp,args);
            check(cmp.execute(args).str()==wanted,"independent Python runtime comparison");
        }
        ++cases;
    }
    check(cases==480,"native oracle completeness");
    const ExecutionLimits bits{1000,32,8,1024};
    compare(arithmetic,calc,{number(U8,0),big(127),big(1)},bits);
    compare(arithmetic,calc,{number(U8,0),big(-128),big(127)},bits);
    compare(arithmetic,calc,{number(U8,4),big(-128),big(-1)},bits);
    compare(arithmetic,calc,{number(U8,5),big(-128),big(-1)},bits);
    compare(arithmetic,calc,{number(U8,2),big(-128),big(1)},bits);
    compare(arithmetic,calc,{number(U8,2),big(-128),big(-1)},bits);
    compare(arithmetic,calc,{number(U8,10),big(-1),big(7)},bits);
    compare(arithmetic,calc,{number(U8,10),big(1),big(7)},bits);
    compare(arithmetic,calc,{number(U8,10),big(1),big("123456789012345678901234567890")});
    compare(arithmetic,calc,{number(U8,10),big(0),big("123456789012345678901234567890")});
    compare(arithmetic,calc,{number(U8,11),big(-1),big("123456789012345678901234567890")});
    compare(arithmetic,calc,{number(U8,0),big(128),big(1)},bits);
    // A malformed/noncanonical argument may not become an implicit Int.
    auto packed=pack_arguments(calc.object.entry,{number(U8,0),big(1),big(1)});
    std::vector<std::uint8_t> out(20,0x7e); auto unchanged=out;
    uint32_t location=99;
    auto invoke=[&](const std::vector<std::uint8_t>& bytes,uint64_t cap,uint32_t budget_bits=65536) {
        return calc.invoke_big(bytes.data(),bytes.size(),out.data(),cap,1000,32,budget_bits,1024,nullptr,&location);
    };
    auto invalid=packed;
    invalid[1]=0; // zero bit width
    check(invoke(invalid,out.size())==SYNTREL_BAD_ARGUMENT && out==unchanged,"zero dynamic width rejected");
    invalid=packed; invalid[5]=0xff; // padding
    check(invoke(invalid,out.size())==SYNTREL_BAD_ARGUMENT && out==unchanged,"invalid dynamic padding");
    invalid=packed; invalid[5]=0; // width 2 for zero, not canonical
    check(invoke(invalid,out.size())==SYNTREL_BAD_ARGUMENT && out==unchanged,"noncanonical dynamic width");
    invalid=packed; invalid.pop_back();
    check(invoke(invalid,out.size())==SYNTREL_BAD_ARGUMENT && out==unchanged,"truncated dynamic input");
    invalid=packed; invalid.push_back(0);
    check(invoke(invalid,out.size())==SYNTREL_BAD_ARGUMENT && out==unchanged,"trailing dynamic input");
    check(invoke(packed,4)==SYNTREL_OUTPUT_SIZE && out==unchanged,"small output buffer rejected");
    check(invoke(packed,out.size(),maximum_bigint_bits+1)==SYNTREL_BIGINT_CONFIGURATION && out==unchanged,"runtime configuration validation");
}
void bigint_lifetimes(NativeOptimization optimization) {
    const auto A=Type::big_integer();
    constexpr std::string_view source=R"LANG(function identity(x: Int) -> Int:
    return x

function count(n: Int) -> Int:
    var i = 0
    var total = 0
    while i < n:
        total = identity(total + 1)
        i += 1
    return total

function factorial(n: Int) -> Int:
    if n < 2:
        return 1
    return n * factorial(n - 1)

function mixed(x: Int[32], y: Int) -> Bool:
    return (x as Int) < y

function shifted(x: Int, n: UInt[16]) -> Int:
    return x << n

function fixed_shift(x: Int[32], n: Int) -> Int[32]:
    return x >> n

function same(x: Int) -> Int:
    return x as Int
)LANG";
    auto m=source_program(source);
    Loaded count(m,"count",optimization);
    compare(m,count,{big(100)});
    compare(m,count,{big(10000)});
    ExecutionMetrics metrics;
    auto result=interpret(m,"count",{big(10000)},{},&metrics);
    check(result==big(10000),"count result");
    compare(m,count,{big(10000)},ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
    compare(m,count,{big(10)},ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
    for (unsigned budget=0;budget<50;++budget)
        compare(m,count,{big(20)},ExecutionLimits{budget,1024,65536,1024});
    Loaded factorial(m,"factorial",optimization);
    for (int n:{0,1,2,5,30,100}) compare(m,factorial,{big(n)});
    for (unsigned depth=0;depth<8;++depth) compare(m,factorial,{big(10)},ExecutionLimits{10000,depth,65536,1024});
    for (unsigned bytes=0;bytes<130;bytes+=8)
        compare(m,factorial,{big(10)},ExecutionLimits{10000,100,65536,bytes});
    Loaded mixed(m,"mixed",optimization);
    compare(m,mixed,{number(Type::integer(32),-5),big(-1)});
    compare(m,mixed,{number(Type::integer(32),5),big(-1)});
    Loaded shifted(m,"shifted",optimization);
    compare(m,shifted,{big(-5),number(Type::natural(16),2000)});
    Loaded fixed_shift(m,"fixed_shift",optimization);
    compare(m,fixed_shift,{number(Type::integer(32),-7),big("12345678901234567890")});
    compare(m,fixed_shift,{number(Type::integer(32),-7),big(-1)});
    Loaded same(m,"same",optimization);
    compare(m,same,{big("123456789012345678901234567890")});
    // Parallel edges and repeated aliases: acquire before release, charge
    // the final logical set, not the transient reference count.
    Function f{"alias",{{0,B},{1,A},{2,A}},A,{
        {{},{},branch(0,{1,{1,1}},{1,{2,1}})},
        {{{3,A},{4,A}},{op(5,A,Op::Add,{3,4})},ret(5)}
    },site};
    auto alias=VerifiedModule::verify({{f}});
    Loaded aliases(alias,"alias",optimization);
    for (auto choice:{false,true}) {
        compare(alias,aliases,{Value::boolean(choice),big(2),big(7)});
        for (unsigned bytes=0;bytes<=48;bytes+=8)
            compare(alias,aliases,{Value::boolean(choice),big(2),big(7)},ExecutionLimits{1000,32,65536,bytes});
    }
}
void recursive(NativeOptimization optimization) {
    Function f{"factorial",{{0,I}},I,{
        {{},{constant(1,number(I,2)), op(2,B,Op::Less,{0,1})},branch(2,{1,{}},{2,{}})},
        {{},{constant(3,number(I,1))},ret(3)},
        {{},{constant(4,number(I,1)),op(5,I,Op::Sub,{0,4}),
             op(6,I,Op::Call,{5},call_site,"factorial"),op(7,I,Op::Mul,{0,6},add_site)},ret(7)}
    },site};
    auto m=VerifiedModule::verify({{f}});
    Loaded native(m,"factorial",optimization);
    for (unsigned n=0;n<10;++n)
        for (unsigned depth=0;depth<11;++depth)
            compare(m,native,{number(I,n)},ExecutionLimits{1000,depth});
    for (unsigned steps=0;steps<100;++steps)
        compare(m,native,{number(I,6)},ExecutionLimits{steps,100});
}
void abi(NativeOptimization optimization) {
    Function f{"abi",{{0,U},{1,B},{2,Type::integer(13)}},Type::integer(13),
        {{{},{},ret(2)}},site};
    auto m=VerifiedModule::verify({{f}});
    Loaded native(m,"abi",optimization);
    compare(m,native,{Value::unit(),Value::boolean(true),number(Type::integer(13),0x1fff)});
    auto args=pack_arguments(native.object.entry,{Value::unit(),Value::boolean(true),number(Type::integer(13),0x1fff)});
    check(args==std::vector<std::uint8_t>{0,1,0xff,0x1f},"little-endian non-byte width ABI");
    std::vector<std::uint8_t> out{0x55,0x55}; std::uint32_t site_id=0;
    auto invoke_bad=[&](const std::uint8_t* p,std::uint64_t n,std::uint8_t* r,std::uint64_t size,std::uint32_t* location){
        check(native.invoke(p,n,r,size,100,10,location)==SYNTREL_BAD_ARGUMENT,"invalid ABI buffer accepted");
        check(out==std::vector<std::uint8_t>{0x55,0x55},"invalid ABI changed result");
    };
    invoke_bad(args.data(),args.size()-1,out.data(),out.size(),&site_id);
    invoke_bad(nullptr,args.size(),out.data(),out.size(),&site_id);
    invoke_bad(args.data(),args.size(),nullptr,out.size(),&site_id);
    invoke_bad(args.data(),args.size(),out.data(),1,&site_id);
    invoke_bad(args.data(),args.size(),out.data(),out.size(),nullptr);
    auto bad=args; bad[0]=1;
    invoke_bad(bad.data(),bad.size(),out.data(),out.size(),&site_id);
    bad=args; bad[1]=2;
    invoke_bad(bad.data(),bad.size(),out.data(),out.size(),&site_id);
    bad=args; bad[3]=0xff;
    invoke_bad(bad.data(),bad.size(),out.data(),out.size(),&site_id);
    reject("E_ARGUMENT",[&]{pack_arguments(native.object.entry,{Value::unit(),Value::boolean(false),number(I,1)});});
    compare(m,native,{Value::unit(),Value::boolean(false),number(I,1)});
    compare(m,native,{});
    reject("E_INTERNAL",[&]{unpack_result(native.object.entry,std::vector<std::uint8_t>{0xff,0xff});});
    Function unit{"unit",{},U,{{{}, {constant(0,Value::unit())},ret(0)}},site};
    auto um=VerifiedModule::verify({{unit}});
    Loaded unative(um,"unit",optimization);
    compare(um,unative,{});
}
void hir_to_native(NativeOptimization optimization) {
    using namespace lang::hir;
    auto literal=[](Value v){return Expr{ExprKind::Literal,{}, {},std::move(v),site};};
    auto n=[&](int x){return literal(number(I,x));};
    auto name=[](std::string x){return Expr{ExprKind::Name,{},std::move(x),{},site};};
    auto apply=[](ExprKind k,std::vector<Expr> args,Span span=site){
        return Expr{k,std::move(args),{},{},std::move(span)};
    };
    auto assign=[](std::string x,Expr e,StmtKind k){return Stmt{k,std::move(x),{},{std::move(e)},{},{},site};};
    auto return_expr=[](Expr e){return Stmt{StmtKind::Return,{},{},{std::move(e)},{},{},ret_site};};
    auto bomb=apply(ExprKind::Add,{n(32767),n(1)},add_site);
    Definition main{"main",{{"take",B,site}},I,{
        assign("x",n(5),StmtKind::Var),
        assign("x",apply(ExprKind::If,{name("take"),n(2),bomb}),StmtKind::AddAssign),
        return_expr(name("x"))
    },site};
    auto module=hir::compile({main});
    Loaded native(module,"main",optimization);
    compare(module,native,{Value::boolean(true)});
    compare(module,native,{Value::boolean(false)});
    for (unsigned steps=0;steps<30;++steps)
        compare(module,native,{Value::boolean(true)},ExecutionLimits{steps,10});
}
void cross_and_executable() {
    auto m=VerifiedModule::verify(program());
    for (auto target : {"arm64-apple-macosx15.0.0","x86_64-unknown-linux-gnu","aarch64-unknown-linux-gnu"}) {
        auto artifact=emit_object(m,"start",NativeOptions{target,NativeOptimization::O2});
        auto bytes=llvm::StringRef(reinterpret_cast<const char*>(artifact.object.data()),artifact.object.size());
        auto object=llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes,"cross"));
        if (!object) throw std::runtime_error(llvm::toString(object.takeError()));
        const auto& obj=**object;
        bool x86=std::string_view(target).starts_with("x86");
        check(obj.getArch()==(x86?llvm::Triple::x86_64:llvm::Triple::aarch64),"cross object architecture");
        check(std::string_view(target).find("apple")!=std::string_view::npos ? obj.isMachO() : obj.isELF(),"cross object format");
        bool exported=false;
        for (const auto& symbol : obj.symbols()) {
            auto name=symbol.getName();
            if (!name) throw std::runtime_error(llvm::toString(name.takeError()));
            if (*name=="syntrel_entry" || *name=="_syntrel_entry") exported=true;
        }
        check(exported,"C ABI symbol not emitted");

        // start calls sum; unused is a separate root. Both roots must survive O2.
        const std::string_view roots[]={"start","unused"};
        auto probe=emit_library_probe(m,roots,NativeOptions{target});
        auto view=llvm::StringRef(reinterpret_cast<const char*>(probe.data()),probe.size());
        auto lib=llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(view,"library"));
        if (!lib) throw std::runtime_error(llvm::toString(lib.takeError()));
        check((*lib)->getArch()==obj.getArch() && (*lib)->isMachO()==obj.isMachO(),"library format and architecture");
        bool first=false,second=false;
        for (auto symbol:(*lib)->symbols()) {
            auto name=symbol.getName();
            if (!name) throw std::runtime_error(llvm::toString(name.takeError()));
            first|=name->ends_with("lang.fn.0");
            second|=name->ends_with("lang.fn.2");
            check(!name->contains("syntrel_entry"),"probe unexpectedly emitted a packed wrapper");
        }
        check(first && second,"optimized library lost a public root");
    }
    reject("E_TARGET",[&]{emit_object(m,"start",NativeOptions{"wasm64-unknown-unknown",NativeOptimization::O2});});
    reject("E_FUNCTION",[&]{emit_object(m,"missing");});
    const auto callback=Type::callable({I},I);
    Function identity{"identity",{{0,callback}},callback,{{{},{},ret(0)}},site};
    auto higher_order=VerifiedModule::verify({{identity}});
    reject("E_ABI",[&]{emit_object(higher_order,"identity");});
    const std::string_view callback_root[]={"identity"};
    check(!emit_library_probe(higher_order,callback_root).empty(),"closure parameter needs no packed ABI");
    check(emit_library_probe(m,{}).empty(),"declaration-only probe should not emit functions");
    reject("E_TARGET",[&]{emit_library_probe(m,{},NativeOptions{"wasm32-unknown-unknown"});});
    auto too_wide=Type::integer(4097);
    auto wide=VerifiedModule::verify({{binary("wide",too_wide,Op::Add)}},VerifyLimits{4097});
    check(interpret(wide,"wide",{number(too_wide,1),number(too_wide,2)})==number(too_wide,3),
          "interpreter width budget distinct from native");
    reject("E_LIMIT",[&]{emit_object(wide,"wide");});
    reject("E_LIMIT",[&]{emit_llvm_ir(m,"start",NativeOptions{{},NativeOptimization::O0,8});});
    Function wide_local{"wide_local",{},B,{{{},
        {constant(0,number(too_wide,1)),constant(1,Value::boolean(true))},ret(1)}},site};
    auto local=VerifiedModule::verify({{wide_local}},VerifyLimits{4097});
    reject("E_LIMIT",[&]{emit_object(local,"wide_local");});
    Temp temp;
    auto obj=temp.path("main.o"),src=temp.path("driver.c"),exe=temp.path("program");
    auto artifact=emit_object(m,"start");
    write_object(obj,artifact);
    write_file(src,R"C(#include <lang/native_abi.h>
int main(void) {
    uint8_t args[2]={10,0}, out[2]={0,0};
    uint32_t site=99;
    int32_t status=syntrel_entry(args,2,out,2,1000,20,&site);
    return status || site || out[0]!=55 || out[1]!=0;
}
)C");
    run_command(LANG_TEST_CC,{"-I",LANG_TEST_INCLUDE,src,obj,"-o",exe});
    run_command(exe,{});
    ++checks;
}
// Optional cross-execution fixtures. No Docker dependency for normal CTest.
// Both artifacts are linked and executed from a C program on the target.
void tuple_native(NativeOptimization optimization) {
    auto fixed=source_program(R"LANG(function reverse(p: (Bool, (Int[65], Unit), UInt[3])) -> (UInt[3], (Int[65], Unit), Bool):
    return (p[2], p[1], p[0])

function same(a: (Bool, (Int[65], Unit), UInt[3]), b: (Bool, (Int[65], Unit), UInt[3])) -> Bool:
    return a == b
)LANG");
    auto wide=Type::integer(65), small=Type::natural(3);
    auto p=Value::tuple({Value::boolean(true),Value::tuple({Value::integer(wide,llvm::APInt::getSignedMinValue(65)),Value::unit()}),number(small,5)});
    auto q=Value::tuple({Value::boolean(false),p.elements[1],p.elements[2]});
    Loaded reversed(fixed,"reverse",optimization);
    check(!reversed.object.entry.bigint_runtime,"fixed tuple must not require Int runtime");
    compare(fixed,reversed,{p});
    check(reversed.execute({p})==Value::tuple({p.elements[2],p.elements[1],p.elements[0]}),"fixed tuple reverse");
    auto fixed_bytes=pack_arguments(reversed.object.entry,{p});
    check(fixed_bytes.size()==12 && fixed_bytes[0]==1 && fixed_bytes[9]==1 && fixed_bytes[10]==0 && fixed_bytes[11]==5,"canonical nested tuple ABI");
    std::vector<std::uint8_t> out(reversed.object.entry.result_bytes,0xa5),unchanged=out;
    std::uint32_t err=99;
    fixed_bytes[9]=0xff;
    check(reversed.invoke(fixed_bytes.data(),fixed_bytes.size(),out.data(),out.size(),100,4,&err)==SYNTREL_BAD_ARGUMENT && out==unchanged,"nested padding rejected atomically");
    Loaded same(fixed,"same",optimization);
    compare(fixed,same,{p,p});
    compare(fixed,same,{p,q});
    check(same.execute({p,q})==Value::boolean(false),"fixed tuple unequal differs only in first leaf");

    auto dynamic=source_program(R"LANG(function echo(p: (UInt[3], (Int, Bool), Int)) -> (UInt[3], (Int, Bool), Int):
    return p

function swap(p: (Int, Int), n: Int) -> (Int, (Int, Int), Bool):
    var pair = p
    var i = n
    while i > 0:
        val (a, b) = pair
        pair = (b, a)
        i -= 1
    val (x, y) = pair
    return (x, (y, x), pair == p)

function same_big(p: (Int, (Bool, Int)), q: (Int, (Bool, Int))) -> Bool:
    return p != q

function call_swap(p: (Int, Int), n: Int) -> (Int, (Int, Int), Bool):
    return swap(p, n)
)LANG");
    auto wide_int=big("12345678901234567890123456789012345678901234567890");
    auto negative=big("-987654321098765432109876543210987654321");
    auto arg=Value::tuple({number(small,7),Value::tuple({wide_int,Value::boolean(true)}),negative});
    Loaded echo(dynamic,"echo",optimization);
    check(echo.object.entry.bigint_runtime,"tuple leaves select runtime");
    compare(dynamic,echo,{arg});
    check(echo.execute({arg})==arg,"dynamic nested tuple identity");
    auto packed=pack_arguments(echo.object.entry,{arg});
    auto minimal=echo.object.entry.result_bytes;
    check(minimal==12 && packed.size()>minimal,"mixed tuple dynamic minimum");
    auto capacity=native_result_capacity(echo.object.entry,1024);
    std::vector<std::uint8_t> dynamic_output(capacity,0x5c),not_written=dynamic_output;
    std::uint64_t peak=0;
    check(echo.invoke_big(packed.data(),packed.size(),dynamic_output.data(),minimal,100,4,1024,4096,&peak,&err)==SYNTREL_OUTPUT_SIZE && dynamic_output==not_written,
          "late variable result capacity rejected before first fixed-field store");
    check(echo.invoke_big(packed.data(),packed.size(),dynamic_output.data(),capacity,100,4,1024,4096,&peak,&err)==SYNTREL_OK && !err,"mixed tuple encoding");
    check(std::equal(packed.begin(),packed.end(),dynamic_output.begin()),"mixed tuple byte order roundtrip");
    check(std::all_of(dynamic_output.begin()+packed.size(),dynamic_output.end(),[](auto b){return b==0x5c;}),"mixed tuple leaves unused capacity untouched");
    auto invalid=packed; invalid[0]=0xff;
    dynamic_output=not_written;
    check(echo.invoke_big(invalid.data(),invalid.size(),dynamic_output.data(),capacity,100,4,1024,4096,&peak,&err)==SYNTREL_BAD_ARGUMENT && dynamic_output==not_written,"mixed padding rejected");
    invalid=packed; invalid.pop_back();
    check(echo.invoke_big(invalid.data(),invalid.size(),dynamic_output.data(),capacity,100,4,1024,4096,&peak,&err)==SYNTREL_BAD_ARGUMENT && dynamic_output==not_written,"mixed truncation rejected");
    invalid=packed; invalid.push_back(0);
    check(echo.invoke_big(invalid.data(),invalid.size(),dynamic_output.data(),capacity,100,4,1024,4096,&peak,&err)==SYNTREL_BAD_ARGUMENT && dynamic_output==not_written,"mixed trailing argument rejected");
    for (unsigned bits:{0u,1u,64u,128u,1024u}) for (std::size_t budget:{0u,8u,32u,256u,4096u})
        compare(dynamic,echo,{arg},ExecutionLimits{100,4,bits,budget});

    Loaded swapped(dynamic,"swap",optimization);
    Loaded called(dynamic,"call_swap",optimization);
    compare(dynamic,called,{Value::tuple({wide_int,negative}),big(3)});
    compare(dynamic,called,{Value::tuple({wide_int,wide_int}),big(2)});
    compare(dynamic,called,{Value::tuple({wide_int,negative}),big(2)},ExecutionLimits{100,1});
    for (std::size_t budget:{0u,8u,32u,64u,128u,256u,512u})
        compare(dynamic,called,{Value::tuple({wide_int,negative}),big(2)},ExecutionLimits{1000,4,1024,budget});
    for (const auto& pair:{Value::tuple({wide_int,negative}),Value::tuple({wide_int,wide_int}),Value::tuple({big(0),big(1)})}) {
        for (int n=0;n<6;++n) {
            std::vector<Value> args{pair,big(n)};
            auto expected=interpret(dynamic,"swap",args);
            check(expected==Value::tuple({pair.elements[n%2],Value::tuple({pair.elements[1-n%2],pair.elements[n%2]}),
                      Value::boolean(n%2==0 || pair.elements[0]==pair.elements[1])}),"loop tuple permutation oracle");
            compare(dynamic,swapped,args);
            ExecutionMetrics metrics; interpret(dynamic,"swap",args,{},&metrics);
            compare(dynamic,swapped,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
            if (metrics.peak_bigint_bytes)
                compare(dynamic,swapped,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
            for (unsigned steps=0;steps<20;++steps) compare(dynamic,swapped,args,ExecutionLimits{steps,1024});
        }
    }
    Loaded differing(dynamic,"same_big",optimization);
    auto x=Value::tuple({wide_int,Value::tuple({Value::boolean(false),negative})});
    auto y=Value::tuple({wide_int,Value::tuple({Value::boolean(false),wide_int})});
    compare(dynamic,differing,{x,x});
    compare(dynamic,differing,{x,y});
    check(differing.execute({x,y})==Value::boolean(true),"arbitrary Int tuple equality is numeric at every leaf");

    // Composite MIR literal (not just parser-generated Tuple instructions).
    Function literal_fn{"literal",{},arg.type,{{{},{constant(0,arg)},ret(0)}},site};
    auto literals=VerifiedModule::verify({{literal_fn}});
    Loaded literal(literals,"literal",optimization);
    compare(literals,literal,{});
    for (unsigned bits:{0u,64u,128u,1024u}) for (std::size_t budget:{0u,8u,32u,256u})
        compare(literals,literal,{},ExecutionLimits{100,4,bits,budget});
}

void named_product_native(NativeOptimization optimization) {
    auto fixed=source_program(R"LANG(struct Marker:
    pass
struct State:
    var x: UInt[3]
    marker: Marker
    flag: Bool
function change(p: State, n: UInt[3]) -> record(before: State, after: State):
    var changed = p
    changed.x += n
    return record(before = p, after = changed)
function empty(p: Marker) -> Marker:
    return p
)LANG");
    auto small=Type::natural(3);
    const auto& state=fixed.function("change").parameters[0].type;
    auto marker_value=Value::product(state.elements[1],{});
    auto make=[&](int n){return Value::product(state,{number(small,n),marker_value,Value::boolean(true)});};
    Loaded changed(fixed,"change",optimization);
    check(!changed.object.entry.bigint_runtime,"fixed nominal products need no Int runtime");
    compare(fixed,changed,{make(3),number(small,2)});
    check(changed.execute({make(3),number(small,2)}).str()=="record(after = State(x = 5, marker = Marker(), flag = true), before = State(x = 3, marker = Marker(), flag = true))","fixed update and structural field order");
    compare(fixed,changed,{make(7),number(small,1)}); // checked overflow
    auto packed=pack_arguments(changed.object.entry,{make(3),number(small,2)});
    check(packed==std::vector<std::uint8_t>({3,0,1,2}),"empty marker has canonical byte");
    std::vector<std::uint8_t> out(changed.object.entry.result_bytes,0xd7),unchanged=out;
    packed[1]=1;
    std::uint32_t err=99;
    check(changed.invoke(packed.data(),packed.size(),out.data(),out.size(),100,4,&err)==SYNTREL_BAD_ARGUMENT && out==unchanged,"nonzero empty structure marker rejected");
    Loaded empty(fixed,"empty",optimization);
    compare(fixed,empty,{marker_value});
    check(empty.object.entry.args_bytes==1 && empty.object.entry.result_bytes==1,"nonempty host buffer even for empty product");

    auto dynamic=source_program(R"LANG(function entry(p: Outer, step: Int, n: Int) -> record(after: Outer, before: Outer, equal: Bool):
    val original = p
    var moved = p
    var remaining = n
    while remaining > 0:
        moved.inner.x += step
        moved.inner.y = moved.inner.x
        remaining -= 1
    return record(equal = moved == original, before = original, after = moved)

struct Outer:
    var inner: Pair
    marker: Marker
    flag: Bool
struct Pair:
    var x: Int
    var y: Int
struct Marker:
    pass

function wrapped(p: Outer, step: Int, n: Int) -> record(after: Outer, before: Outer, equal: Bool):
    return entry(n = n, p = p, step = step)
)LANG");
    const auto& outer=dynamic.function("entry").parameters[0].type;
    const auto& pair=outer.elements[0];
    auto x=big("12345678901234567890123456789012345678901234567890");
    auto y=big("-987654321098765432109876543210987654321");
    auto construct=[&](Value a,Value b) {
        return Value::product(outer,{Value::product(pair,{std::move(a),std::move(b)}),Value::product(outer.elements[1],{}),Value::boolean(true)});
    };
    Loaded entry(dynamic,"entry",optimization);
    Loaded wrapped(dynamic,"wrapped",optimization);
    check(entry.object.entry.bigint_runtime,"nested named product selects BigInt runtime");
    for (const auto& original:{construct(x,y),construct(x,x),construct(big(1),big(0))}) {
        for (int n=0;n<5;++n) {
            std::vector<Value> args{original,big(3),big(n)};
            auto input_x=original.elements[0].elements[0];
            auto expected_x=Value::big_integer(input_x.bits.sextOrTrunc(input_x.bits.getBitWidth()+8)+llvm::APInt(input_x.bits.getBitWidth()+8,3*n));
            auto expected_y=n?expected_x:original.elements[0].elements[1];
            auto expected_after=construct(expected_x,expected_y);
            auto result=entry.execute(args);
            check(result.elements[0]==expected_after && result.elements[1]==original && result.elements[2]==Value::boolean(n==0),
                  "independent nested update and immutable snapshot oracle");
            compare(dynamic,entry,args);
            compare(dynamic,wrapped,args);
            ExecutionMetrics metrics; interpret(dynamic,"entry",args,{},&metrics);
            compare(dynamic,entry,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
            compare(dynamic,entry,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
            for (unsigned steps=0;steps<12;++steps) compare(dynamic,entry,args,ExecutionLimits{steps,1024});
        }
    }
    // Explicit arguments are evaluated in source order, before they are
    // rearranged for a constructor, record or ordinary function call.
    auto order=source_program(R"LANG(struct Pair:
    x: Int[8]
    y: Int[8]
function check_pair(n: Int[8]) -> Pair:
    return Pair(y = n // (0 as Int[8]), x = n + (1 as Int[8]))
function check_record(n: Int[8]) -> record(x: Int[8], y: Int[8]):
    return record(y = n // (0 as Int[8]), x = n + (1 as Int[8]))
function combine(x: Int[8], y: Int[8]) -> Int[8]:
    return x + y
function check_call(n: Int[8]) -> Int[8]:
    return combine(y = n // (0 as Int[8]), x = n + (1 as Int[8]))
)LANG");
    for (auto name:{"check_pair","check_record","check_call"}) {
        Loaded program(order,name,optimization);
        auto arg=number(I8,127);
        reject("E_DIVIDE_ZERO",[&]{program.execute({arg});});
        compare(order,program,{arg});
    }
}

void enum_native(NativeOptimization optimization) {
    auto fixed=source_program(R"LANG(enum Choice:
    Empty
    Byte(value: UInt[3])
    Pair(flag: Bool, value: Int[16])
function echo(p: Choice) -> Choice:
    return p
function describe(p: Choice) -> Int:
    return match p:
        case Empty:
            0
        case Byte(val v):
            v as Int
        case Pair(true, val v):
            v as Int
        case Pair(false, *_):
            -1
function same(p: Choice, q: Choice) -> Bool:
    return p == q
)LANG");
    const auto& choice=fixed.function("echo").result;
    std::vector<Value> values{Value::variant(choice,0,{}),Value::variant(choice,1,{number(Type::natural(3),7)}),
        Value::variant(choice,2,{Value::boolean(true),number(I,42)}),Value::variant(choice,2,{Value::boolean(false),number(I,42)})};
    Loaded echo(fixed,"echo",optimization);
    check(!echo.object.entry.bigint_runtime && echo.object.entry.args_bytes==4 && echo.object.entry.result_bytes==4,"fixed enum uses variable-length scalar ABI");
    check(native_result_capacity(echo.object.entry)==7,"fixed enum capacity is longest active payload");
    for (const auto& value:values) compare(fixed,echo,{value});
    auto packed=pack_arguments(echo.object.entry,{values[2]});
    check(packed==std::vector<std::uint8_t>({2,0,0,0,1,42,0}),"tag and active fields only");
    std::vector<std::uint8_t> out(7,0xa5),unchanged=out;
    std::uint32_t err=99;
    check(echo.invoke(packed.data(),packed.size(),out.data(),4,100,4,&err)==SYNTREL_OUTPUT_SIZE && out==unchanged,"fixed enum output checked before tag store");
    auto invalid=packed; invalid[0]=3;
    check(echo.invoke(invalid.data(),invalid.size(),out.data(),out.size(),100,4,&err)==SYNTREL_BAD_ARGUMENT && out==unchanged,"invalid host tag rejected");
    invalid=packed; invalid.pop_back();
    check(echo.invoke(invalid.data(),invalid.size(),out.data(),out.size(),100,4,&err)==SYNTREL_BAD_ARGUMENT && out==unchanged,"truncated active payload rejected");
    invalid=packed; invalid.push_back(0);
    check(echo.invoke(invalid.data(),invalid.size(),out.data(),out.size(),100,4,&err)==SYNTREL_BAD_ARGUMENT && out==unchanged,"trailing inactive payload rejected");
    auto empty=pack_arguments(echo.object.entry,{values[0]});
    check(echo.invoke(empty.data(),empty.size(),out.data(),out.size(),100,4,&err)==SYNTREL_OK && !err
          && std::equal(empty.begin(),empty.end(),out.begin()) && out[4]==0xa5,"only active prefix written");
    Loaded same(fixed,"same",optimization);
    for (const auto& a:values) for (const auto& b:values) {
        compare(fixed,same,{a,b});
        check(same.execute({a,b})==Value::boolean(a==b),"fixed enum equality oracle");
    }
    Loaded describe(fixed,"describe",optimization);
    const std::vector<std::string> expected{"0","7","42","-1"};
    for (std::size_t i=0;i<values.size();++i) {
        compare(fixed,describe,{values[i]});
        check(describe.execute({values[i]}).str()==expected[i],"exhaustive match oracle");
    }

    auto dynamic=source_program(R"LANG(enum Nested:
    None
    Count(value: Int)
enum Entry:
    Empty
    Data(value: Int, nested: Nested)
    Alternate(other: Int)
function change(p: Entry, delta: Int, count: Int) -> Entry:
    var current = p
    var i = count
    while i > 0:
        current = match current:
            case Empty:
                Entry.Data(delta, Nested.None)
            case Data(val v, None):
                Entry.Data(v + delta, Nested.Count(v))
            case Data(val v, Count(val n)):
                Entry.Alternate(v + n)
            case Alternate(val other):
                Entry.Empty
        i -= 1
    return current
function wrapped(p: Entry, delta: Int, count: Int) -> (Entry, Bool):
    val previous = p
    val current = change(p, delta, count)
    return (current, current == previous)
function same(p: Entry, q: Entry) -> Bool:
    return p != q
function echo(p: Entry) -> Entry:
    return p
function alternative() -> Int:
    return match (1, 2):
        case (val item, 2) | (1, val item) if item == 2:
            item
        case _:
            0
)LANG");
    const auto& entry=dynamic.function("change").result;
    const auto& nested=entry.elements[1].elements[1];
    auto huge=big("1234567890123456789012345678901234567890");
    auto neg=big("-123456789012345678901234567890");
    auto none=Value::variant(nested,0,{}), count=Value::variant(nested,1,{huge});
    std::vector<Value> cases{Value::variant(entry,0,{}),Value::variant(entry,1,{huge,none}),Value::variant(entry,1,{huge,count}),
        Value::variant(entry,2,{neg}),Value::variant(entry,1,{neg,Value::variant(nested,1,{neg})})};
    Loaded change(dynamic,"change",optimization), wrapped(dynamic,"wrapped",optimization);
    for (const auto& p:cases) for (int n=0;n<6;++n) {
        std::vector<Value> args{p,big(3),big(n)};
        compare(dynamic,change,args);
        compare(dynamic,wrapped,args);
        ExecutionMetrics metrics; interpret(dynamic,"change",args,{},&metrics);
        compare(dynamic,change,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
        if (metrics.peak_bigint_bytes) compare(dynamic,change,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
        for (unsigned steps=0;steps<12;++steps) compare(dynamic,change,args,ExecutionLimits{steps,1024});
    }
    Loaded dynamic_same(dynamic,"same",optimization);
    for (const auto& a:cases) for (const auto& b:cases) {
        compare(dynamic,dynamic_same,{a,b});
        check(dynamic_same.execute({a,b})==Value::boolean(a!=b),"only active payload participates in equality");
    }
    Loaded dynamic_echo(dynamic,"echo",optimization);
    for (const auto& value:cases) for (unsigned bits:{0u,64u,1024u}) for (std::size_t budget:{0u,8u,64u,1024u})
        compare(dynamic,dynamic_echo,{value},ExecutionLimits{100,4,bits,budget});
    check(dynamic_echo.execute({cases[0]},ExecutionLimits{100,4,0,0})==cases[0],"inactive Int variants consume no payload budget");
    auto bytes=pack_arguments(dynamic_echo.object.entry,{cases[2]});
    std::vector<std::uint8_t> variable_output(native_result_capacity(dynamic_echo.object.entry,1024),0xc1),saved=variable_output;
    std::uint64_t peak=0;
    check(dynamic_echo.invoke_big(bytes.data(),bytes.size(),variable_output.data(),4,100,4,1024,4096,&peak,&err)==SYNTREL_OUTPUT_SIZE
          && variable_output==saved,"dynamic enum capacity preflight");
    check(dynamic_echo.invoke_big(bytes.data(),bytes.size(),variable_output.data(),variable_output.size(),100,4,1024,4096,&peak,&err)==SYNTREL_OK
          && std::equal(bytes.begin(),bytes.end(),variable_output.begin()),"nested tags roundtrip");
    Loaded alternative(dynamic,"alternative",optimization);
    compare(dynamic,alternative,{});
    check(alternative.execute({}).str()=="0","guard is not retried with later alternative capture");

    // Direct MIR checked payload projection cannot touch the inactive Int.
    Instruction project{{1,Type::big_integer()},Op::VariantProject,{0},{},{},site,0,2};
    Function f{"project",{{0,entry}},Type::big_integer(),{{{},{project},ret(1)}},site};
    auto projected=VerifiedModule::verify({{f}});
    Loaded projection(projected,"project",optimization);
    compare(projected,projection,{cases[0]});
    compare(projected,projection,{cases[3]});
    reject("E_VARIANT",[&]{projection.execute({cases[1]});});
    Function literal_fn{"literal",{},entry,{{{},{constant(0,cases[2])},ret(0)}},site};
    auto literals=VerifiedModule::verify({{literal_fn}});
    Loaded literal(literals,"literal",optimization);
    compare(literals,literal,{});
    compare(literals,literal,{},ExecutionLimits{100,4,64,4096});
    Function failure_fn{"fail",{},Type::unit(),{{{},{},{ExitKind::MatchFailure,{},{},site}}},site};
    auto failure=VerifiedModule::verify({{failure_fn}});
    Loaded fails(failure,"fail",optimization);
    compare(failure,fails,{});
}


void result_native(NativeOptimization optimization) {
    auto module=source_program(R"LANG(struct Box[T]:
    value: T
struct Marker[T]:
    pass
enum Problem:
    Zero(detail: Int)
function divide(a: Int, b: Int) -> Result[Int, Problem]:
    if b == 0:
        return Err(Problem.Zero(a))
    return Ok(a // b)
function report(a: Int, b: Int) -> Result[Box[Int], Problem]:
    val quotient = divide(a, b)?
    return Ok(Box(quotient + 1))
function early(a: Int) -> Result[Int, Problem]:
    val q = divide(a, 0)?
    return Ok(q // 0)
function option(a: Int, b: Int) -> Option[Box[Int]]:
    return match report(a, b):
        case Ok(val value):
            Some(value)
        case Err(_):
            None
function echo(p: Result[Box[Int], Problem]) -> Result[Box[Int], Problem]:
    return p
function phantom() -> (Marker[Int], Marker[Bool]):
    return (Marker::[Int](), Marker::[Bool]())
)LANG");
    Loaded report(module,"report",optimization), early(module,"early",optimization),
        option(module,"option",optimization), echo(module,"echo",optimization), phantom(module,"phantom",optimization);
    for (const auto& a:{big(17),big(-17),big("1234567890123456789012345678901234567890")}) {
        for (const auto& b:{big(0),big(1),big(5)}) {
            std::vector<Value> args{a,b};
            compare(module,report,args);
            compare(module,option,args);
            auto result=report.execute(args);
            check(result.bits.getZExtValue()==(b==big(0)?1u:0u),"result success/error tag oracle");
            compare(module,echo,{result});
            ExecutionMetrics metrics; interpret(module,"report",args,{},&metrics);
            compare(module,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
            if (metrics.peak_bigint_bytes)
                compare(module,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
            for (unsigned steps=0;steps<15;++steps) compare(module,report,args,ExecutionLimits{steps,1024});
        }
        compare(module,early,{a});
        check(early.execute({a}).bits.getZExtValue()==1,"error propagation skips zero division");
    }
    compare(module,phantom,{});
    check(!phantom.object.entry.bigint_runtime,"phantom Int type argument does not need heap storage");
    auto types=module.function("phantom").result.elements;
    check(types[0]!=types[1] && types[0].str()=="Marker[Int]" && types[1].str()=="Marker[Bool]","phantom types preserve specialization identity");
}


void generic_function_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Pair[A, B]:
    first: A
    second: B
enum Problem:
    Invalid(detail: Int)
function identity[T](value: T) -> T:
    return value
function flip[A, B](pair: Pair[A, B]) -> Pair[B, A]:
    return Pair(pair.second, pair.first)
function repeat[T](value: T, count: Int) -> T:
    if count == 0:
        return value
    return repeat(identity(value), count - 1)
function verify[T, E](value: Result[T, E]) -> Result[T, E]:
    val payload = value?
    return Ok(identity(payload))
function report(value: Int, flag: Bool, count: Int) -> Result[Pair[Bool, Int], Problem]:
    if flag:
        return verify(Ok(repeat(flip(Pair(value, flag)), count)))
    return verify(Err(Problem.Invalid(value)))
function same[T](first: T, second: T) -> Bool:
    return first == second
function inferred(value: Int, flag: Bool) -> Bool:
    return same((value, None), (value, Some(flag)))
function fixed(value: Int[16]) -> Int[16]:
    return identity(value)
function overflow(x: Int[8]) -> Int[8]:
    return x + (1 as Int[8])
function divzero(x: Int[8]) -> Int[8]:
    return x // (0 as Int[8])
function evaluation_order(value: Int[8]) -> Bool:
    return same((divzero(value), None), (overflow(value), Some(true)))
)LANG");
    Loaded report(m,"report",optimization), inferred(m,"inferred",optimization), fixed(m,"fixed",optimization),
        order(m,"evaluation_order",optimization);
    check(!fixed.object.entry.bigint_runtime,"fixed generic root only contains runtime-free specialization");
    compare(m,fixed,{number(I,42)});
    for (const auto& value:{big(17),big(-17),big("1234567890123456789012345678901234567890")}) {
        for (bool flag:{false,true}) {
            compare(m,inferred,{value,Value::boolean(flag)});
            for (int count:{0,1,3}) {
                std::vector<Value> args{value,Value::boolean(flag),big(count)};
                compare(m,report,args);
                auto result=report.execute(args);
                check(result.bits.getZExtValue()==(flag?0u:1u),"generic Result constructor tag oracle");
                ExecutionMetrics metrics; interpret(m,"report",args,{},&metrics);
                compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
                if (metrics.peak_bigint_bytes)
                    compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
                for (unsigned depth=0;depth<8;++depth)
                    compare(m,report,args,ExecutionLimits{1000000,depth});
            }
        }
    }
    auto maximum=number(I8,127);
    compare(m,order,{maximum});
    reject("E_DIVIDE_ZERO",[&]{order.execute({maximum});});
}


void interface_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Gauge:
    amount: Int
struct Fixed:
    amount: Int[16]
struct Small:
    amount: Int[8]
interface Readable:
    function read(self: Self) -> Int
interface Shiftable extends Readable:
    function shift(self: Self, delta: Int) -> Self
interface FixedReadable:
    function read(self: Self) -> Int[16]
impl Shiftable for Gauge:
    function read(self: Self) -> Int:
        return self.amount
    function shift(self: Self, delta: Int) -> Self:
        return Gauge(self.amount + delta)
extend Gauge:
    function attach[T](self: Self, flag: T) -> (Int, T):
        return (self.amount, flag)
extend Fixed:
    function read(self: Self) -> Int[16]:
        return self.amount
extend Small:
    function add(self: Self, delta: Int[8]) -> Int[8]:
        return self.amount + delta
extend Result[Int, Bool]:
    function unpack(self: Self) -> Int:
        return match self:
            case Ok(val value):
                value
            case Err(_):
                0
function read[T: Readable](x: T) -> Int:
    return x.read()
function fixed_read[T: FixedReadable](x: T) -> Int[16]:
    return x.read()
function report(value: Int, delta: Int, flag: Bool) -> (Int, (Int, Bool)):
    val shifted = Gauge(value).shift(delta = delta)
    return (read(shifted), shifted.attach(flag))
function fixed(value: Int[16]) -> Int[16]:
    return fixed_read(Fixed(value))
function make_result(value: Int, valid: Bool) -> Result[Int, Bool]:
    if valid:
        return Ok(value)
    return Err(false)
function handled(value: Int, valid: Bool) -> Int:
    return make_result(value, valid).unpack()
function failure_order(value: Int[8]) -> Int[8]:
    return Small(value // (0 as Int[8])).add(value + (1 as Int[8]))
)LANG");
    Loaded report(m,"report",optimization), fixed(m,"fixed",optimization),
        handled(m,"handled",optimization), order(m,"failure_order",optimization);
    check(!fixed.object.entry.bigint_runtime,"fixed structural interface root avoids BigInt runtime");
    compare(m,fixed,{number(I,42)});
    for (const auto& value:{big(17),big(-17),big("1234567890123456789012345678901234567890")}) {
        for (bool flag:{false,true}) {
            std::vector<Value> args{value,big(5),Value::boolean(flag)};
            compare(m,report,args);
            auto result=report.execute(args);
            check(result.elements[1].elements[1]==Value::boolean(flag),"generic bound method flag");
            ExecutionMetrics metrics; interpret(m,"report",args,{},&metrics);
            compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
            if (metrics.peak_bigint_bytes)
                compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
            for (unsigned steps=0;steps<12;++steps)
                compare(m,report,args,ExecutionLimits{steps,1024});
            compare(m,handled,{value,Value::boolean(flag)});
            check(handled.execute({value,Value::boolean(flag)})==(flag?value:big(0)),"Result receiver consumed by method");
        }
    }
    auto maximum=number(I8,127);
    compare(m,order,{maximum});
    reject("E_DIVIDE_ZERO",[&]{order.execute({maximum});});
}


void parameterized_interface_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Box[T]:
    value: T
interface Read[T]:
    function read(self: Self) -> T
interface Factory[T] extends Read[T]:
    function create(value: T) -> Self
impl[T] Factory[T] for Box[T]:
    function create(value: T) -> Self:
        return Box(value)
    function read(self: Self) -> T:
        return self.value
extend[T] Box[T]:
    function pair[U](first: T, second: U) -> (T, U):
        return (first, second)
interface Deep:
    function deep_read(self: Self) -> Int
extend[T: Read[Int]] Box[T]:
    function deep_read(self: Self) -> Int:
        return self.value.read()
function pull[X: Read[T], T](item: X) -> T:
    return item.read()
function deep[X: Deep](item: X) -> Int:
    return item.deep_read()
function report(value: Int, flag: Bool) -> (Int, Bool, (Int, Bool), Int):
    val a = pull(Box::[Int].create(value))
    val b = pull(Box(flag))
    val pair = Box::[Int].pair::[Bool](a, b)
    return (a, b, pair, deep(Box(Box(value))))
function fixed(value: Int[16]) -> Int[16]:
    val n = pull(Box::[Int[16]].create(value))
    return n
)LANG");
    Loaded report(m,"report",optimization), fixed(m,"fixed",optimization);
    check(!fixed.object.entry.bigint_runtime,"generic interface fixed specialization excludes BigInt runtime");
    compare(m,fixed,{number(I,42)});
    for (auto value:{big(17),big(-17),big("1234567890123456789012345678901234567890")}) {
        for (bool flag:{false,true}) {
            std::vector<Value> args{value,Value::boolean(flag)};
            compare(m,report,args);
            auto result=report.execute(args);
            check(result.elements[0]==value && result.elements[1]==Value::boolean(flag) &&
                  result.elements[3]==value,"generic owner/interface result oracle");
            ExecutionMetrics metrics; interpret(m,"report",args,{},&metrics);
            compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes});
            if (metrics.peak_bigint_bytes)
                compare(m,report,args,ExecutionLimits{1000000,1024,65536,metrics.peak_bigint_bytes-1});
            for (unsigned depth=0;depth<8;++depth)
                compare(m,report,args,ExecutionLimits{1000000,depth});
        }
    }
}

void contract_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function fixed(x: Int[16]) -> Int[16]:
    requires x >= (0 as Int[16])
    ensures result >= x
    assert x != (13 as Int[16]), "unlucky\nvalue"
    return x + (1 as Int[16])
function broken(x: Int) -> Int:
    ensures result > x
    return x
function guarded(x: Int) -> Int:
    requires x > 0
    return x // 0
function maybe(flag: Bool) -> Result[Int, Bool]:
    if flag:
        return Ok(1)
    return Err(false)
function is_ok(value: Result[Int, Bool]) -> Bool:
    return match value:
        case Ok(_):
            true
        case Err(_):
            false
function propagated(flag: Bool) -> Result[Int, Bool]:
    ensures is_ok(result)
    val value = maybe(flag)?
    return Ok(value)
function selected(flag: Bool) -> Int:
    ensures result > 0
    return match flag:
        case true:
            1
        case false:
            0
function omitted(flag: Bool):
    ensures flag
    pass
function checked_assert(flag: Bool) -> Result[Unit, Bool]:
    assert maybe(flag)? == 1
    return Ok(())
function large_literal():
    assert 123456789012345678901234567890 > 0
)LANG");
    Loaded fixed(m,"fixed",optimization), broken(m,"broken",optimization), guarded(m,"guarded",optimization),
        propagated(m,"propagated",optimization), selected(m,"selected",optimization), omitted(m,"omitted",optimization),
        asserted(m,"checked_assert",optimization), large(m,"large_literal",optimization);
    check(!fixed.object.entry.bigint_runtime,"fixed contracts need no BigInt runtime");
    for (int x:{-1,0,12,13,42,32767}) compare(m,fixed,{number(I,x)});
    auto packed=pack_arguments(fixed.object.entry,{number(I,-1)});
    std::vector<std::uint8_t> out(2,0xa5),saved=out;
    std::uint32_t site_id=0;
    check(fixed.invoke(packed.data(),packed.size(),out.data(),out.size(),1000,20,&site_id)==SYNTREL_PRECONDITION &&
          site_id && out==saved,"precondition failure leaves output unchanged");
    packed=pack_arguments(fixed.object.entry,{number(I,13)});
    check(fixed.invoke(packed.data(),packed.size(),out.data(),out.size(),1000,20,&site_id)==SYNTREL_ASSERTION &&
          site_id && out==saved,"assertion failure leaves output unchanged");
    check(fixed.object.entry.sites.at(site_id-1).diagnostic=="unlucky\nvalue","assertion source-site message retained");
    for (auto x:{big(0),big(17),big("1234567890123456789012345678901234567890")}) {
        compare(m,broken,{x});
        compare(m,guarded,{x});
        for (unsigned steps=0;steps<10;++steps) {
            compare(m,broken,{x},ExecutionLimits{steps,1024});
            compare(m,guarded,{x},ExecutionLimits{steps,1024});
        }
    }
    reject("E_PRECONDITION",[&]{guarded.execute({big(0)});});
    reject("E_DIVIDE_ZERO",[&]{guarded.execute({big(1)});});
    for (bool flag:{false,true}) {
        auto args=std::vector<Value>{Value::boolean(flag)};
        compare(m,propagated,args);
        compare(m,selected,args);
        compare(m,omitted,args);
        compare(m,asserted,args);
        for (unsigned depth=0;depth<6;++depth) compare(m,propagated,args,ExecutionLimits{1000,depth});
    }
    reject("E_POSTCONDITION",[&]{propagated.execute({Value::boolean(false)});});
    compare(m,large,{});
    compare(m,large,{},ExecutionLimits{1000,20,8,4096});
    reject("E_LIMIT",[&]{large.execute({},ExecutionLimits{1000,20,8,4096});});
}

void refinement_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(type Byte = UInt[8]
distinct type Percent = Byte where value <= 100
distinct type Tag[T] = T
struct Window:
    var low: Int[16]
    high: Int[16]
    invariant low <= high
struct Span:
    var low: Int
    high: Int
    invariant low <= high and low >= -18446744073709551616 and high < 18446744073709551616
function percent(x: Byte) -> Percent:
    return Percent(x)
function echo(x: Percent) -> Percent:
    return x
function window(low: Int[16], high: Int[16]) -> Window:
    return Window(low, high)
function window_echo(x: Window) -> Window:
    return x
function span(low: Int, high: Int) -> Option[Span]:
    return Some(Span(low, high))
function span_echo(x: Span) -> Span:
    return x
function resize(x: Span, low: Int) -> Span:
    var copy = x
    copy.low = low
    return copy
function tag(x: Int) -> Int:
    val token = Tag((x, true))
    val (value, flag) = token as (Int, Bool)
    return value
)LANG");
    Loaded percent(m,"percent",optimization), echo(m,"echo",optimization),
        window(m,"window",optimization), window_echo(m,"window_echo",optimization),
        span(m,"span",optimization), span_echo(m,"span_echo",optimization),
        resize(m,"resize",optimization), tag(m,"tag",optimization);
    check(!percent.object.entry.bigint_runtime && !window.object.entry.bigint_runtime,"fixed refinements need no BigInt runtime");
    for (int x:{0,99,100,101,255}) compare(m,percent,{number(U8,x)});
    for (int x:{-32768,-1,0,1,32767}) for (int y:{-32768,0,32767})
        compare(m,window,{number(I,x),number(I,y)});
    std::vector<std::uint8_t> packed{101}, out(1,0xa5), saved=out;
    std::uint32_t site_id{};
    check(echo.invoke(packed.data(),packed.size(),out.data(),out.size(),100,10,&site_id)==SYNTREL_BAD_ARGUMENT &&
        out==saved,"raw constrained input rejected");
    check(percent.invoke(packed.data(),packed.size(),out.data(),out.size(),100,10,&site_id)==SYNTREL_CONSTRAINT &&
        site_id && out==saved,"constraint failure leaves output unchanged");
    packed={2,0,1,0};out.assign(4,0xa5);saved=out;
    check(window_echo.invoke(packed.data(),packed.size(),out.data(),out.size(),100,10,&site_id)==SYNTREL_BAD_ARGUMENT &&
        out==saved,"raw invalid struct rejected");
    check(window.invoke(packed.data(),packed.size(),out.data(),out.size(),100,10,&site_id)==SYNTREL_INVARIANT &&
        site_id && out==saved,"invariant failure leaves output unchanged");
    std::vector<Value> values;
    for (auto x:{"-18446744073709551617","-18446744073709551616","-18446744073709551615","-1","0","1",
            "18446744073709551615","18446744073709551616","18446744073709551617"}) values.push_back(big(x));
    for (const auto& x:values) {
        compare(m,tag,{x});
        for (const auto& y:values) compare(m,span,{x,y});
        for (unsigned bytes:{8,16,24,32,64,128}) compare(m,span,{x,values[6]},ExecutionLimits{100,10,128,bytes});
    }
    auto valid=interpret(m,"span",{big(-1),big(1)}).elements[0];
    compare(m,span_echo,{valid});
    for (const auto& x:values) compare(m,resize,{valid,x});
    packed=pack_arguments(span_echo.object.entry,{valid});
    // canonical -1 is width 1 and bit pattern 1; set the high field
    // to 0 then forge low=1 using canonical signed width 2.
    packed={2,0,0,0,1, 1,0,0,0,0};
    out.assign(64,0xa5);saved=out;
    std::uint64_t peak{};
    check(span_echo.invoke_big(packed.data(),packed.size(),out.data(),out.size(),100,10,128,1024,&peak,&site_id)==SYNTREL_BAD_ARGUMENT &&
        out==saved,"raw invalid arbitrary Int invariant rejected");
    packed=pack_arguments(span.object.entry,{values[0],values[6]});
    check(span.invoke_big(packed.data(),packed.size(),out.data(),out.size(),100,10,128,1024,&peak,&site_id)==SYNTREL_INVARIANT &&
        site_id && out==saved,"arbitrary Int invariant failure leaves output unchanged");
}

void checked_conversion_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(distinct type Percent = UInt[8] where value <= 100
distinct type Positive = Int where value > 0
distinct type Below = Int where value < 18446744073709551616
distinct type Between = Int where -18446744073709551616 <= value and value < 18446744073709551616
function percent(x: Int) -> Result[Percent, ConversionError]:
    return x.try_as::[Percent]()
function narrow(x: Int) -> Result[(Int[1], Bool), ConversionError]:
    val v = x.try_as::[Int[1]]()?
    return Ok((v, true))
function wide(x: Int) -> Result[Int[257], ConversionError]:
    return x.try_as::[Int[257]]()
function unsigned(x: Int) -> Result[UInt[65], ConversionError]:
    return x.try_as::[UInt[65]]()
function signed(x: UInt[8]) -> Result[Int[8], ConversionError]:
    return x.try_as::[Int[8]]()
function tiny(x: Int[8]) -> Result[UInt[3], ConversionError]:
    return x.try_as::[UInt[3]]()
function wrapping(x: Int[16]) -> Result[Wrapping[UInt[8]], ConversionError]:
    return x.try_as::[Wrapping[UInt[8]]]()
function positive(x: Int) -> Result[Positive, ConversionError]:
    return x.try_as::[Positive]()
function below(x: UInt[128]) -> Result[Below, ConversionError]:
    return x.try_as::[Below]()
function between(x: Int) -> Between:
    return Between(x)
function echo(x: Between) -> Between:
    return x
function narrow_to_big(x: Int[16]) -> Result[Int, ConversionError]:
    return x.try_as::[Int]()
function computed(x: Int) -> Result[Percent, ConversionError]:
    return (x + 1).try_as::[Percent]()
)LANG");
    Loaded percent(m,"percent",optimization),narrow(m,"narrow",optimization),wide(m,"wide",optimization),
        unsigned_result(m,"unsigned",optimization),signed_result(m,"signed",optimization),tiny(m,"tiny",optimization),
        wrapping(m,"wrapping",optimization),positive(m,"positive",optimization),below(m,"below",optimization),
        between(m,"between",optimization),echo(m,"echo",optimization),narrow_to_big(m,"narrow_to_big",optimization),
        computed(m,"computed",optimization);
    check(!signed_result.object.entry.bigint_runtime && !tiny.object.entry.bigint_runtime,"fixed conversion requires no BigInt runtime");
    for (unsigned i=0;i<256;++i) {
        auto u=number(U8,i);
        compare(m,signed_result,{u});compare(m,tiny,{number(I8,i)});
        auto r=signed_result.execute({u});
        check(r.bits==llvm::APInt(32,i<128?0:1),"unsigned-to-signed exact fit oracle");
    }
    for (int i:{-32768,-1,0,1,255,256,32767}) {
        compare(m,wrapping,{number(I,i)});
        for (unsigned bits:{0,1,8,16,32}) compare(m,narrow_to_big,{number(I,i)},ExecutionLimits{100,10,bits,64});
    }
    std::vector<Value> v;
    for (auto s:{"-36893488147419103233","-18446744073709551617","-18446744073709551616","-18446744073709551615",
            "-257","-256","-2","-1","0","1","100","101","255","256","18446744073709551615","18446744073709551616",
            "36893488147419103231","36893488147419103232"}) v.push_back(big(s));
    v.push_back(Value::big_integer(llvm::APInt::getSignedMinValue(257)));
    v.push_back(Value::big_integer(llvm::APInt::getSignedMaxValue(257)));
    v.push_back(Value::big_integer(llvm::APInt::getOneBitSet(258,256)));
    v.push_back(Value::big_integer(-llvm::APInt::getOneBitSet(258,256)-1));
    for (const auto& x:v) {
        for (auto* fn:{&percent,&narrow,&wide,&unsigned_result,&positive,&between,&computed}) compare(m,*fn,{x});
        for (unsigned bytes:{0,8,16,24,32,64,128}) compare(m,positive,{x},ExecutionLimits{100,10,300,bytes});
    }
    auto u128=Type::natural(128);
    for (auto bits:{llvm::APInt(128,0),llvm::APInt::getLowBitsSet(128,64),llvm::APInt::getOneBitSet(128,64),llvm::APInt::getAllOnes(128)}) {
        auto x=Value::integer(u128,bits);
        for (unsigned budget:{0,1,8,64,65,128,256}) compare(m,below,{x},ExecutionLimits{100,10,budget,32});
        for (unsigned bytes:{0,8,16,32}) compare(m,below,{x},ExecutionLimits{100,10,256,bytes});
    }
    // Rejected range is a normal Err even with no arbitrary Int output budget.
    auto rejected=below.execute({Value::integer(u128,llvm::APInt::getOneBitSet(128,64))},ExecutionLimits{100,10,0,0});
    check(rejected.str()=="Result[Below, ConversionError].Err(error = ConversionError.ConstraintViolation)","no allocation on failed range");
    auto accepted=interpret(m,"between",{big("-18446744073709551616")});
    compare(m,echo,{accepted});
    // raw ABI encode an unconstrained Int with the same representation;
    // the typed entry must reject it as a forged Between.
    auto invalid=pack_arguments(percent.object.entry,{big("18446744073709551616")});
    std::vector<std::uint8_t> output(64,0xa5),before=output;
    std::uint32_t site_id{};std::uint64_t peak{};
    check(echo.invoke_big(invalid.data(),invalid.size(),output.data(),output.size(),100,10,300,4096,&peak,&site_id)==SYNTREL_BAD_ARGUMENT &&
        output==before,"invalid arbitrary Int range at ABI entry");
}

void checked_construction_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Window[T]:
    low: Int
    high: Int
    item: T
    invariant low <= high and low >= -18446744073709551616
struct Fixed:
    low: Int[16]
    high: Int[16]
    invariant low <= high
struct Empty:
    pass
distinct type Pos = Int where value > 0
distinct type Byte = UInt[8] where value <= 100
struct Box[T]:
    value: T
function create(x: Int, y: Int, z: Int) -> Result[Window[Int], ConstructionError]:
    return Window.try_create(high = y, low = x, item = z)
function fixed(x: Int[16], y: Int[16]) -> Result[Fixed, ConstructionError]:
    return Fixed.try_create(x, y)
function positive(x: Int) -> Result[Pos, ConstructionError]:
    return Pos.try_create(value = x)
function byte(x: UInt[8]) -> Result[Byte, ConstructionError]:
    return Byte.try_create(x)
function empty() -> Result[Empty, ConstructionError]:
    return Empty.try_create()
function nested(x: Result[Int, Bool]) -> Result[Box[Result[Int, Bool]], ConstructionError]:
    return Box.try_create(x)
function propagate(x: Int, y: Int) -> Result[Int, ConstructionError]:
    val w = Window::[Bool].try_create(x, y, true)?
    return Ok(w.high - w.low)
function danger() -> Int:
    return 1 // 0
function assertion() -> Int:
    assert false
    return 0
function order() -> Result[Window[Bool], ConstructionError]:
    return Window.try_create(high = danger(), low = assertion(), item = true)
)LANG");
    Loaded create(m,"create",optimization),fixed(m,"fixed",optimization),positive(m,"positive",optimization),
        byte(m,"byte",optimization),empty(m,"empty",optimization),nested(m,"nested",optimization),
        propagate(m,"propagate",optimization),order(m,"order",optimization);
    check(!fixed.object.entry.bigint_runtime && !byte.object.entry.bigint_runtime && !empty.object.entry.bigint_runtime,
        "fixed checked construction requires no BigInt runtime");
    for (int a:{-32768,-1,0,1,32767}) for (int b:{-32768,0,32767})
        compare(m,fixed,{number(I,a),number(I,b)});
    for (unsigned i:{0,99,100,101,255}) compare(m,byte,{number(U8,i)});
    compare(m,empty,{});
    compare(m,order,{});
    std::vector<Value> v{big("-18446744073709551617"),big("-18446744073709551616"),big(-1),big(0),big(1),big("18446744073709551616")};
    for (auto x:v) {
        compare(m,positive,{x});
        for (auto y:v) {
            auto args=std::vector<Value>{x,y,big("123456789012345678901")};
            compare(m,create,args);
            compare(m,propagate,{x,y});
            for (unsigned bytes:{0,24,32,48,64,96}) compare(m,create,args,ExecutionLimits{1000,20,128,bytes});
        }
    }
    const auto& input_type=m.function("nested").parameters[0].type;
    compare(m,nested,{Value::variant(input_type,0,{big(42)})});
    compare(m,nested,{Value::variant(input_type,1,{Value::boolean(false)})});
    // Err is a regular output with no peak cost for the rejected product.
    auto args=std::vector<Value>{big(2),big(1),big(42)};
    auto packed=pack_arguments(create.object.entry,args);
    std::vector<std::uint8_t> out(64,0xa5),saved=out;
    std::uint32_t site_id=99;std::uint64_t peak{};
    check(create.invoke_big(packed.data(),packed.size(),out.data(),out.size(),1000,20,128,24,&peak,&site_id)==SYNTREL_OK &&
        !site_id && peak==24,"failed product uses only its input handles");
    check(std::equal(out.begin(),out.begin()+8,std::vector<std::uint8_t>{1,0,0,0,1,0,0,0}.begin()) &&
        std::equal(out.begin()+8,out.end(),saved.begin()+8),"Err ABI has no inactive successful payload");
    args={big(1),big(2),big(42)};
    packed=pack_arguments(create.object.entry,args);
    out=saved;
    check(create.invoke_big(packed.data(),packed.size(),out.data(),out.size(),1000,20,128,24,&peak,&site_id)==SYNTREL_BIGINT_MEMORY &&
        site_id && out==saved,"resource failure on successful construction stays critical");
}

void text_bytes_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Packet:
    label: Text
    data: Bytes
    count: Int
struct Checked:
    text: Text
    low: Int
    high: Int
    invariant low <= high
struct NonEmptyLabel:
    value: Text
    invariant not value.is_empty() and value.scalar_length() <= 1
function accept_label(label: NonEmptyLabel) -> Text:
    return label.value
function greet(name: Text) -> Text:
    return "Привет, " + name + " 🌍"
function byte_first(data: Bytes) -> UInt[8]:
    return data[0]
function byte_far(data: Bytes) -> Option[UInt[8]]:
    return data.get(18446744073709551616)
function scalar_second(data: Text) -> Char:
    return data[1]
function scalar_far(data: Text) -> Option[Char]:
    return data.get(18446744073709551616)
function scalar_negative(data: Text) -> Option[Char]:
    return data.get(-18446744073709551616)
function byte_at(data: Bytes, i: Int) -> UInt[8]:
    return data[i]
function byte_option(data: Bytes, i: Int) -> Option[UInt[8]]:
    return data.get(i)
function inspect(value: Text) -> (UInt[64], UInt[64], Bytes):
    return (value.byte_length(), value.scalar_length(), value.encode_utf8())
function decode(value: Bytes) -> Result[Text, EncodingError]:
    return value.decode_utf8()
function order(a: Bytes, b: Bytes) -> (Bool, Bool, Bool, Bool, Bool, Bool):
    return (a == b, a != b, a < b, a <= b, a > b, a >= b)
function literals() -> (Text, Bytes, Text):
    return ("\xE9\u{1f600}\0", b"\x00\xff", r"\n")
function repeated(value: Text, count: UInt[8]) -> Text:
    var result = ""
    var left = count
    while left > (0 as UInt[8]):
        result += value
        left -= 1 as UInt[8]
    return result
function make(label: Text, data: Bytes, count: Int) -> Packet:
    return Packet(label, data, count)
function relay(value: Packet) -> Packet:
    return make(value.label, value.data, value.count)
function mixed(value: Text, count: Int) -> Packet:
    val label = greet(value)
    return relay(make(label, value.encode_utf8(), count + 1))
function echo(value: Packet) -> Packet:
    return value
function checked(value: Text, a: Int, b: Int) -> Result[Checked, ConstructionError]:
    return Checked.try_create(value, a, b)
function select(value: Bytes) -> Result[Text, EncodingError]:
    val text = value.decode_utf8()?
    return Ok(text + "!")
function classify(value: Text) -> UInt[8]:
    return match value:
        case "é":
            1 as UInt[8]
        case "e\u{301}":
            2 as UInt[8]
        case _:
            0 as UInt[8]
)LANG");
    Loaded byte_at(m,"byte_at",optimization),byte_option(m,"byte_option",optimization);
    for (auto name:{"byte_at","byte_option"}) {
        auto ir=emit_llvm_ir(m,name,NativeOptions{{},optimization}).text;
        check(ir.find("syntrel_blob_context_create_v2")!=std::string::npos &&
              ir.find("syntrel_blob_index")==std::string::npos &&
              ir.find("syntrel_blob_data")==std::string::npos &&
              ir.find("syntrel_blob_byte_length")==std::string::npos,"direct checked byte access");
    }
    Loaded accept_label(m,"accept_label",optimization),greet(m,"greet",optimization),inspect(m,"inspect",optimization),decode(m,"decode",optimization),
        order(m,"order",optimization),literals(m,"literals",optimization),repeated(m,"repeated",optimization),
        mixed(m,"mixed",optimization),echo(m,"echo",optimization),checked(m,"checked",optimization),
        select(m,"select",optimization),classify(m,"classify",optimization),make(m,"make",optimization);
    check(greet.object.entry.blob_runtime && !greet.object.entry.bigint_runtime &&
        inspect.object.entry.blob_runtime && !inspect.object.entry.bigint_runtime &&
        repeated.object.entry.blob_runtime && !repeated.object.entry.bigint_runtime,"text-only code requires no Int runtime");
    check(mixed.object.entry.bigint_runtime && mixed.object.entry.blob_runtime,"mixed values require both optional runtimes");
    auto text=[](std::string s){return Value::blob(Type::text(),std::move(s));};
    auto bytes=[](std::string s){return Value::blob(Type::bytes(),std::move(s));};
    std::vector<Value> strings{text(""),text("Привет"),text("é"),text("e\xcc\x81"),text("😀"),text(std::string("a\0b",3))};
    std::vector<Value> binary{bytes(""),bytes("a"),bytes("é"),bytes("😀"),bytes(std::string("a\0b",3)),
        bytes("\xff"),bytes("\xc0\xaf"),bytes("\xed\xa0\x80"),bytes("\xf4\x90\x80\x80"),bytes("\xe2\x82"),bytes("\x7f")};
    ExecutionLimits limits{1000,40,300,512,256,512};
    for (auto name:{"byte_first","byte_far","scalar_second","scalar_far"}) {
        Loaded direct(m,name,optimization);
        const auto ir=emit_llvm_ir(m,name,NativeOptions{{},optimization}).text;
        check(ir.find("syntrel_big_from_bits")==std::string::npos &&
              ir.find("syntrel_big_count")==std::string::npos &&
              ir.find("syntrel_big_context_bits")!=std::string::npos,"literal index without materialization");
        const auto& inputs=std::string_view(name).starts_with("byte")?binary:strings;
        auto cap=limits;
        cap.bigint_live_bytes=0;
        for (const auto& input:inputs) compare(m,direct,{input},cap);
        cap.bigint_bits=1;
        compare(m,direct,{inputs.back()},cap);
    }
    // Unary minus evaluates its positive operand first, requiring 66 bits here.
    Loaded negative_index(m,"scalar_negative",optimization);
    compare(m,negative_index,{strings.back()},limits);
    auto narrow_index=limits;
    narrow_index.bigint_bits=65;
    compare(m,negative_index,{strings.back()},narrow_index);
    compare(m,literals,{},limits);
    for (const auto& x:strings) {
        for (auto* fn:{&greet,&inspect,&classify}) compare(m,*fn,{x},limits);
        compare(m,mixed,{x,big("18446744073709551616")},limits);
        compare(m,checked,{x,big(1),big(2)},limits);
        compare(m,checked,{x,big(2),big(1)},limits);
        for (unsigned cap:{0,1,4,8,16,32,64,128}) {
            auto constrained=limits;constrained.blob_live_bytes=cap;
            compare(m,greet,{x},constrained);compare(m,inspect,{x},constrained);
            compare(m,mixed,{x,big(1)},constrained);
        }
        for (unsigned n:{0,1,2,7}) for (unsigned cap:{8,16,32,128}) {
            auto constrained=limits;constrained.blob_live_bytes=cap;
            compare(m,repeated,{x,number(U8,n)},constrained);
        }
        for (unsigned steps:{0,1,2,5,10,20}) {
            auto constrained=limits;constrained.steps=steps;
            compare(m,repeated,{x,number(U8,7)},constrained);
        }
    }
    for (const auto& x:binary) {
        for (auto i:{big("-18446744073709551616"),big(-1),big(0),big(1),big(3),big("18446744073709551616")}) {
            compare(m,byte_at,{x,i},limits);
            compare(m,byte_option,{x,i},limits);
        }
        compare(m,decode,{x},limits);compare(m,select,{x},limits);
        for (const auto& y:binary) compare(m,order,{x,y},limits);
        for (unsigned cap:{0,1,2,4,8,16}) {
            auto constrained=limits;constrained.blob_live_bytes=cap;
            compare(m,decode,{x},constrained);
        }
    }
    for (unsigned bytes_limit:{0,1,2,5,8,16,32}) {
        auto constrained=limits;constrained.blob_bytes=bytes_limit;
        compare(m,greet,{text("a")},constrained);
        compare(m,decode,{bytes("é")},constrained);
        compare(m,literals,{},constrained);
    }
    const auto& packet=m.function("echo").parameters[0].type;
    auto input=Value::product(packet,{text("é"),bytes(std::string("\x00\xff",2)),big(42)});
    compare(m,echo,{input},limits);
    // Simultaneous mixed-resource copy: both components have independent
    // budgets; BigInt failures take precedence over blob copy failures.
    for (unsigned big_live:{0,8,16,24,64}) for (unsigned blob_live:{0,1,2,4,8,16}) {
        auto constrained=limits;constrained.bigint_live_bytes=big_live;constrained.blob_live_bytes=blob_live;
        compare(m,make,{text("é"),bytes("ab"),big(1)},constrained);
    }
    // Raw wire encoding must reject invalid UTF-8, lengths and trailing
    // bytes before writing output; invalid Bytes decoding is normal Err.
    std::vector<std::uint8_t> invalid{1,0,0,0,0,0,0,0,0xff};
    std::vector<std::uint8_t> out(64,0xa5),saved=out;
    std::uint64_t big_peak=0,blob_peak=0;std::uint32_t site_id=99;
    auto invoke=[&](const Loaded& fn,const auto& packed) {
        return fn.invoke_values(packed.data(),packed.size(),out.data(),out.size(),100,20,128,512,128,512,
                                &big_peak,&blob_peak,&site_id);
    };
    std::vector<std::uint8_t> empty_label(8,0);
    check(invoke(accept_label,empty_label)==SYNTREL_BAD_ARGUMENT && out==saved,"empty Text violates raw input invariant");
    check(invoke(accept_label,invalid)==SYNTREL_BAD_ARGUMENT && out==saved,"invalid UTF-8 rejected before emptiness check");
    const std::vector<std::uint8_t> two_ascii{2,0,0,0,0,0,0,0,'a','b'};
    const std::vector<std::uint8_t> one_scalar{2,0,0,0,0,0,0,0,0xc3,0xa9};
    check(invoke(accept_label,two_ascii)==SYNTREL_BAD_ARGUMENT && out==saved,"two scalars violate the raw input bound");
    check(invoke(accept_label,one_scalar)==SYNTREL_OK && out[0]==2,"one scalar in two UTF-8 bytes");
    out=saved;
    auto nul_label=invalid;
    nul_label.back()=0;
    check(invoke(accept_label,nul_label)==SYNTREL_OK && out[0]==1 && out[8]==0,"single NUL is nonempty Text");
    out=saved;
    check(invoke(greet,invalid)==SYNTREL_BAD_ARGUMENT && out==saved,"raw invalid Text rejected");
    check(invoke(decode,invalid)==SYNTREL_OK && !site_id && out[0]==1,"same bytes are data, decode Err");
    out=saved;invalid[0]=2;
    check(invoke(decode,invalid)==SYNTREL_BAD_ARGUMENT && out==saved,"raw truncated Bytes rejected");
    invalid[0]=0;
    check(invoke(decode,invalid)==SYNTREL_BAD_ARGUMENT && out==saved,"raw trailing Bytes rejected");
    auto packed=pack_arguments(greet.object.entry,{text("a")});
    auto required=interpret(m,"greet",{text("a")}).data.size()+8;
    check(greet.invoke_values(packed.data(),packed.size(),out.data(),required-1,100,20,128,512,128,512,
        &big_peak,&blob_peak,&site_id)==SYNTREL_OUTPUT_SIZE && out==saved,"dynamic output preflight atomic");
}

void characters_sequences_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function code(c: Char) -> UInt[32]:
    return c.code_point()
function order(a: Char, b: Char) -> (Bool, Bool, Bool):
    return (a < b, a == b, a >= b)
function encode(c: Char) -> Text:
    return c.to_text()
function scalar(n: Int) -> Result[Char, ConversionError]:
    return n.try_as::[Char]()
function scalar_fixed(n: UInt[128]) -> Result[Char, ConversionError]:
    return n.try_as::[Char]()
function scalar_signed(n: Int[32]) -> Result[Char, ConversionError]:
    return n.try_as::[Char]()
function index(text: Text, i: Int) -> Char:
    return text[i]
function get(text: Text, i: UInt[128]) -> Option[Char]:
    return text.get(i)
function byte_at(data: Bytes, i: Int[16]) -> UInt[8]:
    return data[i]
function slice(text: Text, a: Int, b: Int, step: Int) -> Text:
    return text[a:b:step]
function safe(text: Text, a: Int, b: Int, step: Int) -> Result[Text, SequenceError]:
    return text.try_slice(a, b, step)
function reverse(text: Text, step: Int[16]) -> Text:
    return text[::step]
function pack_number(n: Int[17]) -> Bytes:
    return n.to_be_bytes()
function field(data: Bytes, offset: UInt[64]) -> Option[Int[17]]:
    return data.read_be_at::[Int[17]](offset)
function change_order(data: Bytes) -> Bytes:
    match data.read_be_at::[Float[32]](1):
        case Some(value):
            return value.to_le_bytes()
        case None:
            return b""
function unpack_number(data: Bytes) -> Option[Int[17]]:
    return data.read_be::[Int[17]]()
function byte_array(data: Bytes) -> Option[Array[UInt[8], 3]]:
    return data.to_array(3)
function from_array(data: Array[UInt[8], 3]) -> Bytes:
    return data.to_bytes()
function byte_reverse(data: Bytes) -> Bytes:
    return data[::(-1 as Int[8])]
function defaults(text: Text) -> (Text, Text, Text, Text):
    return (text[:], text[(1 as UInt[8]):], text[:(2 as UInt[8])], text[::(2 as UInt[8])])
)LANG");
    Loaded code(m,"code",optimization),order(m,"order",optimization),encode(m,"encode",optimization),
        scalar(m,"scalar",optimization),fixed(m,"scalar_fixed",optimization),signed_scalar(m,"scalar_signed",optimization),
        index(m,"index",optimization),get(m,"get",optimization),byte_at(m,"byte_at",optimization),
        slice(m,"slice",optimization),safe(m,"safe",optimization),reverse(m,"reverse",optimization),
        change_order(m,"change_order",optimization),
        field(m,"field",optimization),
        pack_number(m,"pack_number",optimization),unpack_number(m,"unpack_number",optimization),
        byte_array(m,"byte_array",optimization),from_array(m,"from_array",optimization),
        byte_reverse(m,"byte_reverse",optimization),defaults(m,"defaults",optimization);
    check(!byte_array.object.entry.list_runtime && !from_array.object.entry.list_runtime,"byte arrays need no list runtime");
    auto field_data=Value::blob(Type::bytes(),"!\xff\x80\xff?");
    for (std::uint64_t offset:std::array<std::uint64_t,6>{0,1,2,3,UINT64_MAX-1,UINT64_MAX})
        compare(m,field,{field_data,number(Type::natural(64),offset)},ExecutionLimits{1000,40,300,512,5,5});
    for (auto bytes:{std::string("!\x7f\x80\x01\x02"),std::string("!\x80\0\0\0",5),std::string("!")})
        for (auto cap:{5u,8u,9u,10u})
            compare(m,change_order,{Value::blob(Type::bytes(),bytes)},ExecutionLimits{1000,40,300,512,5,cap});
    auto octet=Type::natural(8);
    auto packet=Value::array(Type::array(octet,3),{number(octet,0),number(octet,128),number(octet,255)});
    for (unsigned cap:{0,1,2,3,4}) {
        ExecutionLimits constrained{1000,40,300,512,256,512};
        constrained.blob_bytes=cap;
        compare(m,from_array,{packet},constrained);
        compare(m,pack_number,{number(Type::integer(17),0x10001)},constrained);
        constrained.blob_bytes=256;
        constrained.blob_live_bytes=cap;
        compare(m,from_array,{packet},constrained);
        compare(m,pack_number,{number(Type::integer(17),0x10001)},constrained);
    }
    for (auto bytes:{"","abc","\xff\x80\xff","\x01\x80\xff","abcd"})
        compare(m,unpack_number,{Value::blob(Type::bytes(),bytes)},ExecutionLimits{1000,40,300,512,256,512});
    for (unsigned length:{0,2,3,4})
        compare(m,byte_array,{Value::blob(Type::bytes(),std::string("\0\x80\xff!",length))},ExecutionLimits{1000,40,300,512,256,512});
    check(code.invoke && order.invoke && fixed.invoke && signed_scalar.invoke,"Char and fixed conversions need no runtime");
    check(encode.object.entry.blob_runtime && !encode.object.entry.bigint_runtime &&
        reverse.object.entry.blob_runtime && !reverse.object.entry.bigint_runtime &&
        get.object.entry.blob_runtime && !get.object.entry.bigint_runtime,"fixed index and Char encoding need only blob runtime");
    check(index.object.entry.blob_runtime && index.object.entry.bigint_runtime,"arbitrary index needs both runtimes");
    ExecutionLimits limits{1000,40,300,512,256,512};
    auto u128=Type::natural(128),i32=Type::integer(32);
    for (unsigned c:{0u,0x7fu,0x80u,0x7ffu,0x800u,0xd7ffu,0xe000u,0x1f600u,0x10ffffu}) {
        auto v=Value::character(c);
        compare(m,code,{v},limits);
        compare(m,order,{v,Value::character(0xe9)},limits);
        compare(m,encode,{v},limits);
        for (unsigned cap:{0,1,2,3,4}) {
            auto constrained=limits;constrained.blob_bytes=cap;
            compare(m,encode,{v},constrained);
            constrained=limits;constrained.blob_live_bytes=cap;
            compare(m,encode,{v},constrained);
        }
    }
    for (unsigned n:{0u,0xd7ffu,0xd800u,0xdfffu,0xe000u,0x10ffffu,0x110000u,0xffffffffu}) {
        compare(m,scalar,{big(std::to_string(n))},limits);
        compare(m,fixed,{number(u128,n)},limits);
        compare(m,signed_scalar,{number(i32,n)},limits);
    }
    for (auto n:{"-1","-184467440737095516160","18446744073709551616"}) compare(m,scalar,{big(n)},limits);
    auto huge=Value::integer(u128,llvm::APInt::getOneBitSet(128,100));
    compare(m,fixed,{huge},limits);
    for (auto data:{std::string(""),std::string("aé😀b"),std::string("e\xcc\x81"),std::string("a\0b",3)}) {
        auto text=Value::blob(Type::text(),data);
        compare(m,defaults,{text},limits);
        for (auto i:{"-1","0","1","3","4","18446744073709551616","-18446744073709551616"}) compare(m,index,{text,big(i)},limits);
        for (auto i:{0u,1u,3u,4u}) compare(m,get,{text,number(u128,i)},limits);
        compare(m,get,{text,huge},limits);
        for (int step:{-32768,-2,-1,0,1,2,32767}) compare(m,reverse,{text,number(I,static_cast<uint16_t>(step))},limits);
        for (auto [a,b,step]:std::vector<std::tuple<const char*,const char*,const char*>>{
            {"0","0","1"},{"0","4","1"},{"0","4","2"},{"3","0","-2"},{"0","4","0"},
            {"-1","2","1"},{"0","18446744073709551616","1"},{"0","4","18446744073709551616"},
            {"3","0","-18446744073709551616"},{"4","0","-1"}
        }) {
            std::vector<Value> args{text,big(a),big(b),big(step)};
            compare(m,slice,args,limits);compare(m,safe,args,limits);
            for (unsigned cap:{0,1,4,8,16,32}) {
                auto constrained=limits;constrained.blob_live_bytes=cap;
                compare(m,slice,args,constrained);compare(m,safe,args,constrained);
            }
        }
    }
    auto binary=Value::blob(Type::bytes(),std::string("a\0\xff",3));
    compare(m,byte_reverse,{binary},limits);
    for (unsigned n:{0u,1u,2u,3u,65535u}) compare(m,byte_at,{binary,number(I,n)},limits);
    std::vector<uint8_t> out(4,0xa5),saved=out;
    uint32_t error_site=99;
    for (auto input:std::vector<std::vector<uint8_t>>{{0,0xd8,0},{0,0,0x11},{0,0,0x80}})
        check(code.invoke(input.data(),input.size(),out.data(),out.size(),100,20,&error_site)==SYNTREL_BAD_ARGUMENT &&
            out==saved,"raw Char input rejects surrogate/range/padding");
    const uint8_t valid[]={0,0xf6,1};
    check(code.invoke(valid,sizeof valid,out.data(),out.size(),100,20,&error_site)==SYNTREL_OK &&
        out==std::vector<uint8_t>{0,0xf6,1,0} && !error_site,"raw Char canonical encoding");
}

void arrays_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Sample:
    number: Int
    label: Text
function fixed(a: Array[UInt[7], 3], i: Int[16]) -> (UInt[7], Option[UInt[7]], UInt[64]):
    return (a[i], a.get(i), a.length())
function get(a: Array[UInt[7], 3], i: UInt[128]) -> Option[UInt[7]]:
    return a.get(i)
function make(x: UInt[7], y: UInt[7], z: UInt[7]) -> Array[UInt[7], 3]:
    return Array(x, y, z)
function mixed(a: Array[Sample, 2], i: Int) -> Sample:
    return a[i]
function mixed_get(a: Array[Sample, 2], i: Int[16]) -> Option[Sample]:
    return a.get(i)
function mixed_make(x: Sample, y: Sample) -> Array[Sample, 2]:
    return Array(x, y)
function fill(x: Sample) -> Array[Sample, 2]:
    return array.fill(x, 2)
function mixed_equal(a: Array[Sample, 2], b: Array[Sample, 2]) -> Bool:
    return a == b
function nested(a: Array[Array[Char, 2], 2], i: UInt[8], j: UInt[8]) -> Char:
    return a[i][j]
function empty(a: Array[Text, 0]) -> Array[Text, 0]:
    return a
function empty_get(a: Array[Int, 0], i: UInt[8]) -> Option[Int]:
    return a.get(i)
function empty_index(a: Array[Char, 0], i: UInt[8]) -> Char:
    return a[i]
function empty_nested(a: Array[Array[Unit, 0], 2], i: UInt[8]) -> Array[Unit, 0]:
    return a[i]
function first[T](a: Array[T, 2], i: UInt[8]) -> T:
    return a[i]
function generic(i: UInt[8]) -> Char:
    return first(Array('a', '😀'), i)
function sum(a: Array[UInt[7], 3], loops: UInt[16]) -> UInt[64]:
    var total = 0 as UInt[64]
    var i = 0 as UInt[16]
    while i < loops:
        total += a[i % (3 as UInt[16])] as UInt[64]
        i += 1 as UInt[16]
    return total
function bad_length() -> Array[Text, 0]:
    assert false
    return Array()
function length_preserves_evaluation() -> UInt[64]:
    return bad_length().length()
)LANG");
    Loaded fixed(m,"fixed",optimization),get(m,"get",optimization),make(m,"make",optimization),
        mixed(m,"mixed",optimization),mixed_get(m,"mixed_get",optimization),mixed_make(m,"mixed_make",optimization),
        fill(m,"fill",optimization),equal(m,"mixed_equal",optimization),nested(m,"nested",optimization),empty(m,"empty",optimization),
        empty_get(m,"empty_get",optimization),empty_index(m,"empty_index",optimization),
        empty_nested(m,"empty_nested",optimization),generic(m,"generic",optimization),sum(m,"sum",optimization),
        length(m,"length_preserves_evaluation",optimization);
    check(fixed.invoke && get.invoke && nested.invoke && empty.invoke && empty_index.invoke && empty_nested.invoke && generic.invoke &&
        length.invoke && sum.invoke,"fixed-width Array and empty dynamic element Array need no runtimes");
    check(mixed.object.entry.bigint_runtime && mixed.object.entry.blob_runtime,"mixed array owns both payload kinds");
    auto u7=Type::natural(7),u128=Type::natural(128);
    auto nums=Value::array(Type::array(u7,3),{number(u7,1),number(u7,2),number(u7,127)});
    ExecutionLimits limits{10000,40,128,512,128,512};
    compare(m,make,nums.elements,limits);
    for (int i:{-32768,-1,0,1,2,3,32767})
        compare(m,fixed,{nums,number(I,static_cast<uint16_t>(i))},limits);
    for (unsigned i:{0u,1u,2u,3u}) compare(m,get,{nums,number(u128,i)},limits);
    compare(m,get,{nums,Value::integer(u128,llvm::APInt::getOneBitSet(128,100))},limits);
    for (unsigned n:{0,1,3,90,300}) compare(m,sum,{nums,number(Type::natural(16),n)},limits);
    auto arraytype=m.function("mixed").parameters[0].type;
    auto sample=arraytype.elements[0];
    auto item=[&](auto integer,std::string data) {return Value::product(sample,{big(integer),Value::blob(Type::text(),std::move(data))});};
    auto a=item("18446744073709551616","é"),b=item("-42","a😀");
    auto values=Value::array(arraytype,{a,b});
    auto swapped=Value::array(arraytype,{b,a});
    compare(m,equal,{values,values},limits);compare(m,equal,{values,swapped},limits);
    compare(m,mixed_make,{a,b},limits);
    for (auto i:{"-1","0","1","2","18446744073709551616","-18446744073709551616"}) compare(m,mixed,{values,big(i)},limits);
    for (unsigned big_live:{0,8,16,24,32,64,128}) for (unsigned blob_live:{0,1,6,7,9,12,32}) {
        auto limited=limits;limited.bigint_live_bytes=big_live;limited.blob_live_bytes=blob_live;
        for (unsigned i:{0u,1u,2u,65535u}) compare(m,mixed_get,{values,number(I,i)},limited);
        compare(m,mixed_make,{a,b},limited);compare(m,fill,{a},limited);
    }
    auto char_pair=Type::array(Type::character(),2);
    auto cs=Value::array(char_pair,{Value::character('a'),Value::character(0x1f600)});
    auto matrix=Value::array(Type::array(char_pair,2),{cs,cs});
    for (unsigned i:{0u,1u,2u}) for (unsigned j:{0u,1u,2u}) compare(m,nested,{matrix,number(U8,i),number(U8,j)},limits);
    compare(m,empty,{Value::array(Type::array(Type::text(),0),{})},limits);
    auto no_int=Value::array(Type::array(Type::big_integer(),0),{});
    auto no_char=Value::array(Type::array(Type::character(),0),{});
    auto unit_array=Value::array(Type::array(Type::unit(),0),{});
    auto empty_matrix=Value::array(Type::array(unit_array.type,2),{unit_array,unit_array});
    for (unsigned i:{0u,1u,255u}) {
        compare(m,empty_get,{no_int,number(U8,i)},limits);
        compare(m,empty_index,{no_char,number(U8,i)},limits);
        compare(m,empty_nested,{empty_matrix,number(U8,i)},limits);
        compare(m,generic,{number(U8,i)},limits);
    }
    compare(m,length,{},limits);
    // Packed fixed array encoding has no per-element header, and a malformed
    // element or incorrect buffer size must not write any output.
    uint32_t error_site=99;
    std::vector<uint8_t> out(3,0xa5),saved=out;
    uint8_t good[]={1,2,127};
    check(make.invoke(good,sizeof good,out.data(),out.size(),100,20,&error_site)==SYNTREL_OK &&
        out==std::vector<uint8_t>{1,2,127},"packed array exact element layout");
    out=saved;
    uint8_t bad[]={1,2,128};
    check(make.invoke(bad,sizeof bad,out.data(),out.size(),100,20,&error_site)==SYNTREL_BAD_ARGUMENT &&
        out==saved,"array element padding checked");
    uint8_t bad_array[]={1,128,3,0,0};
    std::vector<uint8_t> fixed_out(32,0xa5),fixed_saved=fixed_out;
    check(fixed.invoke(bad_array,sizeof bad_array,fixed_out.data(),fixed_out.size(),100,20,&error_site)==SYNTREL_BAD_ARGUMENT &&
        fixed_out==fixed_saved,"array argument padding checked");
    uint8_t zero_marker=0,invalid_marker=1,empty_out=0xa5;
    check(empty.invoke(&zero_marker,1,&empty_out,1,100,20,&error_site)==SYNTREL_OK && empty_out==0,"canonical empty array marker");
    empty_out=0xa5;
    check(empty.invoke(&invalid_marker,1,&empty_out,1,100,20,&error_site)==SYNTREL_BAD_ARGUMENT && empty_out==0xa5,"empty array marker checked");
}

void ergonomic_native(NativeOptimization optimization) {
    auto literals=source_program(R"LANG(function fits(value: Int) -> Bool:
    return 200 >= value
function offset(value: Int) -> Int:
    return value - 128
function scale(value: Int) -> Int:
    return 128 * value
function quotient(value: Int) -> Int:
    return value // 128
function residue(value: Int) -> Int:
    return value % 128
function zero_div(value: Int) -> Int:
    return value // 0
function zero_mod(value: Int) -> Int:
    return value % 0
function qr(x: Int, y: Int) -> (Int, Int):
    val q = x // y
    val r = x % y
    return (q, r)
function rq(x: Int, y: Int) -> (Int, Int):
    val r = x % y
    val q = x // y
    return (q, r)
function fixed_pair(x: Int) -> (Int, Int):
    val q = x // 1000
    val r = x % 1000
    return (q, r)
function different(x: Int) -> (Int, Int):
    val q = x // 1000
    val r = x % 1001
    return (q, r)
function changed(x: Int, y: Int) -> (Int, Int):
    val q = x // y
    val r = y % x
    return (q, r)
)LANG");
    auto paired=[&](auto name) {
        return emit_llvm_ir(literals,name).text.find("syntrel_big_division_finish")!=std::string::npos;
    };
    check(paired("qr") && paired("rq") && paired("fixed_pair"),"adjacent Int divmod fusion");
    check(!paired("different") && !paired("changed"),"different operands cannot share division");
    for (auto name:{"qr","rq"}) {
        Loaded compiled(literals,name,optimization);
        compare(literals,compiled,{big("-7"),big("0")});
        for (unsigned steps=1;steps<=5;++steps) {
            ExecutionLimits cap;
            cap.steps=steps;
            compare(literals,compiled,{big("-7"),big("3")},cap);
        }
        for (unsigned live:{24,31,32,48,64}) {
            ExecutionLimits cap;
            cap.bigint_live_bytes=live;
            compare(literals,compiled,{big("-7"),big("3")},cap);
        }
        ExecutionLimits cap;
        cap.bigint_bits=8;
        compare(literals,compiled,{big("-128"),big("-1")},cap);
    }
    for (auto name:{"scale","quotient","residue"}) {
        Loaded compiled(literals,name,optimization);
        ExecutionLimits cap;
        cap.bigint_live_bytes=16;
        check(std::holds_alternative<Value>(capture([&]{return interpret(literals,name,{big("-1")},cap);})),
              "static arithmetic does not allocate the literal");
        compare(literals,compiled,{big("-1")},cap);
        cap.bigint_bits=8;
        check(!std::holds_alternative<Value>(capture([&]{return interpret(literals,name,{big("-1")},cap);})),
              "static arithmetic checks literal width even when result fits");
        compare(literals,compiled,{big("-1")},cap);
    }
    for (auto name:{"zero_div","zero_mod"}) {
        Loaded compiled(literals,name,optimization);
        check(!std::holds_alternative<Value>(capture([&]{return interpret(literals,name,{big("7")});})),
              "static zero divisor fails");
        compare(literals,compiled,{big("7")});
    }
    Loaded offset(literals,"offset",optimization);
    ExecutionLimits room;
    room.bigint_live_bytes=16;
    check(interpret(literals,"offset",{big("127")},room)==big("-1"),"only operand and result occupy live payload");
    compare(literals,offset,{big("127")},room);
    room.bigint_live_bytes=15;
    compare(literals,offset,{big("127")},room);
    room.bigint_live_bytes=16;
    room.bigint_bits=8;
    check(!std::holds_alternative<Value>(capture([&]{return interpret(literals,"offset",{big("127")},room);})),
          "subtraction checks original positive literal width before negating");
    compare(literals,offset,{big("127")},room);
    room.bigint_bits=9;
    compare(literals,offset,{big("-129")},room);
    Loaded fits(literals,"fits",optimization);
    ExecutionLimits limited;
    limited.bigint_live_bytes=8;
    check(interpret(literals,"fits",{big("1")},limited)==Value::boolean(true),"static Int has no live payload");
    compare(literals,fits,{big("1")},limited);
    limited.bigint_bits=8;
    check(!std::holds_alternative<Value>(capture([&]{return interpret(literals,"fits",{big("1")},limited);})),
          "static Int obeys signed bit limit");
    compare(literals,fits,{big("1")},limited);

    auto m=source_program(R"LANG(function sub(left: Int, right: Int) -> Int:
    return left - right
function increment(value: Int) -> Int:
    return value + 1
function checked(value: Int) -> Result[Int, ConversionError]:
    if value < 0:
        return Err(ConversionError.OutOfRange)
    return Ok(value)
function pipeline(value: Int) -> Result[Int, ConversionError]:
    val out = value |> checked? |> sub(10, it) |> increment
    return Ok(out)
function match_value(pair: (Text, Text), expected: Text) -> Text:
    return match pair:
        case (=expected, expected):
            expected
        case (first, second):
            first + second
function count(value: Wrapping[UInt[8]]) -> Wrapping[UInt[8]]:
    var counter = value
    counter += 1
    return counter
function input() -> Int:
    assert false, "input first"
    return 1
function extra() -> Int:
    assert false, "extra second"
    return 2
function order() -> Int:
    return input() |> sub(extra(), it)
)LANG");
    Loaded pipeline(m,"pipeline",optimization),match(m,"match_value",optimization),count(m,"count",optimization),
        order(m,"order",optimization);
    check(count.invoke && !count.object.entry.bigint_runtime && !count.object.entry.blob_runtime,"contextual fixed literals do not link BigInt");
    auto policy=Type::natural(8,OverflowPolicy::Wrapping);
    for (unsigned n:{0,1,127,254,255}) compare(m,count,{number(policy,n)});
    for (auto n:{"-1","0","10","100000000000000000000"}) {
        compare(m,pipeline,{big(n)});
        for (unsigned budget:{0,8,16,32,64}) {
            ExecutionLimits limit;limit.bigint_live_bytes=budget;
            compare(m,pipeline,{big(n)},limit);
        }
    }
    auto a=Value::blob(Type::text(),"é"),b=Value::blob(Type::text(),"😀");
    auto pair=Value::tuple({a,b});
    compare(m,match,{pair,a});
    compare(m,match,{pair,b});
    compare(m,order,{});
}

void indexed_assignment_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Row:
    var data: Text
    var counter: Int
struct Table:
    var rows: Array[Row, 2]
function replace(a: Table, i: Int, text: Text) -> Table:
    var result = a
    result.rows[i].data = text
    return result
function compound(a: Table, i: Int[16], delta: Int) -> Table:
    var result = a
    result.rows[i].counter += delta
    return result
function wrapped(a: Array[Wrapping[UInt[8]], 2], i: UInt[8]) -> Array[Wrapping[UInt[8]], 2]:
    var result = a
    result[i] += 1
    return result
function fail_rhs() -> UInt[8]:
    assert false, "rhs"
    return 1
function order(a: Array[UInt[8], 2], i: Int[16]) -> Array[UInt[8], 2]:
    var result = a
    result[i] = fail_rhs()
    return result
function index(i: Int) -> Result[Int, ConversionError]:
    if i < 0:
        return Err(ConversionError.OutOfRange)
    return Ok(i)
function replacement(n: Int) -> Result[Int, ConversionError]:
    if n < 0:
        return Err(ConversionError.ConstraintViolation)
    return Ok(n)
function checked(a: Array[Int, 2], i: Int, n: Int) -> Result[Array[Int, 2], ConversionError]:
    var values = a
    values[index(i)?] = replacement(n)?
    return Ok(values)
function empty(a: Array[UInt[8], 0], i: UInt[8]) -> Array[UInt[8], 0]:
    var result = a
    result[i] = 1
    return result
struct Window:
    var low: UInt[8]
    high: UInt[8]
    invariant low <= high
function invariant_update(a: Array[Window, 2], i: UInt[8], n: UInt[8]) -> Array[Window, 2]:
    var result = a
    result[i].low = n
    return result
function matrix(a: Array[Array[UInt[8], 2], 2], i: UInt[8], j: UInt[8], n: UInt[8]) -> Array[Array[UInt[8], 2], 2]:
    var result = a
    result[i][j] = n
    return result
)LANG");
    Loaded replace(m,"replace",optimization),compound(m,"compound",optimization),wrapped(m,"wrapped",optimization),
        order(m,"order",optimization),checked(m,"checked",optimization),empty(m,"empty",optimization),matrix(m,"matrix",optimization),invariant(m,"invariant_update",optimization);
    check(wrapped.invoke && order.invoke && empty.invoke && matrix.invoke,"fixed array writes require no runtime");
    const auto& table=m.function("replace").parameters[0].type;
    const auto& array=table.elements[0];
    const auto& row=array.elements[0];
    auto x=Value::product(row,{Value::blob(Type::text(),"é"),big("18446744073709551616")});
    auto y=Value::product(row,{Value::blob(Type::text(),"😀"),big(-42)});
    auto input=Value::product(table,{Value::array(array,{x,y})});
    auto text=Value::blob(Type::text(),"new");
    ExecutionLimits limits{1000,40,128,512,128,512};
    for (auto i:{"-1","0","1","2","18446744073709551616"}) compare(m,replace,{input,big(i),text},limits);
    for (unsigned i:{0u,1u,2u,65535u}) compare(m,compound,{input,number(I,i),big(9)},limits);
    for (unsigned big_live:{0,16,24,32,48,64,128,256}) for (unsigned blob_live:{0,2,6,12,18,32,64}) {
        auto cap=limits;cap.bigint_live_bytes=big_live;cap.blob_live_bytes=blob_live;
        compare(m,replace,{input,big(1),text},cap);
        compare(m,compound,{input,number(I,0),big(9)},cap);
    }
    auto wrapping=Type::natural(8,OverflowPolicy::Wrapping);
    auto wraps=Value::array(Type::array(wrapping,2),{number(wrapping,255),number(wrapping,4)});
    auto nums=Value::array(Type::array(U8,2),{number(U8,1),number(U8,2)});
    auto pair=Value::array(Type::array(Type::big_integer(),2),{big(1),big(2)});
    auto grid=Value::array(Type::array(nums.type,2),{nums,nums});
    for (unsigned i:{0,1,2,255}) {
        compare(m,wrapped,{wraps,number(U8,i)},limits);
        compare(m,order,{nums,number(I,i)},limits);
        compare(m,empty,{Value::array(Type::array(U8,0),{}),number(U8,i)},limits);
        for (unsigned j:{0,1,2}) compare(m,matrix,{grid,number(U8,i),number(U8,j),number(U8,9)},limits);
    }
    for (int i:{-1,0,1,2}) for (int n:{-1,0,9})
        compare(m,checked,{pair,big(i),big(n)},limits);
    const auto windows=m.function("invariant_update").parameters[0].type;
    auto window=Value::product(windows.elements[0],{number(U8,1),number(U8,4)});
    auto ranges=Value::array(windows,{window,window});
    for (unsigned i:{0,1,2}) for (unsigned n:{0,4,5,255})
        compare(m,invariant,{ranges,number(U8,i),number(U8,n)},limits);
    // Output remains unchanged on critical failure, with E_INDEX before
    // RHS assertion when the index fails preparation.
    uint8_t packed[]={1,2,2,0};
    uint8_t output[]={0xa5,0xa5};
    uint32_t error_site=0;
    check(order.invoke(packed,sizeof packed,output,sizeof output,100,20,&error_site)==SYNTREL_INDEX &&
        error_site && output[0]==0xa5 && output[1]==0xa5,"failed target preparation leaves output unchanged");
}
void lists_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Sample:
    var number: Int
    var label: Text
    data: Option[List[(UInt[3], Text)]]
    fixed: Array[Char, 2]
function fixed(a: List[UInt[7]], i: Int[16], delta: UInt[7]) -> (List[UInt[7]], List[UInt[7]], UInt[64]):
    var values = a
    values[i] += delta
    values.append(7)
    return (values, values[::(-1 as Int[16])], values.length())
function get(a: List[UInt[7]], i: UInt[128]) -> Option[UInt[7]]:
    return a.get(i)
function slices(a: List[UInt[7]], start: Int[16], stop: Int[16], step: Int[16]) -> Result[List[UInt[7]], SequenceError]:
    return a.try_slice(start, stop, step)
function wide(a: List[UInt[129]], i: UInt[8]) -> UInt[129]:
    return a[i]
function zero(a: Array[List[Text], 0]) -> Array[List[Text], 0]:
    return a
function marker(a: List[Array[Unit, 0]]) -> List[Array[Unit, 0]]:
    return a
function echo(a: List[Sample]) -> List[Sample]:
    return a
function mixed(a: List[Sample], i: UInt[8], label: Text, delta: Int) -> List[Sample]:
    var values = a
    values[i].label = label
    values[i].number += delta
    values.append(values[i])
    return values[::(-1 as Int[16])]
function make(a: Sample, b: Sample) -> List[Sample]:
    return [a, b]
function same(a: List[Sample], b: List[Sample]) -> Bool:
    return a == b
function alias(a: List[Sample], b: List[Sample], loops: UInt[8]) -> (List[Sample], List[Sample]):
    var left = a
    var right = b
    var i: UInt[8] = 0
    while i < loops:
        val old = left
        left = right
        right = old
        i += 1
    return (left, right)
function sum_array(a: Array[List[Sample], 2]) -> List[Sample]:
    return a[0 as UInt[8]] + a[1 as UInt[8]]
function nested(a: List[List[UInt[7]]], i: UInt[8], j: UInt[8]) -> List[List[UInt[7]]]:
    var values = a
    values[i][j] = 42
    return values
function fail_rhs() -> UInt[7]:
    assert false, "rhs"
    return 0
function order(a: List[UInt[7]], i: Int[16]) -> List[UInt[7]]:
    var result = a
    result[i] = fail_rhs()
    return result
)LANG");
    Loaded fixed(m,"fixed",optimization),get(m,"get",optimization),slices(m,"slices",optimization),
        wide(m,"wide",optimization),zero(m,"zero",optimization),marker(m,"marker",optimization),
        echo(m,"echo",optimization),mixed(m,"mixed",optimization),make(m,"make",optimization),same(m,"same",optimization),
        alias(m,"alias",optimization),sum(m,"sum_array",optimization),nested(m,"nested",optimization),order(m,"order",optimization);
    check(fixed.invoke_lists && get.invoke_lists && slices.invoke_lists && wide.invoke_lists && marker.invoke_lists &&
        nested.invoke_lists && order.invoke_lists && zero.invoke,"fixed List needs only list runtime; zero array has no List payload");
    for (const auto* loaded:{&fixed,&get,&slices,&wide,&marker,&nested,&order}) {
        check(loaded->object.entry.list_runtime && !loaded->object.entry.bigint_runtime && !loaded->object.entry.blob_runtime,
            "fixed List runtime dependencies remain modular");
    }
    check(echo.object.entry.list_runtime && echo.object.entry.bigint_runtime && echo.object.entry.blob_runtime,
        "nested List retains both child runtime domains");
    auto u7=Type::natural(7);
    auto seq=Value::list(Type::list(u7),{number(u7,1),number(u7,4),number(u7,127)});
    auto empty=Value::list(seq.type,{});
    auto u128=Type::natural(128);
    ExecutionLimits limits{10000,40,256,2048,1024,2048,12,16384,32768};
    for (int i:{-32768,-1,0,1,2,3,32767}) {
        compare(m,fixed,{seq,number(I,static_cast<uint16_t>(i)),number(u7,1)},limits);
        compare(m,order,{seq,number(I,static_cast<uint16_t>(i))},limits);
    }
    for (unsigned i:{0,1,2,3}) {
        compare(m,get,{seq,number(u128,i)},limits);
        compare(m,get,{empty,number(u128,i)},limits);
    }
    compare(m,get,{seq,Value::integer(u128,llvm::APInt::getOneBitSet(128,100))},limits);
    for (int start:{-1,0,1,2,3,4}) for (int stop:{-1,0,1,2,3,4}) for (int step:{-32768,-1,0,1,2,32767})
        compare(m,slices,{seq,number(I,static_cast<uint16_t>(start)),number(I,static_cast<uint16_t>(stop)),number(I,static_cast<uint16_t>(step))},limits);
    auto wide_type=Type::natural(129);
    auto wide_values=Value::list(Type::list(wide_type),{Value::integer(wide_type,llvm::APInt::getOneBitSet(129,128)),number(wide_type,3)});
    for (unsigned i:{0,1,2,255}) compare(m,wide,{wide_values,number(U8,i)},limits);
    compare(m,zero,{Value::array(m.function("zero").parameters[0].type,{})},limits);
    auto zero_array=Value::array(Type::array(Type::unit(),0),{});
    compare(m,marker,{Value::list(Type::list(zero_array.type),{zero_array,zero_array})},limits);
    const auto& list_type=m.function("echo").parameters[0].type;
    const auto& sample=list_type.elements[0];
    auto option=sample.elements[2];
    auto data_type=option.type_arguments[0];
    auto text=[](std::string s){return Value::blob(Type::text(),std::move(s));};
    auto data_value=Value::list(data_type,{Value::tuple({number(Type::natural(3),7),text("é")}),Value::tuple({number(Type::natural(3),0),text("")})});
    auto array=Value::array(sample.elements[3],{Value::character('a'),Value::character(0x1f600)});
    auto a=Value::product(sample,{big("18446744073709551616"),text("😀"),Value::variant(option,1,{data_value}),array});
    auto b=Value::product(sample,{big(-1),text(""),Value::variant(option,0,{}),array});
    auto values=Value::list(list_type,{a,b});
    auto changed=Value::list(list_type,{a,a});
    // Fixed projection must transfer all nested owners and reject both
    // short and long inputs before reading any list storage.
    {
        auto pair=Type::array(sample,2);
        Function convert{"fixed",{{0,list_type}},pair,{{{},{op(1,pair,Op::ListToArray,{0})},ret(1)}},site};
        auto fixed=VerifiedModule::verify({{convert}});
        Loaded projection(fixed,"fixed",optimization);
        compare(fixed,projection,{values},limits);
        compare(fixed,projection,{Value::list(list_type,{})},limits);
        compare(fixed,projection,{Value::list(list_type,{a,b,a})},limits);
        auto tight=limits;
        tight.blob_live_bytes=values.resources().blob;
        compare(fixed,projection,{values},tight);
    }
    compare(m,echo,{values},limits);compare(m,echo,{Value::list(list_type,{})},limits);
    compare(m,make,{a,b},limits);
    compare(m,same,{values,values},limits);compare(m,same,{values,changed},limits);
    for (unsigned i:{0,1,2,255}) compare(m,mixed,{values,number(U8,i),text("new"),big(9)},limits);
    for (unsigned loops:{0,1,2,7}) {
        compare(m,alias,{values,values,number(U8,loops)},limits);
        compare(m,alias,{values,changed,number(U8,loops)},limits);
    }
    compare(m,sum,{Value::array(Type::array(list_type,2),{values,changed})},limits);
    auto grid=Value::list(Type::list(seq.type),{seq,seq});
    for (unsigned i:{0,1,2}) for (unsigned j:{0,1,3})
        compare(m,nested,{grid,number(U8,i),number(U8,j)},limits);
    // Exact successful limits and independent failures exercise all three
    // logical accounts and work, including nested refs copied from a List.
    std::vector<Value> args{values,number(U8,0),text("new"),big(9)};
    ExecutionMetrics usage;
    (void)interpret(m,"mixed",args,limits,&usage);
    auto exact=limits;exact.bigint_live_bytes=usage.peak_bigint_bytes;exact.blob_live_bytes=usage.peak_blob_bytes;
    exact.list_live_bytes=usage.peak_list_bytes;exact.list_work_bytes=usage.list_work_bytes;
    compare(m,mixed,args,exact);
    for (unsigned kind=0;kind<4;++kind) {
        auto reduced=exact;
        switch(kind) {
        case 0:--reduced.bigint_live_bytes;break;
        case 1:--reduced.blob_live_bytes;break;
        case 2:--reduced.list_live_bytes;break;
        case 3:--reduced.list_work_bytes;break;
        }
        compare(m,mixed,args,reduced);
    }
    for (unsigned n:{0,1,2,3}) {
        auto cap=limits;cap.list_elements=n;
        compare(m,fixed,{seq,number(I,1),number(u7,0)},cap);
        compare(m,echo,{values},cap);
    }
    // Parser-independent constant path adopts already materialized children,
    // and charges neither repeat ownership nor ordinary list work.
    auto constants=VerifiedModule::verify({{{"literal",{},list_type,{{{}, {constant(0,values)},ret(0)}},site}}});
    Loaded literal(constants,"literal",optimization);
    auto resources=values.resources();
    auto constant_limit=limits;constant_limit.bigint_live_bytes=resources.bigint;constant_limit.blob_live_bytes=resources.blob;
    constant_limit.list_live_bytes=resources.list;constant_limit.list_work_bytes=0;
    compare(constants,literal,{},constant_limit);
    // A physically tiny shared DAG can have trillions of logical wire
    // bytes. The output-size preflight must use cached recursive length,
    // not enumerate the expanded graph. The host JIT cap is independent.
    Type graph_type=Type::unit();
    std::vector<Instruction> graph_code{constant(0,Value::unit())};
    for (Reg r=1;r<=40;++r) {
        graph_type=Type::list(std::move(graph_type));
        graph_code.push_back(op(r,graph_type,Op::List,{r-1,r-1}));
    }
    auto graph=VerifiedModule::verify({{{"graph",{},graph_type,{{{},std::move(graph_code),ret(40)}},site}}});
    Loaded dag(graph,"graph",optimization);
    uint8_t tiny[8],untouched[8];std::fill_n(tiny,8,0xa5);std::fill_n(untouched,8,0xa5);
    uint32_t dag_site=99;
    check(dag.invoke_lists && !dag.object.entry.bigint_runtime && !dag.object.entry.blob_runtime &&
        dag.invoke_lists(nullptr,0,tiny,sizeof tiny,1000,20,0,0,0,0,2,UINT64_MAX,UINT64_MAX,
            nullptr,nullptr,nullptr,nullptr,&dag_site)==SYNTREL_OUTPUT_SIZE &&
        std::equal(std::begin(tiny),std::end(tiny),std::begin(untouched)),"cached DAG wire size rejects small output without expansion");
    auto graph_limits=limits;graph_limits.list_elements=2;graph_limits.list_live_bytes=SIZE_MAX;graph_limits.list_work_bytes=SIZE_MAX;
    reject("E_LIMIT",[&]{dag.jit->execute({},graph_limits);});

    // Raw nested ABI: all malformed prefixes and trailing bytes must be
    // rejected without writing even a prefix of the result.
    auto packed=pack_arguments(echo.object.entry,{values});
    std::vector<uint8_t> output(packed.size()+16,0xa5),saved=output;
    uint32_t error_site=99;uint64_t bp=0,tp=0,lp=0,work=0;
    auto invoke=[&](const std::vector<uint8_t>& bytes,uint64_t size,uint64_t cap,ExecutionLimits cfg=ExecutionLimits{}) {
        output=saved;
        return echo.invoke_lists(bytes.data(),size,output.data(),cap,cfg.steps,cfg.call_depth,cfg.bigint_bits,cfg.bigint_live_bytes,
            cfg.blob_bytes,cfg.blob_live_bytes,cfg.list_elements,cfg.list_live_bytes,cfg.list_work_bytes,&bp,&tp,&lp,&work,&error_site);
    };
    for (std::size_t n=0;n<packed.size();++n)
        check(invoke(packed,n,output.size())==SYNTREL_BAD_ARGUMENT && output==saved && !error_site,
            "raw List truncated input rejected before output");
    auto trailing=packed;trailing.push_back(0);
    check(invoke(trailing,trailing.size(),output.size())==SYNTREL_BAD_ARGUMENT && output==saved,"raw List trailing byte");
    auto enormous=packed;std::fill_n(enormous.begin(),8,0xff);
    check(invoke(enormous,enormous.size(),output.size())==SYNTREL_LIST_ELEMENTS && output==saved,"raw List huge length");
    check(invoke(packed,packed.size(),packed.size()-1)==SYNTREL_OUTPUT_SIZE && output==saved,"raw List short output buffer");
    check(invoke(packed,packed.size(),output.size())==SYNTREL_OK && !error_site && std::equal(packed.begin(),packed.end(),output.begin()) &&
        std::all_of(output.begin()+packed.size(),output.end(),[](uint8_t x){return x==0xa5;}),"raw List canonical result and untouched suffix");
    auto bad=packed;
    // Locate first Char by using the canonical byte sequence of the pair.
    const std::vector<uint8_t> char_pair{'a',0,0,0,0xf6,1};
    auto c=std::search(bad.begin(),bad.end(),char_pair.begin(),char_pair.end());
    check(c!=bad.end(),"raw Char fixture located");
    c[0]=0;c[1]=0xd8;
    check(invoke(bad,bad.size(),output.size())==SYNTREL_BAD_ARGUMENT && output==saved && !bp && !tp && !lp,
        "raw invalid nested Char rejected before allocation");
    bad=packed;bad[8]=0;
    check(invoke(bad,bad.size(),output.size())==SYNTREL_BAD_ARGUMENT && output==saved,"raw invalid Int width");
    auto config=limits;config.bigint_live_bytes=resources.bigint-1;
    check(invoke(packed,packed.size(),output.size(),config)==SYNTREL_BIGINT_MEMORY && output==saved && !bp && !tp && !lp,
        "raw nested payload preflight is atomic");
}
void for_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function fixed(a: Array[UInt[7], 4]) -> UInt[64]:
    var total: UInt[64] = 0
    for x in a:
        if x == 0:
            continue
        if x == 127:
            break
        total += x as UInt[64]
    return total
function source(a: Array[UInt[7], 4]) -> Array[UInt[7], 4]:
    return a
function once(a: Array[UInt[7], 4]) -> UInt[64]:
    var total: UInt[64] = 0
    for n in source(a):
        total += n as UInt[64]
    return total
function fail_source() -> Array[UInt[7], 0]:
    assert false, "source evaluated"
    return Array()
function empty_source() -> UInt[64]:
    for _ in fail_source():
        pass
    return 0
function array_empty(a: Array[UInt[7], 0]) -> UInt[64]:
    var count: UInt[64] = 0
    for _ in a:
        count += 1
    return count
function snapshot(a: List[UInt[7]]) -> (UInt[64], List[UInt[7]]):
    var values = a
    var total: UInt[64] = 0
    for x in values:
        values.append(x)
        total += x as UInt[64]
    return (total, values)
function nested(rows: List[Array[UInt[7], 3]]) -> UInt[64]:
    var count: UInt[64] = 0
    for row in rows:
        for x in row:
            if x == 0:
                continue
            if x == 127:
                break
            count += x as UInt[64]
        count += 10
    return count
function unpack(values: List[(UInt[7], (Bool, UInt[7]))]) -> UInt[64]:
    var total: UInt[64] = 0
    for (value, (take_value, delta)) in values:
        if not take_value:
            continue
        total += value as UInt[64]
        total += delta as UInt[64]
    return total
function all_results(a: List[Result[UInt[7], Bool]]) -> UInt[64]:
    var total: UInt[64] = 0
    for result in a:
        match result:
            case Ok(value):
                total += value as UInt[64]
            case Err(_):
                continue
    return total
function all_fixed_results(a: Array[Result[UInt[7], Bool], 2]) -> UInt[64]:
    var total: UInt[64] = 0
    for result in a:
        match result:
            case Ok(value):
                total += value as UInt[64]
            case Err(_):
                continue
    return total
function unicode(text: Text) -> (UInt[64], UInt[64]):
    var count: UInt[64] = 0
    var total: UInt[64] = 0
    for c in text:
        if c == '!':
            break
        if c == '\0':
            continue
        count += 1
        total += c.code_point() as UInt[64]
    return (count, total)
function bytes_sum(data: Bytes) -> UInt[64]:
    var total: UInt[64] = 0
    for b in data:
        total += b as UInt[64]
    return total
function letters(text: Text) -> List[Char]:
    var result: List[Char] = []
    for c in text:
        result.append(c)
    return result
function shadow(text: Text) -> UInt[64]:
    var total: UInt[64] = 0
    for text in text:
        total += text.code_point() as UInt[64]
    return total
function label_sum(a: List[Text]) -> UInt[64]:
    var total: UInt[64] = 0
    for label in a:
        total += label.byte_length()
    return total
)LANG");
    Loaded fixed(m,"fixed",optimization),once(m,"once",optimization),empty_source(m,"empty_source",optimization),
        empty(m,"array_empty",optimization),snapshot(m,"snapshot",optimization),nested(m,"nested",optimization),
        unpack(m,"unpack",optimization),all_results(m,"all_results",optimization),fixed_results(m,"all_fixed_results",optimization),
        unicode(m,"unicode",optimization),bytes(m,"bytes_sum",optimization),letters(m,"letters",optimization),shadow(m,"shadow",optimization),
        labels(m,"label_sum",optimization);
    check(fixed.invoke && once.invoke && empty_source.invoke && empty.invoke && fixed_results.invoke,
        "fixed collection for loops need no payload runtime");
    for (const auto* entry:{&snapshot,&nested,&unpack,&all_results})
        check(entry->invoke_lists && !entry->object.entry.bigint_runtime && !entry->object.entry.blob_runtime,
            "fixed List for loops need only List runtime");
    for (const auto* entry:{&unicode,&bytes,&shadow})
        check(entry->invoke_values && !entry->object.entry.bigint_runtime && !entry->object.entry.list_runtime,
            "text/bytes for loops need only blob runtime");
    for (const auto* entry:{&letters,&labels})
        check(entry->invoke_lists && entry->object.entry.blob_runtime && !entry->object.entry.bigint_runtime,
            "text collection loops require blob/List but no BigInt runtime");
    std::size_t source_calls=0;
    const auto& once_fn=m.function("once");
    for (std::size_t block=0;block<once_fn.blocks.size();++block)
        for (const auto& inst:once_fn.blocks[block].instructions)
            if (inst.op==Op::Call && inst.callee=="source") {
                ++source_calls;check(block==0,"for source evaluated in preheader");
            }
    check(source_calls==1,"for source call emitted exactly once");
    std::size_t cursors=0;
    for (const auto& block:m.function("unicode").blocks)
        for (const auto& inst:block.instructions) {
            check(inst.op!=Op::Index && inst.op!=Op::ScalarLength,"Text for never rescans by scalar index or scalar length");
            cursors+=inst.op==Op::TextNext;
        }
    check(cursors==1,"Text for uses one cursor step per iteration");
    auto u7=Type::natural(7),u64=Type::natural(64);
    auto nums=Value::array(Type::array(u7,4),{number(u7,1),number(u7,0),number(u7,127),number(u7,2)});
    auto fixed_input=Value::array(Type::array(u7,4),{number(u7,1),number(u7,2),number(u7,3),number(u7,4)});
    ExecutionLimits limits;limits.steps=10000;limits.call_depth=40;limits.list_live_bytes=32768;limits.list_elements=16;
    limits.blob_live_bytes=65536;limits.list_work_bytes=65536;
    compare(m,fixed,{nums},limits);compare(m,fixed,{fixed_input},limits);compare(m,once,{nums},limits);
    compare(m,empty_source,{},limits);
    compare(m,empty,{Value::array(Type::array(u7,0),{})},limits);
    auto values=Value::list(Type::list(u7),{number(u7,1),number(u7,2),number(u7,3)});
    auto no_values=Value::list(values.type,{});
    compare(m,snapshot,{values},limits);compare(m,snapshot,{no_values},limits);
    check(snapshot.execute({values},limits).str()=="(6, [1, 2, 3, 1, 2, 3])","snapshot append does not extend traversal");
    auto row_type=Type::array(u7,3);
    auto row_a=Value::array(row_type,{number(u7,1),number(u7,0),number(u7,2)});
    auto row_b=Value::array(row_type,{number(u7,3),number(u7,127),number(u7,99)});
    auto rows=Value::list(Type::list(row_type),{row_a,row_b});
    compare(m,nested,{rows},limits);
    check(nested.execute({rows},limits).str()=="26","break exits only nearest for");
    auto pair=[&](unsigned n,bool take,unsigned delta){return Value::tuple({number(u7,n),Value::tuple({Value::boolean(take),number(u7,delta)})});};
    auto p=pair(7,true,2),q=pair(3,false,5),r=pair(1,true,4);
    compare(m,unpack,{Value::list(Type::list(p.type),{p,q,r})},limits);
    auto result_type=Type::result(u7,Type::boolean());
    auto ok=[&](unsigned n){return Value::variant(result_type,0,{number(u7,n)});};
    auto err=Value::variant(result_type,1,{Value::boolean(true)});
    auto results=Value::list(Type::list(result_type),{ok(3),err,ok(7)});
    compare(m,all_results,{results},limits);
    compare(m,all_results,{Value::list(results.type,{})},limits);
    compare(m,fixed_results,{Value::array(Type::array(result_type,2),{err,ok(5)})},limits);
    auto text=[](std::string data){return Value::blob(Type::text(),std::move(data));};
    for (const auto& input:std::vector<Value>{text(""),text("aé😀e\xcc\x81"),text(std::string("a\0",2)+"é!😀"),text("!abc")}) {
        compare(m,unicode,{input},limits);compare(m,letters,{input},limits);compare(m,shadow,{input},limits);
    }
    auto binary=Value::blob(Type::bytes(),std::string("\0\xff\x80",3));
    compare(m,bytes,{binary},limits);compare(m,bytes,{Value::blob(Type::bytes(),"")},limits);
    auto words=Value::list(Type::list(Type::text()),{text("é"),text(""),text("😀")});
    compare(m,labels,{words},limits);
    ExecutionMetrics usage;
    (void)interpret(m,"label_sum",{words},limits,&usage);
    auto cap=limits;cap.blob_live_bytes=usage.peak_blob_bytes;cap.list_live_bytes=usage.peak_list_bytes;
    compare(m,labels,{words},cap);
    --cap.blob_live_bytes;compare(m,labels,{words},cap);
    cap=limits;cap.list_live_bytes=usage.peak_list_bytes-1;compare(m,labels,{words},cap);
    // Long Unicode loop uses byte cursors and the same observable budget
    // even though immutable snapshot transport is optimized physically.
    std::string long_text;
    for (unsigned i=0;i<4096;++i) long_text+="aé😀";
    auto large=limits;large.steps=500000;large.blob_live_bytes=2*1024*1024;
    compare(m,unicode,{text(long_text)},large);
    // The typed MIR operation rejects a cursor not on a scalar boundary,
    // including end-of-input and enormous offsets. Invalid raw cursors are
    // runtime errors, not unchecked UTF-8 loads.
    auto next_type=Type::tuple({Type::character(),u64});
    auto direct=VerifiedModule::verify({{{"next",{{0,Type::text()},{1,u64}},next_type,
        {{{},{op(2,next_type,Op::TextNext,{0,1},site)},ret(2)}},site}}});
    Loaded next(direct,"next",optimization);
    auto unicode_value=text("é😀a");
    for (auto offset:std::vector<uint64_t>{0,1,2,3,4,5,6,7,8,UINT64_MAX})
        compare(direct,next,{unicode_value,number(u64,offset)},limits);
    auto packed=pack_arguments(next.object.entry,{unicode_value,number(u64,1)});
    uint8_t output[11],saved[11];
    std::fill_n(output,11,0xa5);std::fill_n(saved,11,0xa5);uint32_t error_site=99;
    check(next.invoke_values(packed.data(),packed.size(),output,sizeof output,100,20,0,0,128,128,nullptr,nullptr,&error_site)==
        SYNTREL_TEXT_CURSOR && error_site && std::equal(std::begin(output),std::end(output),std::begin(saved)),
        "invalid raw TextNext cursor leaves result untouched");
}

void iterator_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(struct Counter:
    n: UInt[8]
extend Counter:
    function next(self: Self) -> Option[(UInt[8], Self)]:
        if self.n == 0:
            return None
        return Some((self.n, Counter(self.n - 1)))
function custom(n: UInt[8]) -> UInt[32]:
    var total: UInt[32] = 0
    for value in Counter(n):
        if value == 3:
            continue
        if value == 1:
            break
        total += value as UInt[32]
    return total
function fixed(start: UInt[8], stop: UInt[8], step: Int[16]) -> List[UInt[8]]:
    var values: List[UInt[8]] = []
    for value in range(start, stop, step):
        values.append(value)
    return values
function big(start: Int, stop: Int, step: Int) -> List[Int]:
    var values: List[Int] = []
    for value in range(start, stop, step):
        values.append(value)
    return values
function big_default(start: Int, stop: Int) -> List[Int]:
    var values: List[Int] = []
    for value in range(start, stop):
        values.append(value)
    return values
function mixed(start: Int[8], stop: Int[8], step: Int) -> List[Int[8]]:
    var values: List[Int[8]] = []
    for value in range(start, stop, step):
        values.append(value)
    return values
function fixed_only(n: UInt[8]) -> UInt[32]:
    var total: UInt[32] = 0
    for i in range(0 as UInt[8], n):
        total += i as UInt[32]
    return total
)LANG");
    Loaded custom(m,"custom",optimization),fixed(m,"fixed",optimization),big(m,"big",optimization),
        default_big(m,"big_default",optimization),mixed(m,"mixed",optimization),only(m,"fixed_only",optimization);
    check(custom.invoke && only.invoke,"fixed-only iterator and range require no runtime");
    check(fixed.invoke_lists && !fixed.object.entry.bigint_runtime,"fixed range with signed stride omits BigInt");
    auto num=[](const char* n){return numeric::parse_integer(n);};
    ExecutionLimits limits;limits.steps=5000;limits.bigint_bits=96;
    for (unsigned n:{0,1,5}) {compare(m,custom,{number(U8,n)},limits);compare(m,only,{number(U8,n)},limits);}
    for (auto data:std::vector<std::tuple<unsigned,unsigned,int>>{{250,255,10},{255,0,-100},{0,255,100},
        {0,0,0},{5,1,1},{1,5,-1},{255,0,-32768}}) {
        auto [a,b,c]=data;
        compare(m,fixed,{number(U8,a),number(U8,b),number(I,c)},limits);
    }
    auto huge=num("39614081257132168796771975167"); // max positive signed 96-bit
    auto almost=num("39614081257132168796771975166");
    compare(m,big,{almost,huge,huge},limits);
    check(big.execute({almost,huge,huge},limits).str()=="[39614081257132168796771975166]","terminal BigInt step never exceeds bit budget");
    compare(m,big,{num("-5"),num("-10"),num("-3")},limits);
    compare(m,big,{num("0"),num("1"),num("0")},limits);
    compare(m,default_big,{almost,huge},limits);
    compare(m,default_big,{num("-2"),num("2")},limits);
    compare(m,mixed,{number(I8,120),number(I8,127),huge},limits);
    compare(m,mixed,{number(I8,-120),number(I8,-128),num("-39614081257132168796771975168")},limits);
    compare(m,mixed,{number(I8,-128),number(I8,127),num("100")},limits);
    // A raw MIR primitive is guarded even when no range factory is involved.
    auto direct=VerifiedModule::verify({{{"advance",{{0,U8},{1,U8},{2,I}},U8,
        {{{},{op(3,U8,Op::RangeAdvance,{0,1,2},site)},ret(3)}},site}}});
    Loaded next(direct,"advance",optimization);
    compare(direct,next,{number(U8,250),number(U8,255),number(I,10)},limits);
    compare(direct,next,{number(U8,250),number(U8,255),number(I,0)},limits);
}

void access_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function bump(inout x: UInt[8]) -> UInt[8]:
    x += 1
    return x
function pair(inout a: UInt[8], inout b: UInt[8]):
    a += 1
    b += 1
struct EqualPair:
    var a: UInt[8]
    var b: UInt[8]
    invariant a == b
function invariant_pair(value: UInt[8]) -> EqualPair:
    var p = EqualPair(value, value)
    pair(inout p.a, inout p.b)
    return p
function assign(inout target: UInt[8], value: UInt[8]):
    target = value
function fixed(data: Array[UInt[8], 3]) -> (Array[UInt[8], 3], UInt[8]):
    var a = data
    var i: UInt[8] = 0
    a[bump(inout i)] += 1
    a[0 as UInt[8]] += bump(inout a[2 as UInt[8]])
    a[bump(inout i) - 1] |> assign(value = bump(inout i), target = inout it)
    return (a, i)
function fail_update(inout v: Int) -> Result[Unit, Bool]:
    v += 1
    return Err(true)
function forward(inout v: Int) -> Result[Unit, Bool]:
    fail_update(inout v)?
    return Ok(())
function error_case(v: Int) -> (Result[Unit, Bool], Int):
    var n = v
    val r = forward(inout n)
    return (r, n)
function fail_argument() -> Result[Int, Bool]:
    return Err(false)
function write(inout v: Int, y: Int):
    v = y
function aborted(inout v: Int) -> Result[Unit, Bool]:
    write(inout v, fail_argument()?)
    return Ok(())
function root_abort(v: Int) -> (Result[Unit, Bool], Int):
    var n = v
    val r = aborted(inout n)
    return (r, n)
function crash(inout items: List[UInt[8]]):
    items.append(9)
    assert false, "critical after mutation"
function failure(items: List[UInt[8]]) -> List[UInt[8]]:
    var xs = items
    crash(inout xs)
    return xs
function push(inout xs: List[UInt[8]], item: UInt[8]):
    xs.append(item)
function list_update(items: List[UInt[8]]) -> List[UInt[8]]:
    var xs = items
    push(inout xs, 9)
    return xs
function loan_text(borrow text: Text, side: Bool) -> UInt[64]:
    if side:
        return text.byte_length()
    return text.scalar_length()
function borrowed_text(text: Text, side: Bool) -> UInt[64]:
    return loan_text(text, side)
function loan_big(borrow number: Int) -> Int:
    return number
function borrowed_big(number: Int) -> Int:
    return loan_big(number)
function loan_list(borrow xs: List[Text], side: Bool) -> UInt[64]:
    if side:
        return xs.length()
    return 0
function borrowed_list(xs: List[Text], side: Bool) -> UInt[64]:
    return loan_list(xs, side)
function loan_result(borrow x: Result[Int, Bool]) -> Bool:
    match x:
        case Ok(_):
            return true
        case Err(_):
            return false
function preserve(inout x: Result[Int, Bool]):
    pass
function result_update(x: Result[Int, Bool]) -> Result[Int, Bool]:
    var r = x
    val flag = loan_result(r)
    preserve(inout r)
    return r
)LANG");
    Loaded pair(m,"invariant_pair",optimization),fixed(m,"fixed",optimization),
        error(m,"error_case",optimization),abort(m,"root_abort",optimization),
        failure(m,"failure",optimization),list(m,"list_update",optimization),
        text(m,"borrowed_text",optimization),root_text(m,"loan_text",optimization),
        big(m,"borrowed_big",optimization),root_big(m,"loan_big",optimization),
        borrow_list(m,"borrowed_list",optimization),root_list(m,"loan_list",optimization),
        result(m,"result_update",optimization),direct_inout(m,"forward",optimization);
    check(pair.invoke && fixed.invoke,"fixed inout uses no payload runtime");
    for (unsigned n:{0,127,255}) compare(m,pair,{number(U8,n)});
    auto arr=Value::array(Type::array(U8,3),{number(U8,1),number(U8,2),number(U8,3)});
    compare(m,fixed,{arr});
    check(fixed.execute({arr}).str()=="(Array[UInt[8], 3](5, 3, 4), 3)","prepared inout index and pipe result");
    auto n=numeric::parse_integer("123456789012345678901234567890");
    compare(m,error,{n});compare(m,abort,{n});compare(m,direct_inout,{n});
    check(direct_inout.execute({n}).elements[1].str()=="123456789012345678901234567891","raw prototype inout entry returns new state");
    auto values=Value::list(Type::list(U8),{number(U8,1),number(U8,2)});
    compare(m,list,{values});compare(m,failure,{values});
    auto payload=Value::blob(Type::text(),"aé😀");
    ExecutionLimits exact;exact.blob_live_bytes=payload.resources().blob;
    for (bool side:{false,true}) {
        compare(m,text,{payload,Value::boolean(side)},exact);
        compare(m,root_text,{payload,Value::boolean(side)},exact);
    }
    check(text.execute({payload,Value::boolean(true)},exact).str()=="7","borrowed Text does not acquire duplicate payload");
    exact.blob_live_bytes=payload.resources().blob-1;
    compare(m,text,{payload,Value::boolean(true)},exact);
    exact={};exact.bigint_live_bytes=2*n.resources().bigint;
    compare(m,big,{n},exact);compare(m,root_big,{n},exact);
    exact.bigint_live_bytes=n.resources().bigint;
    compare(m,big,{n},exact);compare(m,root_big,{n},exact);
    auto texts=Value::list(Type::list(Type::text()),{payload,payload});
    auto res=texts.resources();
    exact={};exact.blob_live_bytes=res.blob;exact.list_live_bytes=res.list;
    compare(m,borrow_list,{texts,Value::boolean(true)},exact);
    compare(m,root_list,{texts,Value::boolean(false)},exact);
    check(borrow_list.execute({texts,Value::boolean(true)},exact).str()=="2","borrowed List and child domains not duplicated across call or CFG");
    auto rt=Type::result(Type::big_integer(),B);
    compare(m,result,{Value::variant(rt,0,{n})});
    compare(m,result,{Value::variant(rt,1,{Value::boolean(true)})});
}

void defer_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function trace(inout state: UInt[32], flag: Bool) -> UInt[32]:
    ensures state >= result
    defer:
        state = state * 10 + 9
    if flag:
        defer:
            state = state * 10 + 1
        state += 1
        return state
    defer:
        state = state * 10 + 2
    state += 1
    return state
function loops() -> List[UInt[8]]:
    var values: List[UInt[8]] = []
    for i in range(0 as UInt[8], 5 as UInt[8]):
        defer:
            values.append(i)
        if i == 2:
            continue
        if i == 3:
            break
        defer:
            values.append(i + 10)
    return values
function fail_value() -> Result[UInt[64], Bool]:
    return Err(true)
function use(text: Text, n: UInt[64]) -> UInt[64]:
    return n
function early(borrow text: Text, inout count: UInt[64]) -> Result[Unit, Bool]:
    defer:
        val reread = text + text
        count = reread.byte_length()
    ignore use(text + text, fail_value()?)
    defer:
        count = 0
    return Ok(())
function reuse(borrow text: Text) -> UInt[64]:
    defer:
        val created = text + text
        assert created.byte_length() > 0
    do:
        val old = text + text
        ignore old
    return text.byte_length()
function separate_actions(borrow text: Text) -> UInt[64]:
    defer:
        val first = text + text
        assert first.byte_length() > 0
    defer:
        val second = text + text
        assert second.byte_length() > 0
    return text.byte_length()
function fail_before_cleanup() -> UInt[32]:
    defer:
        assert false, "cleanup should not replace critical body failure"
    assert false, "body failure"
    return 1
function fail_cleanup() -> UInt[32]:
    defer:
        assert false, "later action"
    defer:
        assert false, "first cleanup failure"
    return 1
function match_value(flag: Bool) -> (UInt[32], UInt[32]):
    var state: UInt[32] = 1
    val result = match flag:
        case true:
            defer:
                state += 10
            state
        case false:
            state
    return (result, state)
)LANG");
    Loaded trace(m,"trace",optimization),loops(m,"loops",optimization),early(m,"early",optimization),
        reuse(m,"reuse",optimization),separate(m,"separate_actions",optimization),
        fail_before(m,"fail_before_cleanup",optimization),fail_cleanup(m,"fail_cleanup",optimization),
        match(m,"match_value",optimization);
    auto u32=Type::natural(32),u64=Type::natural(64);
    check(trace.invoke && match.invoke,"fixed defer uses no runtime");
    for (bool flag:{false,true}) {
        compare(m,trace,{number(u32,3),Value::boolean(flag)});
        compare(m,match,{Value::boolean(flag)});
    }
    check(trace.execute({number(u32,3),Value::boolean(true)}).str()=="(4, 419)","LIFO across nested and outer scopes; snapshot before cleanup");
    check(loops.execute({}).str()=="[10, 0, 11, 1, 2, 3]","loop registration after break/continue not reached");
    compare(m,loops,{});
    auto payload=Value::blob(Type::text(),"aé😀");
    ExecutionLimits limits;limits.blob_live_bytes=3*payload.resources().blob;
    compare(m,early,{payload,number(u64,0)},limits);
    compare(m,reuse,{payload},limits);compare(m,separate,{payload},limits);
    check(early.execute({payload,number(u64,0)},limits).elements[1].str()=="14","abandoned argument temporary released before cleanup allocation");
    --limits.blob_live_bytes;
    compare(m,early,{payload,number(u64,0)},limits);
    compare(m,reuse,{payload},limits);compare(m,separate,{payload},limits);
    compare(m,fail_before,{});compare(m,fail_cleanup,{});
    auto before=capture([&]{return fail_before.execute({});});
    auto cleanup=capture([&]{return fail_cleanup.execute({});});
    check(std::get<Failure>(before).message.find("body failure")!=std::string::npos &&
        std::get<Failure>(cleanup).message.find("first cleanup failure")!=std::string::npos,
        "critical failure preserves primary cause and stops user unwinding");
    // Use actual large Text literals rather than a generated large list
    // whose own resource budget could obscure the capture/cursor check.
    auto source=std::string(R"LANG(function fail_guard() -> Result[Bool, Bool]:
    return Err(true)
struct Cursor:
    payload: Text
    done: Bool
impl Iterator[Bool] for Cursor:
    function next(self: Self) -> Option[(Bool, Self)]:
        if self.done:
            return None
        return Some((true, Cursor(self.payload, true)))
function guard_exit() -> Result[Unit, Bool]:
    defer:
        val allocation = "LARGE"
        assert allocation.byte_length() == 1024
    match "SMALL":
        case capture if fail_guard()?:
            pass
        case _:
            pass
    return Ok(())
function iterator_exit() -> UInt[64]:
    defer:
        val allocation = "LARGE"
        assert allocation.byte_length() == 1024
    for _ in Cursor("SMALL", false):
        return 1
    return 0
)LANG");
    auto replace=[&](const std::string& key,const std::string& value) {
        for (std::size_t at=0;(at=source.find(key,at))!=std::string::npos;at+=value.size()) source.replace(at,key.size(),value);
    };
    replace("LARGE",std::string(1024,'A'));replace("SMALL",std::string(32,'B'));
    auto exact=source_program(source);
    Loaded guard(exact,"guard_exit",optimization),cursor(exact,"iterator_exit",optimization);
    limits={};limits.blob_live_bytes=1024;
    compare(exact,guard,{},limits);compare(exact,cursor,{},limits);
    check(guard.execute({},limits).bits.getZExtValue()==1 && cursor.execute({},limits).str()=="1",
        "tentative capture and abandoned iterator cursor released before outer cleanup");
}

void take_native(NativeOptimization optimization) {
    auto m=source_program(R"LANG(function consume(take value: Text) -> UInt[64]:
    return value.byte_length()
function preserve(take value: Text) -> Text:
    return value
function forward(take value: Text) -> Text:
    return preserve(take value)
function local() -> Text:
    val value = "aé😀"
    return preserve(take value)
function length() -> UInt[64]:
    val value = "aé😀"
    return consume(take value)
function aliases() -> (UInt[64], Text):
    val value = "aé😀"
    val saved = value
    val n = consume(take value)
    return (n,saved)
function pair(take a: Text, take b: Text) -> UInt[64]:
    return a.byte_length() + b.byte_length()
function two() -> UInt[64]:
    val a = "abc"
    val b = "é"
    return pair(take a,take b)
function duplicated() -> UInt[64]:
    val a = "abc"
    val b = a
    return pair(take a,take b)
function block(flag: Bool) -> Text:
    var text = "aé😀"
    if flag:
        return preserve(take text)
    return text
function reinit(flag: Bool) -> Text:
    var text = "aé😀"
    do:
        defer:
            text = "b"
        if flag:
            ignore consume(take text)
    return text
function fail_value() -> Result[UInt[64],Bool]:
    return Err(true)
function first(take text: Text, n: UInt[64]) -> UInt[64]:
    return n
function abandoned(inout n: UInt[64]) -> Result[Unit,Bool]:
    var text = "aé😀"
    defer:
        text = "after"
        n = text.byte_length()
    ignore first(take text,fail_value()?)
    return Ok(())
function mix(take data: List[(Text, Int)]) -> UInt[64]:
    return data.length()
function aggregate() -> UInt[64]:
    val data = [("aé😀", 123456789012345678901234567890)]
    return mix(take data)
function preserve_data(take data: List[(Text,Int)]) -> List[(Text,Int)]:
    return data
function aggregate_return() -> List[(Text,Int)]:
    val data = [("aé😀", 123456789012345678901234567890)]
    return preserve_data(take data)
function repeated(flag: Bool) -> (List[Text],List[Text],Text,Text,Int,Int):
    val text = "aé😀"
    val number = 123456789012345678901234567890
    val data = [text]
    var other = data
    if flag:
        other.append(text)
    return (data,other,text,text,number,number)
function carry(take item: (List[Text],Option[Text],Int), flag: Bool) -> (List[Text],Option[Text],Int):
    if flag:
        return item
    val (items, _, count) = item
    return (items,None,count)
function branches(flag: Bool) -> ((List[Text],Option[Text],Int),(List[Text],Option[Text],Int)):
    val input: (List[Text],Option[Text],Int) = (["one"],Some("two"),123456789012345678901234567890)
    val first = carry(take input, flag)
    var second = first
    if flag:
        second = carry(take second, false)
    return (first,second)
)LANG");
    Loaded local(m,"local",optimization),length(m,"length",optimization),alias(m,"aliases",optimization),
        two(m,"two",optimization),duplicate(m,"duplicated",optimization),block(m,"block",optimization),
        reinit(m,"reinit",optimization),abandoned(m,"abandoned",optimization),
        aggregate(m,"aggregate",optimization),aggregate_return(m,"aggregate_return",optimization),root(m,"consume",optimization),
        forward(m,"forward",optimization);
    auto payload=Value::blob(Type::text(),"aé😀");
    ExecutionLimits exact;exact.blob_live_bytes=7;
    compare(m,local,{},exact);compare(m,length,{},exact);compare(m,root,{payload},exact);
    compare(m,forward,{payload},exact);
    check(forward.execute({payload},exact)==payload,"terminal owned parameter forwarded without duplicate charge");
    check(local.execute({},exact)==payload && length.execute({},exact).str()=="7","local transfer preserves exact single payload budget");
    exact.blob_live_bytes=6;compare(m,local,{},exact);compare(m,length,{},exact);
    exact.blob_live_bytes=7;compare(m,alias,{},exact); // alias forces copy; no invalid move
    exact.blob_live_bytes=21;compare(m,alias,{},exact);
    exact.blob_live_bytes=5;compare(m,two,{},exact);
    check(two.execute({},exact).str()=="5","two independent transfers no duplicate charges");
    exact.blob_live_bytes=9;compare(m,duplicate,{},exact);
    exact.blob_live_bytes=6;compare(m,duplicate,{},exact);
    for (bool flag:{false,true}) {
        exact.blob_live_bytes=7;compare(m,block,{Value::boolean(flag)},exact);
        compare(m,reinit,{Value::boolean(flag)},exact);
    }
    exact.blob_live_bytes=7;
    compare(m,abandoned,{number(Type::natural(64),0)},exact);
    check(abandoned.execute({number(Type::natural(64),0)},exact).elements[1].str()=="5",
        "abandoned take argument dropped before deferred reinitialization");
    // Direct terminal MIR transfer followed by a critical MatchFailure:
    // the region is torn down without a second caller release or output.
    auto text_type=Type::text(),u64=Type::natural(64);
    Function sink{"take_sink",{{0,text_type}},u64,
        {{{},{op(1,u64,Op::ByteLength,{0},site)},ret(1)}},site};
    sink.take_parameters={true};
    auto invoked=op(1,u64,Op::Call,{0},site,"take_sink");invoked.transferred={0};
    Function terminal{"terminal_failure",{{0,text_type}},u64,
        {{{},{invoked},{ExitKind::MatchFailure,{}, {},site}}},site};
    auto direct=VerifiedModule::verify({{sink,terminal}});
    Loaded critical(direct,"terminal_failure",optimization);
    exact={};exact.blob_live_bytes=7;
    compare(direct,critical,{payload},exact);
    Loaded repeated(m,"repeated",optimization),branches(m,"branches",optimization);
    for (auto* entry:{&repeated,&branches}) for (bool flag:{false,true}) {
        std::vector<Value> args{Value::boolean(flag)};
        ExecutionMetrics measured;
        interpret(m,entry->object.entry.name,args,{},&measured);
        exact={};
        exact.bigint_live_bytes=measured.peak_bigint_bytes;
        exact.blob_live_bytes=measured.peak_blob_bytes;
        exact.list_live_bytes=measured.peak_list_bytes;
        compare(m,*entry,args,exact);
        for (auto* limit:{&exact.bigint_live_bytes,&exact.blob_live_bytes,&exact.list_live_bytes}) {
            --*limit;
            compare(m,*entry,args,exact);
            ++*limit;
        }
    }
    for (auto* entry:{&aggregate,&aggregate_return}) {
        ExecutionMetrics measured;
        auto expected=interpret(m,entry->object.entry.name,{}, {},&measured);
        exact={};exact.bigint_live_bytes=measured.peak_bigint_bytes;
        exact.blob_live_bytes=measured.peak_blob_bytes;exact.list_live_bytes=measured.peak_list_bytes;
        compare(m,*entry,{},exact);
        check(entry->execute({},exact)==expected,"mixed aggregate transfer retains all owned domains");
        --exact.list_live_bytes;compare(m,*entry,{},exact);
    }
}
// The host trace is intentionally external to Value/packed memory.
struct ConsoleTrace {
    std::string bytes;
    std::vector<uint64_t> chunks;
    unsigned fail_at{}, malformed{}; // 1-based failing call; malformed protocol kind
    uint64_t prefix{};
    static int32_t write(void* user,uint32_t stream,const uint8_t* data,uint64_t length,uint64_t* written) {
        auto& trace=*static_cast<ConsoleTrace*>(user);
        if (stream!=SYNTREL_CONSOLE_STDOUT) throw std::runtime_error("wrong console stream");
        trace.chunks.push_back(length);
        if (trace.chunks.size()==trace.fail_at) {
            if (trace.malformed==1) {*written=length+1;return 1;}
            if (trace.malformed==2) {*written=0;return 0;}
            if (trace.malformed==3) return 1; // omitted count
            if (trace.malformed==4) {*written=0;return 7;}
            if (trace.malformed==5) throw std::runtime_error("host callback");
            *written=std::min(trace.prefix,length);
            trace.bytes.append(reinterpret_cast<const char*>(data),*written);
            return 1;
        }
        *written=length;
        trace.bytes.append(reinterpret_cast<const char*>(data),length);
        return 0;
    }
    friend bool operator==(const ConsoleTrace&,const ConsoleTrace&)=default;
};
void console_native(NativeOptimization optimization) {
    auto m=hir::compile(frontend::parse(R"LANG(
function line(text: Text) -> Result[Unit, ConsoleError]:
    return console.write_line(text)

function direct(text: Text) -> Result[Unit, ConsoleError]:
    return console.write(text = text)

function deferred(text: Text) -> Result[Unit, ConsoleError]:
    defer:
        ignore console.write_line("cleanup")
    console.write(text)?
    return Ok(())

function critical(text: Text) -> Result[Unit, ConsoleError]:
    defer:
        ignore console.write_line("not reached")
    console.write(text)?
    assert false
    return Ok(())

function routed(text: Text) -> Result[Unit, ConsoleError]:
    val prefix = ">"
    val callback: (Text) -> Result[Unit, ConsoleError] effects [io] = value => line(prefix + value)
    return callback(text)

function twice(text: Text) -> Result[Unit, ConsoleError]:
    ignore console.write(text)
    return console.write(text)

function pure() -> UInt[8]:
    effects [io]
    return 7
)LANG","console.lsyn"));
    check(m.function("line").inferred_effects==effect_io && m.function("routed").inferred_effects==effect_io &&
        m.function("pure").inferred_effects==0,"console effect inference across direct and indirect calls");
    auto pure=emit_llvm_ir(m,"pure",NativeOptions{{},optimization});
    check(!pure.entry.io_runtime && !pure.entry.blob_runtime && pure.text.find("syntrel_console_")==std::string::npos,
        "declared IO upper bound alone does not link runtime");
    Loaded line(m,"line",optimization), direct(m,"direct",optimization), deferred(m,"deferred",optimization),
        critical(m,"critical",optimization), routed(m,"routed",optimization), twice(m,"twice",optimization);
    check(line.object.entry.io_runtime && line.object.entry.blob_runtime && !line.object.entry.list_runtime &&
        !line.object.entry.bigint_runtime && line.invoke_io,"console-only artifact excludes List and BigInt domains");
    check(routed.object.entry.io_runtime && routed.object.entry.list_runtime,"closure environment carries invocation capability implicitly");
    auto run=[&](const Loaded& loaded,std::string text,ConsoleTrace spec,ExecutionLimits limits={},bool sink_present=true) {
        std::vector<Value> args{Value::blob(Type::text(),std::move(text))};
        ConsoleTrace a=spec,b=spec,c=spec;
        syntrel_console_sink sa{&a,&ConsoleTrace::write},sb{&b,&ConsoleTrace::write},sc{&c,&ConsoleTrace::write};
        ExecutionMetrics am,cm;
        uint64_t written=UINT64_MAX,pb=0,pl=0,lw=0;
        auto interpreter=capture([&]{return interpret(m,loaded.object.entry.name,args,limits,&am,sink_present?&sa:nullptr);});
        auto native=capture([&]{return loaded.execute(args,limits,nullptr,&pb,&pl,&lw,sink_present?&sb:nullptr,&written);});
        auto jit=capture([&]{return loaded.jit->execute(args,limits,&cm,sink_present?&sc:nullptr);});
        check(interpreter==native && interpreter==jit,"console outcome/diagnostic parity");
        check(a==b && a==c && am.io_written_bytes==written && written==cm.io_written_bytes &&
              written==a.bytes.size(),"console exact trace and accepted byte metric parity");
        if (std::holds_alternative<Value>(interpreter))
            check(am.peak_blob_bytes==pb && cm.peak_blob_bytes==pb &&
                am.peak_list_bytes==pl && cm.peak_list_bytes==pl && am.list_work_bytes==lw && cm.list_work_bytes==lw,
                "console operation does not allocate a newline Text or change dynamic payload accounting");
        return std::pair{interpreter,a};
    };
    auto ok=[](const Outcome& o) {return std::get<Value>(o).bits.getZExtValue()==0;};
    auto err=[](const Outcome& o,unsigned tag,uint64_t count=0) {
        const auto& v=std::get<Value>(o);
        return v.bits.getZExtValue()==1 && v.elements[0].bits.getZExtValue()==tag &&
            (!tag || v.elements[0].elements[0].bits.getZExtValue()==count);
    };
    auto text=std::string("é",2)+std::string("\0Z",2);
    auto [success,trace]=run(line,text,{});
    check(ok(success) && trace.bytes==text+"\n" && trace.chunks==std::vector<uint64_t>{4,1},"UTF-8, NUL and LF");
    auto [empty,empty_trace]=run(direct,"",{}, {},false);
    check(ok(empty) && empty_trace.chunks.empty(),"empty write is a no-op without sink");
    auto [unavailable,unavailable_trace]=run(line,"",{}, {},false);
    check(err(unavailable,0) && unavailable_trace.chunks.empty(),"empty line needs sink");
    auto [newline,newline_trace]=run(line,"",{});
    check(ok(newline) && newline_trace.bytes=="\n" && newline_trace.chunks==std::vector<uint64_t>{1},"empty line writes LF only");
    ConsoleTrace first;first.fail_at=1;first.prefix=1;
    auto [partial,partial_trace]=run(line,text,first);
    check(err(partial,1,1) && partial_trace.bytes==text.substr(0,1) && partial_trace.chunks.size()==1,"partial UTF-8 prefix, no LF on failure");
    ConsoleTrace second;second.fail_at=2;second.prefix=0;
    auto [lf_failed,lf_trace]=run(line,text,second);
    check(err(lf_failed,1,4) && lf_trace.bytes==text,"LF failure reports cumulative prefix");
    second.prefix=1;
    auto [fully_failed,fully_trace]=run(line,text,second);
    check(err(fully_failed,1,5) && fully_trace.bytes==text+"\n","sink may fail after accepting full chunk");
    ExecutionLimits exact;exact.io_bytes=5;
    check(ok(run(line,text,{},exact).first),"exact console byte budget");
    exact.io_bytes=4;
    auto [over,over_trace]=run(line,text,{},exact);
    check(std::get<Failure>(over).code=="E_LIMIT" && over_trace.chunks.empty(),"whole line atomic budget preflight");
    exact.io_bytes=7;
    auto [attempted,attempted_trace]=run(twice,text,first,exact);
    check(std::get<Failure>(attempted).code=="E_LIMIT" && attempted_trace.bytes==text.substr(0,1),
        "failed attempts do not refund console budget");
    auto [cleanup,cleanup_trace]=run(deferred,text,first);
    check(err(cleanup,1,1) && cleanup_trace.bytes==text.substr(0,1)+"cleanup\n","ordinary Err executes defer after partial write");
    for (unsigned kind=1;kind<=5;++kind) {
        auto bad=first;bad.malformed=kind;
        auto [protocol,bad_trace]=run(deferred,text,bad);
        check(std::get<Failure>(protocol).code=="E_IO_PROTOCOL" && bad_trace.chunks.size()==1,
            "bad sink is critical, no user defer");
    }
    auto bad_lf=second;bad_lf.malformed=3;
    auto [protocol_lf,protocol_lf_trace]=run(line,text,bad_lf);
    check(std::get<Failure>(protocol_lf).code=="E_IO_PROTOCOL" && protocol_lf_trace.bytes==text,
        "protocol failure retains previous confirmed chunks");
    ExecutionLimits none;none.io_bytes=0;
    check(err(run(line,text,{},none,false).first,0),"unavailable capability does not consume budget");
    auto [asserted,assert_trace]=run(critical,text,{});
    check(std::get<Failure>(asserted).code=="E_ASSERT" && assert_trace.bytes==text,"critical failure preserves accepted bytes but skips defer");
    auto [via_closure,closure_trace]=run(routed,text,{});
    check(ok(via_closure) && closure_trace.bytes==">"+text+"\n","capability flows through escaping closure and ordinary call");
    // Native host buffer failure after emission is atomic for the packed
    // output only, not for the external sink. Err with payload exceeds min.
    auto packed=pack_arguments(line.object.entry,{Value::blob(Type::text(),text)});
    std::vector<uint8_t> small(line.object.entry.result_bytes,0xa5);
    auto original=small;uint32_t site_id=99;uint64_t written=99;
    ConsoleTrace sink_trace=first;syntrel_console_sink sink{&sink_trace,&ConsoleTrace::write};
    auto code=line.invoke_io(packed.data(),packed.size(),small.data(),small.size(),1000,16,1024,4096,1024,4096,
        16,4096,4096,nullptr,nullptr,nullptr,nullptr,&sink,1024,&written,&site_id);
    check(code==SYNTREL_OUTPUT_SIZE && site_id==0 && small==original && written==1 && sink_trace.bytes.size()==1,
          "native result buffer failure preserves packed sentinel but not external bytes");
    // Early wire rejection resets the per-invocation counter; it cannot
    // execute any sink callback. Reuse the same native/JIT program.
    auto capacity=native_result_capacity(line.object.entry);
    std::vector<uint8_t> output(capacity,0xa5),saved=output;
    sink_trace={};written=99;site_id=99;
    code=line.invoke_io(packed.data(),packed.size()-1,output.data(),output.size(),1000,16,1024,4096,1024,4096,
        16,4096,4096,nullptr,nullptr,nullptr,nullptr,&sink,1024,&written,&site_id);
    check(code==SYNTREL_BAD_ARGUMENT && written==0 && sink_trace.chunks.empty() && output==saved,
          "malformed raw input does not invoke capability and resets counter");
    syntrel_console_sink absent{&sink_trace,nullptr};written=99;site_id=99;
    code=line.invoke_io(packed.data(),packed.size(),output.data(),output.size(),1000,16,1024,4096,1024,4096,
        16,4096,4096,nullptr,nullptr,nullptr,nullptr,&absent,1024,&written,&site_id);
    auto absent_native=unpack_result(line.object.entry,output);
    ExecutionMetrics absent_metrics;
    auto absent_jit=line.jit->execute({Value::blob(Type::text(),text)},{},&absent_metrics,&absent);
    auto absent_interp=interpret(m,"line",{Value::blob(Type::text(),text)},{},nullptr,&absent);
    check(code==SYNTREL_OK && !site_id && !written && !absent_metrics.io_written_bytes &&
        err(Outcome{absent_native},0) && absent_native==absent_jit && absent_jit==absent_interp,
        "null callback is typed Unavailable in all modes");

}

void formatted_native(NativeOptimization optimization) {
    auto module=source_program(R"LANG(function fixed(a: Int[127], b: UInt[127], sign: Bool) -> Text:
    return f"{a}/{b}/{sign}"
function wide(a: Int) -> Text:
    return f"{a}"
function join(a: Text) -> Text:
    return f"{a}{a}"
function step(inout n: Int[8]) -> Int[8]:
    n += 1
    return n
function change(inout word: Text) -> Text:
    word = "b"
    return "c"
function order() -> Text:
    var n: Int[8] = 0
    var word = "a"
    return f"{step(inout n)}:{step(inout n)}:{n}:{word}{change(inout word)}{word}"
)LANG");
    Loaded fixed(module,"fixed",optimization);
    auto signed_type=Type::integer(127);
    auto unsigned_type=Type::natural(127);
    auto minimum=Value::integer(signed_type,llvm::APInt::getSignedMinValue(127));
    auto maximum=Value::integer(unsigned_type,llvm::APInt::getMaxValue(127));
    check(fixed.object.entry.blob_runtime && !fixed.object.entry.bigint_runtime,
          "fixed formatting requires only Blob runtime");
    auto args=std::vector<Value>{minimum,maximum,Value::boolean(true)};
    compare(module,fixed,args);
    check(fixed.execute(args).data==minimum.str()+"/"+maximum.str()+"/true","odd-width decimal with signed minimum");
    Loaded wide(module,"wide",optimization);
    for (const auto& num:{"0","-1","1234567890123456789012345678901234567890","-1000000002000000003"}) {
        auto value=numeric::parse_integer(num);
        compare(module,wide,{value});
        check(wide.execute({value}).data==value.str(),"arbitrary decimal text");
    }
    auto boundary=Value::big_integer(llvm::APInt::getSignedMinValue(65536));
    compare(module,wide,{boundary});
    check(wide.execute({boundary}).data==boundary.str(),"default Int limit still renders exactly");
    ExecutionLimits room;
    room.bigint_bits=65538;
    auto over=Value::big_integer(llvm::APInt::getOneBitSet(65538,65536));
    compare(module,wide,{over},room);
    check(wide.execute({over},room).data==over.str(),"render beyond former decimal ceiling");
    Loaded join(module,"join",optimization);
    auto text=Value::blob(Type::text(),"byte");
    compare(module,join,{text});
    ExecutionLimits exact;
    exact.blob_bytes=8;exact.blob_live_bytes=12;
    compare(module,join,{text},exact);
    --exact.blob_live_bytes;
    compare(module,join,{text},exact);
    reject("E_LIMIT",[&]{join.execute({text},exact);});
    exact.blob_live_bytes=12;--exact.blob_bytes;
    compare(module,join,{text},exact);
    reject("E_LIMIT",[&]{join.execute({text},exact);});
    Loaded order(module,"order",optimization);
    compare(module,order,{});
    check(order.execute({}).data=="1:2:2:acb","fields evaluate once in source order and snapshot prior Text reads");
}
void process_native(NativeOptimization optimization) {
    check(list_base_charge(Type::text(),0)==list_logical_header_charge &&
        list_base_charge(Type::text(),1)==list_logical_header_charge+list_logical_slot_base_charge,
        "standalone argv List[Text] preflight uses the same logical charge");
    auto source=std::string(R"LANG(@entry
function launch(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    console.write_line(args[0])?
    if args[0] == "abort":
        assert false, "stop"
    return Ok(ExitStatus(255))
)LANG");
    auto module=hir::compile(frontend::parse(source,"process.lsyn"));
    auto packed=[](std::string_view text) {
        std::vector<uint8_t> wire(16,0);
        wire[0]=1;wire[8]=static_cast<uint8_t>(text.size());
        wire.insert(wire.end(),text.begin(),text.end());return wire;
    };
    auto wire=packed("hello");
    auto abort=packed("abort");
    auto verify_layout=[&](NativeOptions options) {
        auto artifact=emit_process_object(module,options,{"process.lsyn",source});
        check(artifact.list_runtime && artifact.blob_runtime && artifact.io_runtime,"process artifact inventory");
        Temp temp;
        auto object=temp.path("process.o");
        write_file(object,llvm::StringRef(reinterpret_cast<const char*>(artifact.object.data()),artifact.object.size()));
#if defined(__APPLE__)
        auto library=temp.path("process.dylib");
        std::string flag="-dynamiclib";
#else
        auto library=temp.path("process.so");
        std::string flag="-shared";
#endif
        std::vector<std::string> link{flag,object,LANG_LIST_RUNTIME,LANG_BLOB_RUNTIME,LANG_CONSOLE_RUNTIME};
        if (artifact.bigint_runtime) link.push_back(LANG_BIGINT_RUNTIME);
        link.insert(link.end(),{"-o",library});
        run_command(LANG_TEST_CXX,link);
        auto* raw=dlopen(library.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!raw) throw std::runtime_error(dlerror());
        struct Close {void* handle;~Close(){dlclose(handle);}} close{raw};
        auto entry=reinterpret_cast<syntrel_process_entry_fn>(dlsym(raw,"syntrel_process_entry"));
        auto info=static_cast<const syntrel_process_metadata*>(dlsym(raw,"syntrel_process_info"));
        check(entry && info && (info->flags&(SYNTREL_PROCESS_ARGV|SYNTREL_PROCESS_CONSOLE|SYNTREL_PROCESS_CONSOLE_ERROR))==7 &&
            info->variant_count==2 && info->site_count>0 && info->entry.line==2,"process metadata C layout");
        check(std::string_view(info->error_type.data,info->error_type.size)=="ConsoleError" &&
            std::string_view(info->variants[1].data,info->variants[1].size)=="WriteFailed","process error metadata");
        uint32_t site=99;syntrel_process_outcome outcome{99,99,99};
        ConsoleTrace trace;
        syntrel_console_sink sink{&trace,&ConsoleTrace::write};
        check(entry(wire.data(),wire.size(),&outcome,&site,&sink)==SYNTREL_OK && !site &&
            outcome.kind==SYNTREL_PROCESS_SUCCESS && outcome.detail==255 && !outcome.written &&
            trace.bytes=="hello\n","raw process success status and console");
        site=99;
        check(entry(wire.data(),wire.size(),&outcome,&site,nullptr)==SYNTREL_OK && !site &&
            outcome.kind==SYNTREL_PROCESS_ERR && outcome.detail==0 && !outcome.written,"raw process unavailable projection");
        trace={};trace.fail_at=1;trace.prefix=2;
        check(entry(wire.data(),wire.size(),&outcome,&site,&sink)==SYNTREL_OK && !site &&
            outcome.kind==SYNTREL_PROCESS_ERR && outcome.detail==1 && outcome.written==2 &&
            trace.bytes=="he","raw process partial console error projection");
        auto saved=outcome;trace={};
        check(entry(wire.data(),wire.size()-1,&outcome,&site,&sink)==SYNTREL_BAD_ARGUMENT && !site &&
            outcome.kind==saved.kind && outcome.detail==saved.detail && outcome.written==saved.written && trace.chunks.empty(),
            "raw process invalid packed argv leaves outcome unchanged");
        trace={};
        check(entry(abort.data(),abort.size(),&outcome,&site,&sink)==SYNTREL_ASSERTION && site &&
            outcome.kind==saved.kind && outcome.detail==saved.detail && outcome.written==saved.written &&
            trace.bytes=="abort\n","critical process failure retains external I/O but not outcome");
        check(site<=info->site_count && info->sites[site-1].line==5 &&
            std::string_view(info->sites[site-1].diagnostic.data,info->sites[site-1].diagnostic.size)=="stop",
            "process critical site line and assertion data");
        return info->site_count;
    };
    NativeOptions options{{},optimization};
    auto full=verify_layout(options);
    options.process_limits.steps=UINT64_MAX;
    check(verify_layout(options)<full,"unlimited process emits fewer diagnostic records");
    ConsoleTrace trace;
    syntrel_console_sink sink{&trace,&ConsoleTrace::write};
    auto jit=JitProgram::compile_process(module,NativeOptions{{},optimization});
    ExecutionMetrics process_metrics;
    auto outcome=jit.execute_process(wire,&sink,&process_metrics);
    check(process_metrics.io_written_bytes==6 && process_metrics.peak_blob_bytes>0 &&
          process_metrics.peak_list_bytes>0,"JIT process exposes live peaks and accepted output");
    check(outcome.kind==SYNTREL_PROCESS_SUCCESS && outcome.detail==255 && trace.bytes=="hello\n",
        "same process projection in JIT");
    process_metrics.io_written_bytes=999;
    trace={};reject("E_ASSERT",[&]{jit.execute_process(abort,&sink,&process_metrics);});
    check(process_metrics.io_written_bytes==6,"failed JIT process retains accepted output exactly once");
    check(trace.bytes=="abort\n","JIT critical process trace");
    reject("E_JIT",[&]{jit.execute();});
    check(jit.unload().charged_bytes==0,"process JIT unload");
    reject("E_JIT",[&]{jit.execute_process(wire);});
    auto named=JitProgram::compile(module,"launch",NativeOptions{{},optimization});
    reject("E_JIT",[&]{named.execute_process(wire);});

    auto large=source_program(R"LANG(enum Problem:
    Data(values: List[Text])
@entry
function launch() -> Result[Unit, Problem]:
    var text = "x"
    for i in range(0, 18):
        text += text
    return Err(Problem.Data([text, text]))
)LANG");
    auto expected=interpret(large,"launch");
    check(expected.bits.getZExtValue()==1 &&
        expected.elements[0].elements[0].items()[0].data.size()==262144,"ordinary large error payload");
    auto projected=JitProgram::compile_process(large,NativeOptions{{},optimization});
    auto result=projected.execute_process({});
    check(result.kind==SYNTREL_PROCESS_ERR && result.detail==0 && !result.written,
        "process projection ignores large dynamic error payload");
    auto scalar=source_program("@entry\nfunction launch() -> Result[Unit, Bool]:\n    return Err(false)\n");
    auto pure=emit_process_object(scalar,NativeOptions{{},optimization});
    check(!pure.bigint_runtime && !pure.blob_runtime && !pure.list_runtime && !pure.io_runtime,"pure process needs no payload runtime");
    auto p=JitProgram::compile_process(scalar,NativeOptions{{},optimization});
    auto result2=p.execute_process({},nullptr,&process_metrics);
    check(!process_metrics.io_written_bytes && !process_metrics.peak_list_bytes && !process_metrics.peak_blob_bytes &&
          !process_metrics.list_work_bytes && !process_metrics.peak_bigint_bytes,"scalar JIT resets all process counters");
    check(result2.kind==SYNTREL_PROCESS_ERR && result2.detail==UINT32_MAX && !result2.written,
        "non-enum Err projection uses sentinel");
    auto script=source_program(R"LANG(defer:
    ignore console.write_line("outer")
do:
    defer:
        ignore console.write_line("inner")
    console.write_line("body")?
)LANG");
    auto script_jit=JitProgram::compile_process(script,NativeOptions{{},optimization});
    auto script_object=emit_process_object(script,NativeOptions{{},optimization});
    check(script_object.io_runtime && script_object.blob_runtime && !script_object.list_runtime &&
        !script_object.bigint_runtime && script.entrypoint().parameters.empty(),
        "script process selects only needed runtime domains");
    for (bool fail:{false,true}) {
        ConsoleTrace interpreted,compiled;
        if (fail) {interpreted.fail_at=compiled.fail_at=1;interpreted.prefix=compiled.prefix=1;}
        syntrel_console_sink a{&interpreted,&ConsoleTrace::write},b{&compiled,&ConsoleTrace::write};
        auto actual=interpret(script,script.entrypoint().name,{}, {},nullptr,&a);
        auto result=script_jit.execute_process({},&b);
        check(interpreted==compiled && result.kind==actual.bits.getZExtValue() &&
            interpreted.bytes==(fail?"binner\nouter\n":"body\ninner\nouter\n"),
            "script normal and propagated Err execute defer in LIFO order, interpreter/JIT");
        check(fail?result.detail==1 && result.written==1:result.detail==0 && !result.written,
            "script process projection");
    }
    ConsoleTrace bad;bad.fail_at=1;bad.malformed=1;
    syntrel_console_sink bad_sink{&bad,&ConsoleTrace::write};
    reject("E_IO_PROTOCOL",[&]{script_jit.execute_process({},&bad_sink);});
    check(bad.chunks.size()==1,"critical script failure skips user defer");
    auto no_entry=source_program("function main():\n    pass\n");
    reject("E_ENTRY",[&]{emit_process_object(no_entry);});
    reject("E_ENTRY",[&]{JitProgram::compile_process(no_entry);});
}

void process_cache(NativeOptimization optimization) {
    std::string source=R"LANG(#a
#b
function compute(value: Int[32]) -> Int[32]:
    return value + 1

@entry
function launch():
    val callback: (Int[32]) -> Int[32] effects [] = compute
    assert callback(5) == 6, "checked callback"
)LANG";
    auto compile=[](std::string_view text,std::string_view dead={}) {
        auto program=frontend::parse(text,"app.lsyn");
        auto unrelated=frontend::parse(dead,"unused.lsyn");
        for (auto& fn:unrelated.functions) program.functions.push_back(std::move(fn));
        return hir::compile(program);
    };
    NativeOptions options{{},optimization};
    // The release path must expose the complete call graph to LLVM.
    auto release=emit_process_object(compile(R"LANG(function code() -> ExitStatus:
    return ExitStatus(7)

@entry
function main() -> ExitStatus:
    return code()
)LANG"),options);
    check(release.units.empty(),"one-shot process build must be monolithic");
    auto bytes=llvm::StringRef(reinterpret_cast<const char*>(release.object.data()),release.object.size());
    auto object=llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(bytes,"release"));
    if (!object) throw std::runtime_error(llvm::toString(object.takeError()));
    unsigned bodies=0;
    for (const auto& symbol:(**object).symbols()) {
        auto name=symbol.getName();
        if (!name) throw std::runtime_error(llvm::toString(name.takeError()));
        if (name->contains("lang.fn.")) ++bodies;
    }
    check(optimization==NativeOptimization::O0?bodies>=2:bodies<2,
          "O2 folds a call across function boundaries in a release object");
    ProcessObjectCache cache(4*1024*1024);
    const auto base=compile(source);
    auto first=cache.compile(base,options,{"app.lsyn",source});
    const auto cost=cache.charged_bytes();
    check(!first.reused && cost>first.artifact->object.capacity() && cost<=4*1024*1024,
          "AOT cache charges the retained object and its validation key");
    auto warm=cache.compile(base,options,{"app.lsyn",source});
    check(warm.reused && warm.artifact==first.artifact,"warm build shares the same emitted object");
    auto unused=compile(source,"function debris() -> Int:\n    return 1000000000000000000000000\n");
    auto ignored=cache.compile(unused,options,{"app.lsyn",source});
    check(ignored.reused && ignored.artifact==warm.artifact && !ignored.artifact->bigint_runtime,
          "adding a dead function does not change AOT output or pull in its runtime");

    auto shifted=source;
    shifted.replace(0,6,"#a #b\n");
    auto relocated=compile(shifted);
    check(base.get()==relocated.get(),"equal-length comment edit leaves verified MIR and byte spans equal");
    auto positions=cache.compile(relocated,options,{"app.lsyn",shifted});
    check(!positions.reused && positions.artifact->object!=first.artifact->object,
          "source line and column changes invalidate embedded process metadata");
    auto fresh=emit_process_object(relocated,options,{"app.lsyn",shifted});
    check(positions.artifact->object==fresh.object,"cached path's regenerated metadata matches a cold object byte for byte");
    check(cache.compile(relocated,options,{"app.lsyn",shifted}).reused,"new coordinates can be cached");

    auto changed=shifted;
    changed[changed.find("value + 1")+8]='2';
    auto reachable=compile(changed);
    auto modified=cache.compile(reachable,options,{"app.lsyn",changed});
    check(!modified.reused && modified.artifact->object!=positions.artifact->object,
          "editing a callee reached through a function reference invalidates its caller's process object");
    auto unsupported=options;
    unsupported.target="wasm32-unknown-unknown";
    reject("E_TARGET",[&]{cache.compile(reachable,unsupported,{"app.lsyn",changed});});
    check(cache.compile(reachable,options,{"app.lsyn",changed}).artifact==modified.artifact,
          "a failed generation cannot replace the last cached object");
    auto cross=options;
    cross.target="x86_64-unknown-linux-musl";
    auto other_target=cache.compile(reachable,cross,{"app.lsyn",changed});
    check(!other_target.reused && other_target.artifact->target==cross.target,"target triple participates in cache validation");
    cache.clear();
    check(cache.charged_bytes()==0 && !first.artifact->object.empty() &&
          !cache.compile(base,options,{"app.lsyn",source}).reused,"reset drops retention while live immutable results stay valid");
    for (auto budget:{std::size_t(0),cost-1}) {
        ProcessObjectCache small(budget);
        for (int i=0;i<2;++i) {
            auto built=small.compile(base,options,{"app.lsyn",source});
            check(!built.reused && small.charged_bytes()==0 && built.artifact->object==first.artifact->object,
                  "zero and insufficient budgets bypass retention with the same object code");
        }
    }

    ProcessObjectCache split(4*1024*1024,true);
    auto initial=split.compile(base,options,{"app.lsyn",source});
    auto tighter=options;
    tighter.process_limits.steps=7;
    auto limited=split.compile(base,tighter,{"app.lsyn",source});
    check(!limited.reused && limited.reused_functions==2 &&
          limited.artifact->units==initial.artifact->units &&
          limited.artifact->object!=initial.artifact->object,
          "changing the step allowance rebuilds only the process wrapper");
    check(split.compile(base,tighter,{"app.lsyn",source}).reused,"same allowance reuses wrapper");
    auto restored=split.compile(base,options,{"app.lsyn",source});
    check(!restored.reused && restored.artifact->object==initial.artifact->object,
          "restoring the allowance reproduces the original object");
    auto moved=split.compile(relocated,options,{"app.lsyn",shifted});
    check(initial.artifact->units.size()==2 && initial.artifact->units==moved.artifact->units &&
          moved.reused_functions==2 && !moved.reused,"coordinate-only edit shares both native bodies");
    auto edit=split.compile(reachable,options,{"app.lsyn",changed});
    check(edit.reused_functions==1 && !edit.reused,"only the changed callback needs machine code");
    auto cold_matches=[&](const ProcessObjectBuild& warm,const VerifiedModule& verified,const std::string& text) {
        ProcessObjectCache cold(4*1024*1024,true);
        auto fresh=cold.compile(verified,options,{"app.lsyn",text});
        const auto& a=*warm.artifact;
        const auto& b=*fresh.artifact;
        check(a.object==b.object && std::equal(a.units.begin(),a.units.end(),b.units.begin(),b.units.end(),
              [](const auto& x,const auto& y){return x->bytes==y->bytes;}),
              "incremental wrapper and function objects match a fresh partitioned build byte for byte");
    };
    cold_matches(moved,relocated,shifted);
    cold_matches(edit,reachable,changed);
    ProcessObjectCache bounded(4*1024*1024,true);
    auto original=bounded.compile(reachable,options,{"app.lsyn",changed});
    const auto full_cost=bounded.charged_bytes();
    bounded.trim_to(full_cost-1);
    check(bounded.charged_bytes()>0 && bounded.charged_bytes()<full_cost,"retain partial function cache");
    auto partial=bounded.compile(reachable,options,{"app.lsyn",changed});
    check(!partial.reused && partial.reused_functions>0,"partial cache must rebuild the wrapper");
    cold_matches(partial,reachable,changed);
    bounded.trim_to(1);
    check(!bounded.charged_bytes(),"tiny cache releases all objects");
    cold_matches(original,reachable,changed);
    std::string ownership=R"LANG(function accepts(text: Text) -> Bool:
    return text == "ok"

@entry
function main():
    assert accepts("ok"), "bad"
)LANG";
    auto owned=compile(ownership);
    split.compile(owned,options,{"app.lsyn",ownership});
    ownership.insert(0,"# shift\n");
    auto shifted_owned=compile(ownership);
    auto replayed=split.compile(shifted_owned,options,{"app.lsyn",ownership});
    check(replayed.reused_functions==2,"copied argument site follows callee span");
    cold_matches(replayed,shifted_owned,ownership);
    ownership.insert(ownership.find("text: Text"),"borrow ");
    auto borrowed=compile(ownership);
    auto changed_mode=split.compile(borrowed,options,{"app.lsyn",ownership});
    check(changed_mode.reused_functions==0,"callee borrowing changes caller transfer code");
    cold_matches(changed_mode,borrowed,ownership);
    split.compile(reachable,options,{"app.lsyn",changed});
    auto foreign=split.compile(reachable,cross,{"app.lsyn",changed});
    check(!foreign.reused_functions && foreign.artifact->target==cross.target,"never reuse bodies across targets");
    ProcessObjectCache compact(cost/2,true);
    auto compact_build=compact.compile(base,options,{"app.lsyn",source});
    check(compact.charged_bytes()>0 && compact.charged_bytes()<=cost/2 &&
          compact.compile(base,options,{"app.lsyn",source}).artifact==compact_build.artifact,
          "session retains native units and wrapper without a copy of the MIR");
    ProcessObjectCache tiny(1,true);
    tiny.compile(base,options,{"app.lsyn",source});
    check(!tiny.charged_bytes() && !tiny.compile(base,options,{"app.lsyn",source}).reused_functions,
          "oversized units bypass retention");

    auto storage_probe=base.get();
    auto entry=std::find_if(storage_probe.functions.begin(),storage_probe.functions.end(),
        [&](const auto& fn){return fn.name==base.entrypoint().name;});
    std::vector<Value> reserved;
    reserved.reserve(20000);
    reserved.push_back(number(U8,1));
    const auto list_type=Type::list(U8);
    entry->blocks.front().instructions.push_back(constant(10000,Value::list(list_type,std::move(reserved))));
    auto large_key=VerifiedModule::verify(std::move(storage_probe));
    ProcessObjectCache small(2*1024*1024);
    auto large=small.compile(large_key,options,{"app.lsyn",source});
    check(!large.artifact->object.empty() && small.charged_bytes()==0 &&
          !small.compile(large_key,options,{"app.lsyn",source}).reused,
          "an oversized retained List backing allocation bypasses cache even with a small encoded object");
}

void cross_fixtures(const std::filesystem::path& dir) {
    auto m=VerifiedModule::verify(program());
    auto t=Type::integer(65);
    auto numeric=VerifiedModule::verify({{dispatch("numeric",t,t,{Op::FloorDiv,Op::Mod,Op::Shl,Op::Shr},t)}});
    auto arbitrary=source_program(R"LANG(function factorial(n: Int) -> Int:
    var result = 1
    var remaining = n
    while remaining > 1:
        result *= remaining
        remaining -= 1
    return result
)LANG");
    auto tuple=source_program(R"LANG(function rotate(p: (Bool, (Int, UInt[3]), Int)) -> (UInt[3], (Int, Int), Bool):
    val (flag, (x, small), y) = p
    return (small, (y, x), flag)
)LANG");
    auto named=source_program(R"LANG(struct Marker:
    pass
struct Pair:
    var x: Int
    y: Int
struct State:
    var pair: Pair
    marker: Marker
    ready: Bool
function shift(p: State, step: Int) -> record(before: State, after: State):
    var changed = p
    changed.pair.x += step
    return record(before = p, after = changed)
)LANG");
    auto enumeration=source_program(R"LANG(enum Packet:
    Empty
    Data(value: Int, flag: Bool)
    Other(pair: (Int, Int))
function transform(p: Packet, delta: Int) -> Packet:
    return match p:
        case Empty:
            Packet.Empty
        case Data(val value, true):
            Packet.Other((value + delta, value))
        case Data(_, false):
            Packet.Empty
        case Other(val pair):
            Packet.Data(pair[0], true)
)LANG");
    auto result=source_program(R"LANG(struct Box[T]:
    value: T
enum Problem:
    Invalid
function check[T](value: T, valid: Bool) -> Result[T, Problem]:
    if valid:
        return Ok(value)
    return Err(Problem.Invalid)
interface Increase[T]:
    function increment(self: Self, delta: T) -> Self
impl[T] Increase[T] for Box[T]:
    function increment(self: Self, delta: T) -> Self:
        return Box(self.value + delta)
function update[X: Increase[T], T](value: X, delta: T) -> X:
    return value.increment(delta)
function report(value: Int[16], valid: Bool) -> Result[Box[Int[16]], Problem]:
    requires value >= (0 as Int[16])
    ensures value != (11 as Int[16])
    assert value != (13 as Int[16]), "unlucky"
    val n = check(value, valid)?
    return Ok(update(Box(n), 1 as Int[16]))

)LANG");
    auto refinements=source_program(R"LANG(distinct type Percent = UInt[8] where value <= 100
struct Span:
    low: Int
    high: Int
    invariant low <= high and low >= -18446744073709551616 and high < 18446744073709551616
function report(raw: UInt[8], low: Int, high: Int) -> record(progress: Percent, span: Span):
    return record(progress = Percent(raw), span = Span(low, high))
)LANG");
    auto conversions=source_program(R"LANG(distinct type Nonnegative = Int where value >= 0
function convert(x: Int) -> (Result[Int[65], ConversionError], Result[Nonnegative, ConversionError]):
    return (x.try_as::[Int[65]](), x.try_as::[Nonnegative]())
)LANG");
    auto creation=source_program(R"LANG(struct Window:
    low: Int
    high: Int
    invariant low <= high
function create(low: Int, high: Int) -> Result[Window, ConstructionError]:
    return Window.try_create(high = high, low = low)
)LANG");
    auto text=source_program(R"LANG(function process(data: Bytes) -> Result[Text, EncodingError]:
    val text = data.decode_utf8()?
    return Ok(text + "!")
)LANG");
    auto mixed_values=source_program(R"LANG(function describe(label: Text, count: Int) -> (Text, Int, Bytes):
    return (label + "!", count + 1, label.encode_utf8())
)LANG");
    auto sequences=source_program(R"LANG(function inspect(text: Text, c: Char, step: Int[16]) -> (Char, Text, Option[Char], UInt[32]):
    return (text[(1 as UInt[8])], text[::step], text.get(9 as UInt[8]), c.code_point())
)LANG");
    auto arrays=source_program(R"LANG(function inspect(a: Array[(UInt[7], Char, Text, Int), 2], i: UInt[8]) -> Option[(UInt[7], Char, Text, Int)]:
    return a.get(i)
)LANG");
    auto indexed_write=source_program(R"LANG(function update(a: Array[Array[UInt[7], 2], 2], row: UInt[8], col: UInt[8], value: UInt[7]) -> Array[Array[UInt[7], 2], 2]:
    var result = a
    result[row][col] = value
    return result
)LANG");
    auto fixed_lists=source_program(R"LANG(function update(a: List[UInt[7]], i: UInt[8], value: UInt[7]) -> List[UInt[7]]:
    var result = a
    result[i] = value
    result.append(value)
    return result[::(-1 as Int[16])]
)LANG");
    auto mixed_lists=source_program(R"LANG(function transform(a: List[(Int, Text, Option[List[UInt[7]]])], i: UInt[8]) -> (List[(Int, Text, Option[List[UInt[7]]])], Bool):
    var values = a
    values.append(values[i])
    return (values, values[i] == values[(values.length() - (1 as UInt[64]))])
)LANG");
    auto iteration=source_program(R"LANG(function inspect(text: Text, data: Bytes, values: List[UInt[7]]) -> (UInt[64], UInt[64], UInt[64]):
    var codepoints: UInt[64] = 0
    var octets: UInt[64] = 0
    var total: UInt[64] = 0
    var retained = values
    for c in text:
        if c == '\0':
            continue
        codepoints += c.code_point() as UInt[64]
    for b in data:
        octets += b as UInt[64]
    for n in retained:
        retained.append(n)
        total += n as UInt[64]
    return (codepoints, octets, total + retained.length())
)LANG");
    auto access=source_program(R"LANG(function count(borrow values: List[Text]) -> UInt[64]:
    return values.length()
function preserve[T](take value: T) -> T:
    return value
function relay[T](take value: T) -> T:
    return preserve(take value)
function advance(inout value: Int) -> Result[Unit, Bool]:
    defer:
        value += 1
    return Err(true)
function retain[T](share input: Shared[T]) -> Shared[T]:
    return input
function unpack_bundle(borrow bundle: (List[Text], Int, UInt[64])) -> (List[Text], Int, UInt[64]):
    effects []
    return bundle
function unpack_reverse(borrow bundle: (List[Text], Int, UInt[64])) -> (List[Text], Int, UInt[64]):
    effects []
    return bundle
function inspect(borrow values: List[Text], start: Int, stop: Int) -> (List[Text], Int, UInt[64]):
    var n = start
    val amount = count(values)
    for _ in range(start, stop):
        val r = advance(inout n)
        defer:
            ignore r
    val shared = Shared((values, n, amount))
    val alias = retain(share shared)
    val other = Shared(alias.get())
    assert shared == alias and shared != other
    val aliases = [shared, alias]
    assert aliases[0] == aliases[1]
    var callback = unpack_bundle
    if amount > 1:
        callback = unpack_reverse
    val capture: (borrow (List[Text], Int, UInt[64])) -> (List[Text], Int, UInt[64]) effects [] = ignored => alias.get()
    val callbacks = [callback, capture]
    val bundle = callbacks[1](alias.get())
    return relay(take bundle)
)LANG");
    auto console=source_program(R"LANG(function output(text: Text) -> Result[Unit, ConsoleError]:
    val prefix = ">"
    val callback: (Text) -> Result[Unit, ConsoleError] effects [io] = value => console.write_line(prefix + value)
    return callback(text)
)LANG");
    auto process=source_program(R"LANG(@entry
function launch(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    if args.length() != 0:
        return Ok(ExitStatus(1))
    console.write_line("cross process")?
    return Ok(ExitStatus(0))
)LANG");
    auto pure_process=source_program("@entry\nfunction launch():\n    pass\n");
    auto implicit_process=source_program("val name = \"cross script\"\nconsole.write_line(name)?\n");
    auto formatted_process=source_program(R"LANG(function wide(x: Int) -> Text:
    return f"{x}"
val fixed: Int[7] = -64
val text = f"{{{fixed}}}: {wide(-1000000002000000003)}"
assert text == "{-64}: -1000000002000000003"
console.write_line(text)?
)LANG");
    auto spin=source_program(R"LANG(@entry
function launch() -> ExitStatus:
    var n: UInt[64] = 5
    while n != 0:
        n = n % 1000003 + 1
    return ExitStatus(1)
)LANG");
    std::filesystem::create_directories(dir);
    std::optional<NativeEntry> reference;
    for (auto target : {"aarch64","x86_64"}) {
        NativeOptions bundle_options;
        bundle_options.target=std::string(target)+"-unknown-linux-musl";
        bundle_options.process_limits.wall_ms=250;
        bundle_options.process_limits.steps=100000000000000;
        const ProcessProfile profiles[]={{"quick","unit"},{"spin","exit"}};
        auto save_bundle=[&](const char* suffix,const ProcessObject& image) {
            write_file((dir/(std::string(target)+suffix)).string(),llvm::StringRef(
                reinterpret_cast<const char*>(image.object.data()),image.object.size()));
        };
        save_bundle("-index.o",emit_bundle_index(profiles,SYNTREL_BUNDLE_GENERIC,bundle_options));
        save_bundle("-quick.o",emit_process_component(pure_process,profiles[0],{},SYNTREL_BUNDLE_GENERIC,bundle_options));
        save_bundle("-spin.o",emit_process_component(spin,profiles[1],{},SYNTREL_BUNDLE_GENERIC,bundle_options));
        for (auto optimization : {NativeOptimization::O0,NativeOptimization::O2}) {
            std::string label=std::string(target)+(optimization==NativeOptimization::O0?"-O0":"-O2");
            auto artifact=emit_object(m,"start",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            if (!reference) reference=artifact.entry;
            else if (*reference!=artifact.entry) throw std::runtime_error("cross diagnostic site map differs");
            write_object((dir/(label+".o")).string(),artifact);
            auto wide=emit_object(numeric,"numeric",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-numeric.o")).string(),wide);
            auto big=emit_object(arbitrary,"factorial",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-bigint.o")).string(),big);
            auto aggregate=emit_object(tuple,"rotate",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-tuple.o")).string(),aggregate);
            auto structure=emit_object(named,"shift",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-named.o")).string(),structure);
            auto sum=emit_object(enumeration,"transform",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-enum.o")).string(),sum);
            auto checked=emit_object(result,"report",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-result.o")).string(),checked);
            auto refined=emit_object(refinements,"report",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-refinement.o")).string(),refined);
            auto converted=emit_object(conversions,"convert",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-conversion.o")).string(),converted);
            auto constructed=emit_object(creation,"create",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            write_object((dir/(label+"-creation.o")).string(),constructed);
            auto blob=emit_object(text,"process",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(blob.entry.blob_runtime && !blob.entry.bigint_runtime,"cross text-only runtime selection");
            write_object((dir/(label+"-blob.o")).string(),blob);
            auto mixed=emit_object(mixed_values,"describe",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(mixed.entry.blob_runtime && mixed.entry.bigint_runtime,"cross mixed runtime selection");
            write_object((dir/(label+"-mixed.o")).string(),mixed);
            auto sequence=emit_object(sequences,"inspect",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(sequence.entry.blob_runtime && !sequence.entry.bigint_runtime,"cross sequence runtime selection");
            write_object((dir/(label+"-sequence.o")).string(),sequence);
            auto array=emit_object(arrays,"inspect",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(array.entry.blob_runtime && array.entry.bigint_runtime,"cross mixed array runtime selection");
            write_object((dir/(label+"-array.o")).string(),array);
            auto update=emit_object(indexed_write,"update",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(!update.entry.blob_runtime && !update.entry.bigint_runtime,"cross indexed write has no runtime");
            write_object((dir/(label+"-indexed-write.o")).string(),update);
            auto fixed_list=emit_object(fixed_lists,"update",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(fixed_list.entry.list_runtime && !fixed_list.entry.bigint_runtime && !fixed_list.entry.blob_runtime,
                "cross fixed List selects only List runtime");
            write_object((dir/(label+"-fixed-list.o")).string(),fixed_list);
            auto mixed_list=emit_object(mixed_lists,"transform",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(mixed_list.entry.list_runtime && mixed_list.entry.bigint_runtime && mixed_list.entry.blob_runtime,
                "cross mixed List selects all required payload domains");
            write_object((dir/(label+"-mixed-list.o")).string(),mixed_list);
            auto loop=emit_object(iteration,"inspect",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(loop.entry.list_runtime && loop.entry.blob_runtime && !loop.entry.bigint_runtime,
                "cross for byte cursor and fixed elements need only List/blob");
            write_object((dir/(label+"-iteration.o")).string(),loop);
            auto access_object=emit_object(access,"inspect",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(access_object.entry.list_runtime && access_object.entry.blob_runtime && access_object.entry.bigint_runtime,
                "cross access and range retain precisely required payload domains");
            write_object((dir/(label+"-access.o")).string(),access_object);
            auto io=emit_object(console,"output",NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(io.entry.io_runtime && io.entry.blob_runtime && io.entry.list_runtime && !io.entry.bigint_runtime,
                "cross closure console uses only needed domains");
            write_object((dir/(label+"-console.o")).string(),io);
            auto process_obj=emit_process_object(process,NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(process_obj.list_runtime && process_obj.blob_runtime && process_obj.io_runtime && !process_obj.bigint_runtime,"cross process inventory");
            write_file((dir/(label+"-process.o")).string(),llvm::StringRef(
                reinterpret_cast<const char*>(process_obj.object.data()),process_obj.object.size()));
            auto pure_obj=emit_process_object(pure_process,NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(!pure_obj.list_runtime && !pure_obj.blob_runtime && !pure_obj.bigint_runtime && !pure_obj.io_runtime,
                "cross pure process no optional domains");
            write_file((dir/(label+"-pure-process.o")).string(),llvm::StringRef(
                reinterpret_cast<const char*>(pure_obj.object.data()),pure_obj.object.size()));
            auto script_obj=emit_process_object(implicit_process,NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(script_obj.blob_runtime && script_obj.io_runtime && !script_obj.bigint_runtime && !script_obj.list_runtime,
                "cross root script uses only Blob and Console");
            write_file((dir/(label+"-script.o")).string(),llvm::StringRef(
                reinterpret_cast<const char*>(script_obj.object.data()),script_obj.object.size()));
            auto formatted_obj=emit_process_object(formatted_process,NativeOptions{std::string(target)+"-unknown-linux-musl",optimization});
            check(formatted_obj.bigint_runtime && formatted_obj.blob_runtime && formatted_obj.io_runtime && !formatted_obj.list_runtime,
                "cross formatted script needs BigInt, Blob and Console");
            write_file((dir/(label+"-formatted.o")).string(),llvm::StringRef(
                reinterpret_cast<const char*>(formatted_obj.object.data()),formatted_obj.object.size()));
        }
    }
    auto find_site=[&](const Span& span,std::string_view function){
        for (std::size_t i=0;i<reference->sites.size();++i)
            if (reference->sites[i].span==span && reference->sites[i].function==function) return i+1;
        throw std::runtime_error("missing expected cross source site");
    };
    std::string driver="#define CALL_SITE "+std::to_string(find_site(call_site,"start"))
        +"\n#define ADD_SITE "+std::to_string(find_site(add_site,"sum"))+"\n";
    driver+=R"C(#include <lang/native_abi.h>
int main(void) {
    uint8_t args[2]={10,0}, out[2]={0,0};
    uint32_t site=99;
    int32_t status=syntrel_entry(args,2,out,2,1000,20,&site);
    if (status || site || out[0]!=55 || out[1]!=0) return 1;
    out[0]=0x55; out[1]=0x55;
    status=syntrel_entry(args,2,out,2,0,20,&site);
    if (status!=SYNTREL_STEP_LIMIT || site!=CALL_SITE || out[0]!=0x55 || out[1]!=0x55) return 2;
    status=syntrel_entry(args,2,out,2,1000,1,&site);
    if (status!=SYNTREL_DEPTH_LIMIT || site!=CALL_SITE || out[0]!=0x55 || out[1]!=0x55) return 3;
    args[0]=0xe8; args[1]=0x03; /* 1000 */
    status=syntrel_entry(args,2,out,2,1000,20,&site);
    if (status!=SYNTREL_OVERFLOW || site!=ADD_SITE || out[0]!=0x55 || out[1]!=0x55) return 4;
    return 0;
}
)C";
    write_file((dir/"driver.c").string(),driver);
    write_file((dir/"numeric_driver.c").string(),R"C(#include <lang/native_abi.h>
#include <string.h>
static const uint8_t neg5[9]={251,255,255,255,255,255,255,255,1};
static const uint8_t neg3[9]={253,255,255,255,255,255,255,255,1};
static const uint8_t neg1[9]={255,255,255,255,255,255,255,255,1};
static const uint8_t min[9]={0,0,0,0,0,0,0,0,1};
static const uint8_t zero[9]={0},one[9]={1},two[9]={2},far[9]={65};
int main(void) {
    uint8_t args[19]={0}, out[9]={0};
    uint32_t site=99;
    memcpy(args+1,neg5,9); memcpy(args+10,two,9);
    if (syntrel_entry(args,19,out,9,1000,20,&site) || site || memcmp(out,neg3,9)) return 1;
    args[0]=1;
    if (syntrel_entry(args,19,out,9,1000,20,&site) || site || memcmp(out,one,9)) return 2;
    memcpy(args+1,min,9); memcpy(args+10,neg1,9); args[0]=0;
    if (syntrel_entry(args,19,out,9,1000,20,&site)!=SYNTREL_OVERFLOW || !site || memcmp(out,one,9)) return 3;
    args[0]=1;
    if (syntrel_entry(args,19,out,9,1000,20,&site) || site || memcmp(out,zero,9)) return 4;
    memcpy(args+10,zero,9);
    if (syntrel_entry(args,19,out,9,1000,20,&site)!=SYNTREL_DIVIDE_ZERO || !site || memcmp(out,zero,9)) return 5;
    args[0]=2; memcpy(args+1,one,9); memcpy(args+10,far,9);
    if (syntrel_entry(args,19,out,9,1000,20,&site)!=SYNTREL_OVERFLOW || !site || memcmp(out,zero,9)) return 6;
    args[0]=3; memcpy(args+1,neg1,9);
    if (syntrel_entry(args,19,out,9,1000,20,&site) || site || memcmp(out,neg1,9)) return 7;
    memcpy(args+10,neg1,9);
    if (syntrel_entry(args,19,out,9,1000,20,&site)!=SYNTREL_NEGATIVE_SHIFT || !site || memcmp(out,neg1,9)) return 8;
    return 0;
}
)C");
    ExecutionMetrics metrics;
    auto expected=interpret(arbitrary,"factorial",{big(30)},{},&metrics);
    check(expected.str()=="265252859812191058636308480000000","cross arbitrary expected result");
    std::string big_driver="#define EXPECTED_PEAK "+std::to_string(metrics.peak_bigint_bytes)+"\n";
    big_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
static const uint8_t input[]={6,0,0,0,30};
static const uint8_t expected[]={109,0,0,0,0,0,0,0x54,0xdd,0xf5,0x5d,0x86,0x96,0x0f,0x37,0xf6,0x13,0x0d};
int main(void) {
    uint8_t out[64], unchanged[64];
    uint32_t site=99;
    uint64_t peak=0;
    memset(out,0x55,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000000,1024,65536,8*1024*1024,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(out,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof out;++i) if (out[i]!=0x55) return 2;
    memset(out,0x55,sizeof out); memcpy(unchanged,out,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000000,1024,32,1024,&peak,&site)!=SYNTREL_BIGINT_BITS
        || !site || memcmp(out,unchanged,sizeof out)) return 3;
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000000,1024,65536,16,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || !site || memcmp(out,unchanged,sizeof out)) return 4;
    if (syntrel_entry_big(input,sizeof input,out,5,1000000,1024,65536,1024,&peak,&site)!=SYNTREL_OUTPUT_SIZE
        || memcmp(out,unchanged,sizeof out)) return 5;
    return 0;
}
)C";
    write_file((dir/"bigint_driver.cpp").string(),big_driver);
    ExecutionMetrics tuple_metrics;
    auto input=Value::tuple({Value::boolean(true),Value::tuple({big(300),number(Type::natural(3),5)}),big(-7)});
    auto rotated=interpret(tuple,"rotate",{input},{},&tuple_metrics);
    check(rotated.str()=="(5, (-7, 300), true)","cross tuple independent value");
    std::string tuple_driver="#define EXPECTED_PEAK "+std::to_string(tuple_metrics.peak_bigint_bytes)+"\n";
    tuple_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
static const uint8_t input[]={1,10,0,0,0,44,1,5,4,0,0,0,9};
static const uint8_t expected[]={5,4,0,0,0,9,10,0,0,0,44,1,1};
int main(void) {
    uint8_t out[32], unchanged[32];
    uint32_t site=99; uint64_t peak=0;
    memset(out,0x55,sizeof out); memcpy(unchanged,out,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(out,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof out;++i) if (out[i]!=0x55) return 2;
    memcpy(out,unchanged,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,12,1000,20,1024,4096,&peak,&site)!=SYNTREL_OUTPUT_SIZE
        || memcmp(out,unchanged,sizeof out)) return 3;
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,EXPECTED_PEAK-1,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || memcmp(out,unchanged,sizeof out)) return 4;
    return 0;
}
)C";
    write_file((dir/"tuple_driver.cpp").string(),tuple_driver);
    ExecutionMetrics named_metrics;
    const auto& state=named.function("shift").parameters[0].type;
    auto original=Value::product(state,{Value::product(state.elements[0],{big(300),big(-7)}),Value::product(state.elements[1],{}),Value::boolean(true)});
    auto shifted=interpret(named,"shift",{original,big(5)},{},&named_metrics);
    check(shifted.str()=="record(after = State(pair = Pair(x = 305, y = -7), marker = Marker(), ready = true), before = State(pair = Pair(x = 300, y = -7), marker = Marker(), ready = true))","cross nominal update oracle");
    std::string named_driver="#define EXPECTED_PEAK "+std::to_string(named_metrics.peak_bigint_bytes)+"\n";
    named_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
static const uint8_t input[]={10,0,0,0,44,1,4,0,0,0,9,0,1,4,0,0,0,5};
static const uint8_t expected[]={10,0,0,0,49,1,4,0,0,0,9,0,1,10,0,0,0,44,1,4,0,0,0,9,0,1};
int main(void) {
    uint8_t out[64], unchanged[64];
    uint32_t site=99; uint64_t peak=0;
    memset(out,0x55,sizeof out); memcpy(unchanged,out,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(out,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof out;++i) if (out[i]!=0x55) return 2;
    memcpy(out,unchanged,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,24,1000,20,1024,4096,&peak,&site)!=SYNTREL_OUTPUT_SIZE
        || memcmp(out,unchanged,sizeof out)) return 3;
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,EXPECTED_PEAK-1,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || memcmp(out,unchanged,sizeof out)) return 4;
    uint8_t bad[sizeof input]; memcpy(bad,input,sizeof input); bad[11]=1;
    if (syntrel_entry_big(bad,sizeof bad,out,sizeof out,1000,20,1024,4096,&peak,&site)!=SYNTREL_BAD_ARGUMENT
        || memcmp(out,unchanged,sizeof out)) return 5;
    return 0;
}
)C";
    write_file((dir/"named_driver.cpp").string(),named_driver);
    ExecutionMetrics enum_metrics;
    const auto& packet=enumeration.function("transform").result;
    auto transformed=interpret(enumeration,"transform",{Value::variant(packet,1,{big(300),Value::boolean(true)}),big(5)},{},&enum_metrics);
    check(transformed.str()=="Packet.Other(pair = (305, 300))","cross enum oracle");
    std::string enum_driver="#define EXPECTED_PEAK "+std::to_string(enum_metrics.peak_bigint_bytes)+"\n";
    enum_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
static const uint8_t input[]={1,0,0,0,10,0,0,0,44,1,1,4,0,0,0,5};
static const uint8_t expected[]={2,0,0,0,10,0,0,0,49,1,10,0,0,0,44,1};
static const uint8_t empty[]={0,0,0,0,4,0,0,0,5};
int main(void) {
    uint8_t out[64], unchanged[64];
    uint32_t site=99; uint64_t peak=0;
    memset(out,0x55,sizeof out); memcpy(unchanged,out,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(out,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof out;++i) if (out[i]!=0x55) return 2;
    memcpy(out,unchanged,sizeof out);
    if (syntrel_entry_big(input,sizeof input,out,4,1000,20,1024,4096,&peak,&site)!=SYNTREL_OUTPUT_SIZE
        || memcmp(out,unchanged,sizeof out)) return 3;
    if (syntrel_entry_big(input,sizeof input,out,sizeof out,1000,20,1024,EXPECTED_PEAK-1,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || memcmp(out,unchanged,sizeof out)) return 4;
    uint8_t bad[sizeof input]; memcpy(bad,input,sizeof input); bad[0]=3;
    if (syntrel_entry_big(bad,sizeof bad,out,sizeof out,1000,20,1024,4096,&peak,&site)!=SYNTREL_BAD_ARGUMENT
        || memcmp(out,unchanged,sizeof out)) return 5;
    if (syntrel_entry_big(empty,sizeof empty,out,sizeof out,1000,20,1024,64,&peak,&site)
        || site || memcmp(out,empty,4) || out[4]!=0x55) return 6;
    return 0;
}
)C";
    write_file((dir/"enum_driver.cpp").string(),enum_driver);
    write_file((dir/"result_driver.c").string(),R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    uint8_t input[]={42,0,1}, out[8], saved[8];
    const uint8_t ok[]={0,0,0,0,43,0}, err[]={1,0,0,0,0,0,0,0};
    uint32_t site=99;
    memset(out,0x55,sizeof out);
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site) || site
        || memcmp(out,ok,sizeof ok) || out[6]!=0x55) return 1;
    input[2]=0;
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site) || site
        || memcmp(out,err,sizeof err)) return 2;
    memcpy(saved,out,sizeof out);
    if (syntrel_entry(input,sizeof input,out,7,1000,20,&site)!=SYNTREL_OUTPUT_SIZE
        || memcmp(out,saved,sizeof out)) return 3;
    input[0]=0xff; input[1]=0x7f; input[2]=1;
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site)!=SYNTREL_OVERFLOW
        || !site || memcmp(out,saved,sizeof out)) return 4;
    input[0]=0xff; input[1]=0xff;
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site)!=SYNTREL_PRECONDITION
        || !site || memcmp(out,saved,sizeof out)) return 5;
    input[0]=13; input[1]=0;
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site)!=SYNTREL_ASSERTION
        || !site || memcmp(out,saved,sizeof out)) return 6;
    input[0]=11; input[2]=0;
    if (syntrel_entry(input,sizeof input,out,sizeof out,1000,20,&site)!=SYNTREL_POSTCONDITION
        || !site || memcmp(out,saved,sizeof out)) return 7;
    return 0;
}
)C");
    ExecutionMetrics refinement_metrics;
    auto refined=interpret(refinements,"report",{number(U8,100),big(-1),big(1)},{},&refinement_metrics);
    check(refined.str()=="record(progress = Percent(100), span = Span(low = -1, high = 1))","cross refinement oracle");
    std::string refinement_driver="#define EXPECTED_PEAK "+std::to_string(refinement_metrics.peak_bigint_bytes)+"\n";
    refinement_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    uint8_t input[]={100,1,0,0,0,1,2,0,0,0,1};
    uint8_t output[64], saved[64];
    uint32_t site=99; uint64_t peak=0;
    memset(output,0xa5,sizeof output); memcpy(saved,output,sizeof output);
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(output,input,sizeof input)) return 1;
    for (unsigned i=sizeof input;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    input[0]=101;
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,4096,&peak,&site)!=SYNTREL_CONSTRAINT
        || !site || memcmp(output,saved,sizeof output)) return 3;
    // high = +2^64, canonical signed width 66, falls outside the invariant.
    const uint8_t high[]={100,1,0,0,0,1,66,0,0,0,0,0,0,0,0,0,0,0,1};
    if (syntrel_entry_big(high,sizeof high,output,sizeof output,1000,20,128,4096,&peak,&site)!=SYNTREL_INVARIANT
        || !site || memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"refinement_driver.cpp").string(),refinement_driver);
    ExecutionMetrics conversion_metrics;
    auto converted=interpret(conversions,"convert",{big(42)},{},&conversion_metrics);
    check(converted.str()=="(Result[Int[65], ConversionError].Ok(value = 42), Result[Nonnegative, ConversionError].Ok(value = Nonnegative(42)))","cross conversion oracle");
    std::string conversion_driver="#define EXPECTED_PEAK "+std::to_string(conversion_metrics.peak_bigint_bytes)+"\n";
    conversion_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    const uint8_t input[]={7,0,0,0,42};
    const uint8_t expected[]={0,0,0,0, 42,0,0,0,0,0,0,0,0, 0,0,0,0, 7,0,0,0,42};
    const uint8_t negative[]={1,0,0,0,1};
    const uint8_t neg_expected[]={0,0,0,0, 255,255,255,255,255,255,255,255,1, 1,0,0,0, 1,0,0,0};
    const uint8_t huge[]={66,0,0,0,0,0,0,0,0,0,0,0,1};
    const uint8_t huge_expected[]={1,0,0,0,0,0,0,0, 0,0,0,0, 66,0,0,0,0,0,0,0,0,0,0,0,1};
    uint8_t output[64], saved[64];
    uint32_t site=99; uint64_t peak=0;
    memset(output,0xa5,sizeof output); memcpy(saved,output,sizeof output);
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_big(negative,sizeof negative,output,sizeof output,1000,20,128,8,&peak,&site)
        || site || peak!=8 || memcmp(output,neg_expected,sizeof neg_expected)) return 3;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_big(huge,sizeof huge,output,sizeof output,1000,20,128,4096,&peak,&site)
        || site || memcmp(output,huge_expected,sizeof huge_expected)) return 4;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,EXPECTED_PEAK-1,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || !site || memcmp(output,saved,sizeof output)) return 5;
    return 0;
}
)C";
    write_file((dir/"conversion_driver.cpp").string(),conversion_driver);
    ExecutionMetrics creation_metrics;
    auto created=interpret(creation,"create",{big(1),big(2)},{},&creation_metrics);
    check(created.str()=="Result[Window, ConstructionError].Ok(value = Window(low = 1, high = 2))","cross checked product oracle");
    std::string creation_driver="#define EXPECTED_PEAK "+std::to_string(creation_metrics.peak_bigint_bytes)+"\n";
    creation_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    const uint8_t input[]={2,0,0,0,1, 3,0,0,0,2};
    const uint8_t expected[]={0,0,0,0, 2,0,0,0,1, 3,0,0,0,2};
    const uint8_t invalid[]={3,0,0,0,2, 2,0,0,0,1};
    const uint8_t err[]={1,0,0,0, 1,0,0,0};
    uint8_t output[64], saved[64];
    uint32_t site=99; uint64_t peak=0;
    memset(output,0xa5,sizeof output); memcpy(saved,output,sizeof output);
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,4096,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_big(invalid,sizeof invalid,output,sizeof output,1000,20,128,16,&peak,&site)
        || site || peak!=16 || memcmp(output,err,sizeof err)) return 3;
    for (unsigned i=sizeof err;i<sizeof output;++i) if (output[i]!=0xa5) return 4;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_big(input,sizeof input,output,sizeof output,1000,20,128,EXPECTED_PEAK-1,&peak,&site)!=SYNTREL_BIGINT_MEMORY
        || !site || memcmp(output,saved,sizeof output)) return 5;
    return 0;
}
)C";
    write_file((dir/"creation_driver.cpp").string(),creation_driver);
    ExecutionMetrics blob_metrics;
    auto processed=interpret(text,"process",{Value::blob(Type::bytes(),"é")},{},&blob_metrics);
    check(processed.elements[0].data=="é!","cross text value oracle");
    ExecutionMetrics err_metrics;
    auto rejected=interpret(text,"process",{Value::blob(Type::bytes(),"\xff")},{},&err_metrics);
    check(!rejected.bits.isZero() && rejected.elements[0].elements[0].bits.isZero(),"cross malformed UTF-8 oracle");
    std::string blob_driver="#define EXPECTED_PEAK "+std::to_string(blob_metrics.peak_blob_bytes)+"\n#define ERR_PEAK "+std::to_string(err_metrics.peak_blob_bytes)+"\n";
    blob_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    const uint8_t input[]={2,0,0,0,0,0,0,0,0xc3,0xa9};
    const uint8_t expected[]={0,0,0,0,3,0,0,0,0,0,0,0,0xc3,0xa9,'!'};
    const uint8_t invalid[]={1,0,0,0,0,0,0,0,0xff};
    const uint8_t err[]={1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8_t output[64], saved[64];
    uint32_t site=99;uint64_t peak=0;
    memset(output,0xa5,sizeof output);memcpy(saved,output,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,0,0,128,128,0,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_values(invalid,sizeof invalid,output,sizeof output,1000,20,0,0,128,ERR_PEAK,0,&peak,&site)
        || site || peak!=ERR_PEAK || memcmp(output,err,sizeof err)) return 3;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,0,0,128,EXPECTED_PEAK-1,0,&peak,&site)
        !=SYNTREL_BLOB_MEMORY || !site || memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"blob_driver.cpp").string(),blob_driver);
    ExecutionMetrics mixed_metrics;
    auto described=interpret(mixed_values,"describe",{Value::blob(Type::text(),"é"),big(41)},{},&mixed_metrics);
    check(described.elements[0].data=="é!" && described.elements[1].str()=="42","cross mixed value oracle");
    std::string mixed_driver="#define BIG_PEAK "+std::to_string(mixed_metrics.peak_bigint_bytes)+"\n#define BLOB_PEAK "+std::to_string(mixed_metrics.peak_blob_bytes)+"\n";
    mixed_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    const uint8_t input[]={2,0,0,0,0,0,0,0,0xc3,0xa9,7,0,0,0,41};
    const uint8_t expected[]={3,0,0,0,0,0,0,0,0xc3,0xa9,'!',7,0,0,0,42,2,0,0,0,0,0,0,0,0xc3,0xa9};
    uint8_t output[64],saved[64];
    uint32_t site=99;uint64_t big=0,blob=0;
    memset(output,0xa5,sizeof output);memcpy(saved,output,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,4096,&big,&blob,&site)
        || site || big!=BIG_PEAK || blob!=BLOB_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,BIG_PEAK-1,128,4096,&big,&blob,&site)
        !=SYNTREL_BIGINT_MEMORY || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,BLOB_PEAK-1,&big,&blob,&site)
        !=SYNTREL_BLOB_MEMORY || memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"mixed_driver.cpp").string(),mixed_driver);
    ExecutionMetrics sequence_metrics;
    auto sliced=interpret(sequences,"inspect",{Value::blob(Type::text(),"aé😀"),Value::character(0x1f600),number(I,65535)},{},&sequence_metrics);
    check(sliced.elements[0]==Value::character(233) && sliced.elements[1].data=="😀éa" &&
        sliced.elements[2].bits.isZero() && sliced.elements[3].bits.getZExtValue()==0x1f600,"cross sequence oracle");
    std::string sequence_driver="#define EXPECTED_PEAK "+std::to_string(sequence_metrics.peak_blob_bytes)+"\n";
    sequence_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    uint8_t input[]={7,0,0,0,0,0,0,0,'a',0xc3,0xa9,0xf0,0x9f,0x98,0x80,0,0xf6,1,0xff,0xff};
    const uint8_t expected[]={0xe9,0,0,7,0,0,0,0,0,0,0,0xf0,0x9f,0x98,0x80,0xc3,0xa9,'a',0,0,0,0,0,0xf6,1,0};
    uint8_t output[64],saved[64];
    uint32_t site=99;uint64_t peak=0;
    memset(output,0xa5,sizeof output);memcpy(saved,output,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,0,0,128,128,0,&peak,&site)
        || site || peak!=EXPECTED_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    input[18]=input[19]=0;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,0,0,128,128,0,&peak,&site)
        !=SYNTREL_SLICE_STEP || !site || memcmp(output,saved,sizeof output)) return 3;
    input[16]=0xd8;input[17]=0;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,0,0,128,128,0,&peak,&site)
        !=SYNTREL_BAD_ARGUMENT || memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"sequence_driver.cpp").string(),sequence_driver);
    auto array_type=arrays.function("inspect").parameters[0].type;
    auto first=Value::tuple({number(Type::natural(7),1),Value::character(233),Value::blob(Type::text(),"é"),big(42)});
    auto second=Value::tuple({number(Type::natural(7),2),Value::character(0x1f600),Value::blob(Type::text(),"a"),big(-1)});
    auto array_input=Value::array(array_type,{first,second});
    ExecutionMetrics array_metrics,none_metrics;
    auto selected=interpret(arrays,"inspect",{array_input,number(U8,1)},{},&array_metrics);
    auto none=interpret(arrays,"inspect",{array_input,number(U8,2)},{},&none_metrics);
    check(selected.elements[0]==second && none.bits.isZero(),"cross array oracle");
    std::string array_driver="#define BIG_PEAK "+std::to_string(array_metrics.peak_bigint_bytes)+
        "\n#define BLOB_PEAK "+std::to_string(array_metrics.peak_blob_bytes)+
        "\n#define NONE_BIG "+std::to_string(none_metrics.peak_bigint_bytes)+
        "\n#define NONE_BLOB "+std::to_string(none_metrics.peak_blob_bytes)+"\n";
    array_driver+=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    uint8_t input[]={1,0xe9,0,0,2,0,0,0,0,0,0,0,0xc3,0xa9,7,0,0,0,42,
        2,0,0xf6,1,1,0,0,0,0,0,0,0,'a',1,0,0,0,1,1};
    const uint8_t expected[]={1,0,0,0,2,0,0xf6,1,1,0,0,0,0,0,0,0,'a',1,0,0,0,1};
    const uint8_t none[]={0,0,0,0};
    uint8_t output[64],saved[64];
    uint32_t site=99;uint64_t big=0,blob=0;
    memset(output,0xa5,sizeof output);memcpy(saved,output,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,4096,&big,&blob,&site)
        || site || big!=BIG_PEAK || blob!=BLOB_PEAK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,BIG_PEAK-1,128,4096,&big,&blob,&site)
        !=SYNTREL_BIGINT_MEMORY || !site || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,BLOB_PEAK-1,&big,&blob,&site)
        !=SYNTREL_BLOB_MEMORY || !site || memcmp(output,saved,sizeof output)) return 4;
    input[sizeof input-1]=2;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,4096,&big,&blob,&site)
        || site || big!=NONE_BIG || blob!=NONE_BLOB || memcmp(output,none,sizeof none)) return 5;
    for (unsigned i=sizeof none;i<sizeof output;++i) if (output[i]!=0xa5) return 6;
    memcpy(output,saved,sizeof output);input[0]=128;
    if (syntrel_entry_values(input,sizeof input,output,sizeof output,1000,20,128,4096,128,4096,&big,&blob,&site)
        !=SYNTREL_BAD_ARGUMENT || memcmp(output,saved,sizeof output)) return 7;
    return 0;
}
)C";
    write_file((dir/"array_driver.cpp").string(),array_driver);
    const char* update_driver=R"C(#include <lang/native_abi.h>
#include <string.h>
int main(void) {
    uint8_t input[]={1,2,3,4,1,0,42};
    const uint8_t expected[]={1,2,42,4};
    uint8_t output[4],saved[4];
    uint32_t site=99;
    memset(output,0xa5,sizeof output);memcpy(saved,output,sizeof output);
    if (syntrel_entry(input,sizeof input,output,sizeof output,1000,20,&site) ||
        site || memcmp(output,expected,sizeof expected) || input[2]!=3) return 1;
    memcpy(output,saved,sizeof output);
    input[4]=2;
    if (syntrel_entry(input,sizeof input,output,sizeof output,1000,20,&site)!=SYNTREL_INDEX ||
        !site || memcmp(output,saved,sizeof output)) return 2;
    input[4]=1;input[5]=2;
    if (syntrel_entry(input,sizeof input,output,sizeof output,1000,20,&site)!=SYNTREL_INDEX ||
        !site || memcmp(output,saved,sizeof output)) return 3;
    input[5]=0;input[6]=128;
    if (syntrel_entry(input,sizeof input,output,sizeof output,1000,20,&site)!=SYNTREL_BAD_ARGUMENT ||
        memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"indexed_write_driver.c").string(),update_driver);
    auto wire=[](const std::vector<Value>& values) {
        NativeEntry e{};e.name="cross";
        for (const auto& v:values) {e.parameters.push_back(v.type);e.args_bytes+=v.resources().wire_bytes;}
        return pack_arguments(e,values);
    };
    auto byte_array=[](std::string_view name,const std::vector<uint8_t>& bytes) {
        std::string line="static const uint8_t "+std::string(name)+"[]={";
        for (std::size_t i=0;i<bytes.size();++i) {if (i) line+=',';line+=std::to_string(bytes[i]);}
        return line+"};\n";
    };
    auto u7=Type::natural(7);
    auto fixed_input=Value::list(Type::list(u7),{number(u7,1),number(u7,2),number(u7,3)});
    std::vector<Value> fixed_args{fixed_input,number(U8,1),number(u7,42)};
    ExecutionMetrics fixed_list_usage;
    auto fixed_result=interpret(fixed_lists,"update",fixed_args,{},&fixed_list_usage);
    check(fixed_result.str()=="[42, 3, 42, 1]","cross fixed List oracle");
    std::string fixed_list_driver="#include <lang/native_abi.h>\n#include <string.h>\n";
    fixed_list_driver+=byte_array("input",wire(fixed_args))+byte_array("expected",wire({fixed_result}));
    fixed_list_driver+="#define LIST_PEAK "+std::to_string(fixed_list_usage.peak_list_bytes)+
        "\n#define LIST_WORK "+std::to_string(fixed_list_usage.list_work_bytes)+"\n";
    fixed_list_driver+=R"C(int main(void) {
    uint8_t output[sizeof expected+16],saved[sizeof output],bad[sizeof input];
    uint32_t site=99;uint64_t peak=0,work=0;
    memset(saved,0xa5,sizeof saved);memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,0,0,10,LIST_PEAK,LIST_WORK,
        0,0,&peak,&work,&site) || site || peak!=LIST_PEAK || work!=LIST_WORK || memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,0,0,10,LIST_PEAK-1,LIST_WORK,
        0,0,&peak,&work,&site)!=SYNTREL_LIST_MEMORY || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,0,0,10,LIST_PEAK,LIST_WORK-1,
        0,0,&peak,&work,&site)!=SYNTREL_LIST_WORK || !site || memcmp(output,saved,sizeof output)) return 4;
    memcpy(bad,input,sizeof bad);bad[sizeof bad-2]=3;
    if (syntrel_entry_lists(bad,sizeof bad,output,sizeof output,1000,20,0,0,0,0,10,LIST_PEAK,LIST_WORK,
        0,0,&peak,&work,&site)!=SYNTREL_INDEX || !site || memcmp(output,saved,sizeof output)) return 5;
    memcpy(bad,input,sizeof bad);bad[8]=128;
    if (syntrel_entry_lists(bad,sizeof bad,output,sizeof output,1000,20,0,0,0,0,10,LIST_PEAK,LIST_WORK,
        0,0,&peak,&work,&site)!=SYNTREL_BAD_ARGUMENT || peak || work || memcmp(output,saved,sizeof output)) return 6;
    return 0;
}
)C";
    write_file((dir/"fixed_list_driver.cpp").string(),fixed_list_driver);
    auto mixed_type=mixed_lists.function("transform").parameters[0].type;
    auto option=mixed_type.elements[0].elements[2];
    auto mixed_data=Value::list(option.type_arguments[0],{number(u7,7),number(u7,9)});
    auto row1=Value::tuple({big("18446744073709551616"),Value::blob(Type::text(),"é"),Value::variant(option,1,{mixed_data})});
    auto row2=Value::tuple({big(-42),Value::blob(Type::text(),"😀"),Value::variant(option,0,{})});
    std::vector<Value> mixed_args{Value::list(mixed_type,{row1,row2}),number(U8,0)};
    ExecutionMetrics mixed_list_usage;
    auto mixed_result=interpret(mixed_lists,"transform",mixed_args,{},&mixed_list_usage);
    check(mixed_result.elements[0].items().size()==3 && mixed_result.elements[1]==Value::boolean(true),"cross mixed List oracle");
    std::string mixed_list_driver="#include <lang/native_abi.h>\n#include <string.h>\n";
    mixed_list_driver+=byte_array("input",wire(mixed_args))+byte_array("expected",wire({mixed_result}));
    mixed_list_driver+="#define BIG_PEAK "+std::to_string(mixed_list_usage.peak_bigint_bytes)+
        "\n#define BLOB_PEAK "+std::to_string(mixed_list_usage.peak_blob_bytes)+
        "\n#define LIST_PEAK "+std::to_string(mixed_list_usage.peak_list_bytes)+
        "\n#define LIST_WORK "+std::to_string(mixed_list_usage.list_work_bytes)+"\n";
    mixed_list_driver+=R"C(int main(void) {
    uint8_t output[sizeof expected+16],saved[sizeof output],bad[sizeof input];
    uint32_t site=99;uint64_t big=0,blob=0,list=0,work=0;
    memset(saved,0xa5,sizeof saved);memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,128,BIG_PEAK,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site) || site || big!=BIG_PEAK || blob!=BLOB_PEAK || list!=LIST_PEAK || work!=LIST_WORK ||
        memcmp(output,expected,sizeof expected)) return 1;
    for (unsigned i=sizeof expected;i<sizeof output;++i) if (output[i]!=0xa5) return 2;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,128,BIG_PEAK-1,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_BIGINT_MEMORY || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,128,BIG_PEAK,128,BLOB_PEAK-1,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_BLOB_MEMORY || memcmp(output,saved,sizeof output)) return 4;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof expected-1,1000,20,128,BIG_PEAK,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_OUTPUT_SIZE || memcmp(output,saved,sizeof output)) return 5;
    memcpy(bad,input,sizeof bad);bad[8]=0;
    if (syntrel_entry_lists(bad,sizeof bad,output,sizeof output,1000,20,128,BIG_PEAK,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_BAD_ARGUMENT || big || blob || list || work || memcmp(output,saved,sizeof output)) return 6;
    return 0;
}
)C";
    write_file((dir/"mixed_list_driver.cpp").string(),mixed_list_driver);
    std::vector<Value> iteration_args{Value::blob(Type::text(),std::string("a\0",2)+"é😀"),
        Value::blob(Type::bytes(),std::string("\0\xff",2)),fixed_input};
    ExecutionMetrics iteration_usage;
    auto iteration_result=interpret(iteration,"inspect",iteration_args,{},&iteration_usage);
    check(iteration_result.str()=="(128842, 255, 12)","cross built-in iteration oracle");
    std::string iteration_driver="#include <lang/native_abi.h>\n#include <string.h>\n";
    iteration_driver+=byte_array("input",wire(iteration_args))+byte_array("expected",wire({iteration_result}));
    iteration_driver+="#define BLOB_PEAK "+std::to_string(iteration_usage.peak_blob_bytes)+
        "\n#define LIST_PEAK "+std::to_string(iteration_usage.peak_list_bytes)+
        "\n#define LIST_WORK "+std::to_string(iteration_usage.list_work_bytes)+"\n";
    iteration_driver+=R"C(int main(void) {
    uint8_t output[sizeof expected],saved[sizeof output],bad[sizeof input];
    uint32_t site=99;uint64_t blob=0,list=0,work=0;
    memset(saved,0xa5,sizeof saved);memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        0,&blob,&list,&work,&site) || site || blob!=BLOB_PEAK || list!=LIST_PEAK || work!=LIST_WORK ||
        memcmp(output,expected,sizeof expected)) return 1;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,128,BLOB_PEAK-1,10,LIST_PEAK,LIST_WORK,
        0,&blob,&list,&work,&site)!=SYNTREL_BLOB_MEMORY || memcmp(output,saved,sizeof output)) return 2;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,128,BLOB_PEAK,10,LIST_PEAK-1,LIST_WORK,
        0,&blob,&list,&work,&site)!=SYNTREL_LIST_MEMORY || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1000,20,0,0,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK-1,
        0,&blob,&list,&work,&site)!=SYNTREL_LIST_WORK || !site || memcmp(output,saved,sizeof output)) return 4;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,1,20,0,0,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        0,&blob,&list,&work,&site)!=SYNTREL_STEP_LIMIT || !site || memcmp(output,saved,sizeof output)) return 5;
    memcpy(bad,input,sizeof bad);bad[8]=0xff;
    if (syntrel_entry_lists(bad,sizeof bad,output,sizeof output,1000,20,0,0,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        0,&blob,&list,&work,&site)!=SYNTREL_BAD_ARGUMENT || memcmp(output,saved,sizeof output)) return 6;
    return 0;
}
)C";
    write_file((dir/"iteration_driver.cpp").string(),iteration_driver);
    auto access_text=Value::blob(Type::text(),"é😀");
    auto texts=Value::list(Type::list(Type::text()),{access_text,access_text});
    std::vector<Value> access_args{texts,numeric::parse_integer("10000000000000000000000000"),
        numeric::parse_integer("10000000000000000000000003")};
    ExecutionMetrics access_usage;
    auto access_result=interpret(access,"inspect",access_args,{},&access_usage);
    check(access_result.elements[1].str()=="10000000000000000000000003" &&
        access_result.elements[2].str()=="2","cross range and inout oracle");
    std::string access_driver="#include <lang/native_abi.h>\n#include <string.h>\n";
    access_driver+=byte_array("input",wire(access_args))+byte_array("expected",wire({access_result}));
    access_driver+="#define BIG_PEAK "+std::to_string(access_usage.peak_bigint_bytes)+
        "\n#define BLOB_PEAK "+std::to_string(access_usage.peak_blob_bytes)+
        "\n#define LIST_PEAK "+std::to_string(access_usage.peak_list_bytes)+
        "\n#define LIST_WORK "+std::to_string(access_usage.list_work_bytes)+"\n";
    access_driver+=R"C(int main(void) {
    uint8_t output[sizeof expected],saved[sizeof output];
    uint32_t site=99;uint64_t big=0,blob=0,list=0,work=0;
    memset(saved,0xa5,sizeof saved);memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,10000,40,256,BIG_PEAK,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site) || site || big!=BIG_PEAK || blob!=BLOB_PEAK || list!=LIST_PEAK || work!=LIST_WORK ||
        memcmp(output,expected,sizeof expected)) return 1;
    memcpy(output,saved,sizeof output);
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,10000,40,256,BIG_PEAK-1,128,BLOB_PEAK,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_BIGINT_MEMORY || memcmp(output,saved,sizeof output)) return 2;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,10000,40,256,BIG_PEAK,128,BLOB_PEAK-1,10,LIST_PEAK,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_BLOB_MEMORY || memcmp(output,saved,sizeof output)) return 3;
    if (syntrel_entry_lists(input,sizeof input,output,sizeof output,10000,40,256,BIG_PEAK,128,BLOB_PEAK,10,LIST_PEAK-1,LIST_WORK,
        &big,&blob,&list,&work,&site)!=SYNTREL_LIST_MEMORY || memcmp(output,saved,sizeof output)) return 4;
    return 0;
}
)C";
    write_file((dir/"access_driver.cpp").string(),access_driver);
    write_file((dir/"console_driver.cpp").string(),R"C(#include <lang/native_abi.h>
#include <string.h>
struct Trace { uint8_t bytes[4]; uint64_t used; unsigned calls; int fail; };
static int32_t write(void* user,uint32_t stream,const uint8_t* data,uint64_t size,uint64_t* written) {
    auto* trace=(Trace*)user;
    if (stream!=SYNTREL_CONSOLE_STDOUT || size>sizeof trace->bytes-trace->used) return 7;
    ++trace->calls;
    *written=trace->fail?1:size;
    memcpy(trace->bytes+trace->used,data,*written);
    trace->used+=*written;
    return trace->fail?1:0;
}
int main() {
    uint8_t input[]={1,0,0,0,0,0,0,0,'x'},output[16],saved[16];
    uint8_t ok[]={0,0,0,0,0},err[]={1,0,0,0,1,0,0,0,1,0,0,0,0,0,0,0};
    uint64_t written=99;uint32_t site=99;
    memset(saved,0xa5,sizeof saved);memcpy(output,saved,sizeof output);
    Trace trace{};syntrel_console_sink sink{&trace,write};
    if (syntrel_entry_io(input,sizeof input,output,sizeof output,1000,16,0,0,32,4096,16,4096,4096,
        nullptr,nullptr,nullptr,nullptr,&sink,3,&written,&site) || site || written!=3 || trace.calls!=2 ||
        trace.used!=3 || memcmp(trace.bytes,">x\n",3) || memcmp(output,ok,sizeof ok) ||
        memcmp(output+sizeof ok,saved+sizeof ok,sizeof output-sizeof ok)) return 1;
    trace={};trace.fail=1;memcpy(output,saved,sizeof output);
    if (syntrel_entry_io(input,sizeof input,output,sizeof output,1000,16,0,0,32,4096,16,4096,4096,
        nullptr,nullptr,nullptr,nullptr,&sink,3,&written,&site) || site || written!=1 || trace.calls!=1 ||
        trace.used!=1 || trace.bytes[0]!='>' || memcmp(output,err,sizeof err)) return 2;
    trace={};memcpy(output,saved,sizeof output);
    if (syntrel_entry_io(input,sizeof input,output,sizeof output,1000,16,0,0,32,4096,16,4096,4096,
        nullptr,nullptr,nullptr,nullptr,&sink,2,&written,&site)!=SYNTREL_CONSOLE_LIMIT || !site ||
        written || trace.calls || memcmp(output,saved,sizeof output)) return 3;
    return 0;
}
)C");








}

}
int main(int argc,char** argv) {
    try {
        if (argc==2 && std::string_view(argv[1])=="--float") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) float_native(optimization);
            std::cout<<"Float parity: "<<checks<<" checks, 0 failures\n";return 0;
        }

#if defined(__APPLE__) || defined(__linux__)
        if (argc==3 && std::string_view(argv[1])=="--components") {
            components(argv[2]);
            std::cout<<"Native components: "<<checks<<" checks, 0 failures\n";return 0;
        }
#endif

        if (argc==3 && std::string_view(argv[1])=="--cross-fixtures") {
            cross_fixtures(argv[2]);
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--sequences-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) characters_sequences_native(optimization);
            std::cout<<"Sequences: "<<checks<<" native and "<<jit_checks<<" JIT checks, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--lists-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) lists_native(optimization);
            std::cout<<"List native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
            std::cout<<"List ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--take-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) take_native(optimization);
            std::cout<<"Take native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
            std::cout<<"Take ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--defer-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) defer_native(optimization);
            std::cout<<"Defer native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
            std::cout<<"Defer ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--access-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) access_native(optimization);
            std::cout<<"Access native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
            std::cout<<"Access ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--for-only") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) {for_native(optimization);iterator_native(optimization);}
            std::cout<<"For native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
            std::cout<<"For ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--format") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) formatted_native(optimization);
            std::cout<<"Formatted Text parity: "<<checks<<" checks, 0 failures\n";return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--process") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) process_native(optimization);
            std::cout<<"Process parity: "<<checks<<" checks, 0 failures\n";return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--process-cache") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) process_cache(optimization);
            std::cout<<"Process object cache: "<<checks<<" checks, 0 failures\n";return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--console") {
            for (auto optimization:{NativeOptimization::O0,NativeOptimization::O2}) console_native(optimization);
            std::cout<<"Console parity: "<<checks<<" checks, 0 failures\n";return 0;
        }
        if (argc!=1) throw std::runtime_error("unknown native test arguments");
        rv64_stack_calls();
        for (auto optimization : {NativeOptimization::O0,NativeOptimization::O2}) {
            small_arithmetic(optimization);
            all_policies(optimization);
            wide_arithmetic(optimization);
            wide_division_and_shifts(optimization);
            native_conversion(optimization);
            control(optimization);
            recursive(optimization);
            abi(optimization);
            hir_to_native(optimization);
            bigint_native(optimization);
            bigint_lifetimes(optimization);
            tuple_native(optimization);
            named_product_native(optimization);
            enum_native(optimization);
            result_native(optimization);
            generic_function_native(optimization);
            interface_native(optimization);
            parameterized_interface_native(optimization);
            contract_native(optimization);
            refinement_native(optimization);
            checked_conversion_native(optimization);
            checked_construction_native(optimization);
            text_bytes_native(optimization);
            characters_sequences_native(optimization);
            arrays_native(optimization);
            ergonomic_native(optimization);
            indexed_assignment_native(optimization);
            lists_native(optimization);
            for_native(optimization);
            iterator_native(optimization);
            access_native(optimization);
            defer_native(optimization);
            take_native(optimization);
            console_native(optimization);
            process_native(optimization);
            process_cache(optimization);
            formatted_native(optimization);
        }
        cross_and_executable();
        std::cout<<"LLVM native: "<<checks<<" checks across "<<libraries<<" linked objects, 0 failures\n";
        std::cout<<"ORC JIT: "<<jit_checks<<" checks across "<<jit_programs<<" programs, 0 failures\n";
    } catch (const std::exception& e) {
        std::cerr<<"FAILED: "<<e.what()<<'\n';
        return 1;
    }
}
