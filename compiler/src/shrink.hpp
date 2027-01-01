#pragma once
#include "header_samples.hpp"
#include "shrink_bytes.hpp"
#include "aot_build.hpp"
#include "test_runner.hpp"
#include "lang/hir.hpp"
#include "lang/interpreter.hpp"
#include <algorithm>
#include <ostream>

namespace lang {
inline bool property_failure(std::string_view code) {
    return code=="E_ASSERT" || code=="E_PRECONDITION" || code=="E_POSTCONDITION" ||
           code=="E_OVERFLOW" || code=="E_INDEX" || code=="E_DIVIDE_ZERO" ||
           code=="E_SLICE" || code=="E_RANGE_STEP" || code=="E_SHIFT" ||
           code=="E_INVARIANT" || code=="E_CONSTRAINT" || code=="E_MATCH" || code=="E_VARIANT";
}

struct ShrinkInput {
    std::string bytes;
    std::optional<std::string_view> type,selector;
};

template<class Probe>
void probe_samples(const hir::Program& program,const Span& at,const ShrinkInput& input,Probe probe) {
    const auto& ns=*program.namespaces;
    const auto identity=ns.lookup(*input.type,at);
    auto decl=std::find_if(program.structures.begin(),program.structures.end(),
        [&](const auto& item){return item.name==identity;});
    if (identity==*input.type || decl==program.structures.end() || !decl->header_layout)
        throw Diagnostic("E_ARGUMENT","--samples expects a visible BinaryHeader type",at);
    const auto* file=ns.file(decl->span.file);
    if (!file) throw Diagnostic("E_ARGUMENT","sample type has no source module",at);
    const auto& symbols=ns.modules.at(file->module);
    auto symbol=std::find_if(symbols.begin(),symbols.end(),
        [&](const auto& item){return item.second.identity==identity && item.second.exported;});
    if (symbol==symbols.end()) throw Diagnostic("E_ARGUMENT","--samples expects a public BinaryHeader type",at);

    auto selected=input.selector;
    if (selected) selected=selected->substr(0,selected->find(':'));
    bool matched=false;
    visit_header_samples(program,file->module,symbol->first,selected,[&](const HeaderSample& sample) {
        auto check=[&](const std::string& id,std::string_view bytes) {
            if (input.selector && id!=*input.selector) return false;
            matched=true;
            return probe(id,bytes);
        };
        auto bytes=sample.bytes();
        if (check(sample.id,bytes)) return false;
        bytes.push_back('!');
        if (check(sample.id+":tail",bytes)) return false;
        bytes.pop_back();
        for (auto size=bytes.size();size;) {
            --size;
            if (check(sample.id+":cut="+std::to_string(size),std::string_view(bytes).substr(0,size)))
                return false;
        }
        return true;
    });
    if (!matched) throw Diagnostic("E_ARGUMENT","expected a sample name, name:tail or name:cut=N with N below its size",at);
}

inline void shrink_property(std::ostream& out,std::ostream& report,const VerifiedModule& module,
                            const hir::Program& program,std::string_view root,const Function& function,
                            const std::string& name,ShrinkInput input,ExecutionLimits limits,std::uint64_t attempts,
                            TestMode mode,ProcessSource source) {
    if (!sample_module_name(root) || !program.namespaces)
        throw Diagnostic("E_ARGUMENT","shrink needs an importable module");
    const auto& symbols=program.namespaces->modules.at(std::string(root));
    auto symbol=symbols.find(name);
    if (symbol==symbols.end() || !symbol->second.exported || function.inferred_effects ||
        function.parameters.size()!=1 || function.parameters[0].type!=Type::bytes() || function.result!=Type::unit())
        throw Diagnostic("E_ARGUMENT","shrink expects a public effect-free function (Bytes) -> Unit",function.span);
    limits.trace_calls=true;
    std::optional<JitProgram> jit;
    NativeProperty native;
    if (mode==TestMode::Jit) {
        NativeOptions options;
        options.process_limits=limits;
        jit.emplace(JitProgram::compile(module,function.name,options));
    } else if (mode==TestMode::Aot) native=build_native_property(module,function,source,limits);
    else if (mode!=TestMode::Interpret) throw Diagnostic("E_ARGUMENT","choose one engine for shrink");
    auto run=[&](const std::string& input,bool reference=false)->std::optional<Diagnostic> {
        std::vector<Value> args{Value::blob(Type::bytes(),input)};
        try {
            if (!reference && jit) jit->execute(args,limits);
            else if (!reference && native) native(args);
            else interpret(module,function.name,args,limits,nullptr,nullptr,
                           FileAccess::Unavailable,ProcessAccess::Unavailable);
        } catch (const Diagnostic& d) {
            if (!property_failure(d.code) && d.code!="E_LIMIT") throw;
            return d;
        }
        return {};
    };
    std::optional<Diagnostic> original;
    auto& bytes=input.bytes;
    if (input.type) {
        probe_samples(program,function.span,input,[&](const std::string& id,std::string_view data) {
            auto result=run(std::string(data));
            if (!result) return false;
            report<<"sample "<<*input.type<<" "<<id<<"\n";
            bytes=data;
            original.emplace(*result);
            return true;
        });
    } else if (auto result=run(bytes)) original.emplace(*result);
    if (!original) throw Diagnostic("E_ARGUMENT",input.type?"property passed on the selected samples":
                                                        "property passed on the supplied input",function.span);
    const auto& code=original->code;
    if (!property_failure(code)) throw *original;
    // A native-only failure must not shrink to a failure in both engines.
    const bool compiled=mode!=TestMode::Interpret;
    const auto reference=compiled?run(bytes,true):std::optional<Diagnostic>{};
    if (reference && reference->code=="E_LIMIT") throw *reference;
    if (compiled) report<<(jit?"JIT":"AOT")<<", interpreter: "<<(reference?reference->code:"passed")<<"\n";

    const auto before=bytes.size();
    auto remaining=attempts;
    std::uint64_t limited=0;
    auto same=[&](const std::string& input) {
        return reproduces_failure(input,*original,compiled,reference,limited,run);
    };
    const auto complete=shrink_bytes(bytes,remaining,same);
    if (!same(bytes)) throw Diagnostic("E_TEST","reduced input did not reproduce the failure",function.span);
    report<<code<<": "<<before<<" -> "<<bytes.size()<<" bytes, "<<attempts-remaining<<(attempts-remaining==1?" attempt\n":" attempts\n");
    if (!complete) report<<"attempt limit reached; increase --attempts to continue\n";
    if (limited) report<<limited<<" candidates exceeded execution limits\n";

    const auto literal=sample_literal(bytes);
    out<<"import "<<root<<" as subject\n\n@test\nfunction regression_"<<name<<"():\n"
       <<"    subject."<<name<<"(b\""<<literal<<"\")\n";
}
}
