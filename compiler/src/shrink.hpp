#pragma once
#include "header_samples.hpp"
#include "lang/hir.hpp"
#include "lang/interpreter.hpp"
#include <algorithm>
#include <ostream>

namespace lang {
// Delete contiguous chunks, revisiting earlier offsets after a successful
// pass. The last unsuccessful pass checks every single-byte deletion.
template<class Reproduces>
bool shrink_bytes(std::string& bytes,std::uint64_t& remaining,Reproduces reproduces) {
    for (auto width=bytes.size();width;) {
        bool changed=false;
        for (std::size_t at=0;at<bytes.size();) {
            if (!remaining) return false;
            --remaining;
            auto size=std::min(width,bytes.size()-at);
            auto candidate=bytes.substr(0,at);
            candidate.append(bytes,at+size);
            if (reproduces(candidate)) {
                bytes=std::move(candidate);
                changed=true;
            } else at+=size;
        }
        if (changed) width=std::min(width,bytes.size());
        else if (width==1) break;
        else width=(width+1)/2;
    }
    return true;
}

// Runtime details include the current sequence length, which normally
// changes during reduction. Keep the diagnostic and source trace stable.
inline bool same_failure(const Diagnostic& a,const Diagnostic& b) {
    if (a.code!=b.code || a.span!=b.span || std::string_view(a.what())!=b.what()) return false;
    return std::equal(a.related.begin(),a.related.end(),b.related.begin(),b.related.end(),
        [](const RelatedSpan& x,const RelatedSpan& y) {
            return x.kind==y.kind && x.span==y.span &&
                   (x.kind==RelatedSpan::Kind::RuntimeDetail || x.label==y.label);
        });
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
                            const std::string& name,ShrinkInput input,ExecutionLimits limits,std::uint64_t attempts) {
    if (!sample_module_name(root) || !program.namespaces)
        throw Diagnostic("E_ARGUMENT","shrink needs an importable module");
    const auto& symbols=program.namespaces->modules.at(std::string(root));
    auto symbol=symbols.find(name);
    if (symbol==symbols.end() || !symbol->second.exported || function.inferred_effects ||
        function.parameters.size()!=1 || function.parameters[0].type!=Type::bytes() || function.result!=Type::unit())
        throw Diagnostic("E_ARGUMENT","shrink expects a public effect-free function (Bytes) -> Unit",function.span);
    limits.trace_calls=true;
    auto run=[&](const std::string& input)->std::optional<Diagnostic> {
        try {
            interpret(module,function.name,{Value::blob(Type::bytes(),input)},limits,nullptr,nullptr,
                      FileAccess::Unavailable,ProcessAccess::Unavailable);
        } catch (const Diagnostic& d) {
            if (d.code=="E_INTERNAL") throw;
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
    if (code!="E_ASSERT" && code!="E_PRECONDITION" && code!="E_POSTCONDITION" &&
        code!="E_OVERFLOW" && code!="E_INDEX" && code!="E_DIVIDE_ZERO") throw *original;

    const auto before=bytes.size();
    auto remaining=attempts;
    std::uint64_t limited=0;
    auto same=[&](const std::string& input) {
        auto error=run(input);
        if (error && error->code=="E_LIMIT") ++limited;
        return error && same_failure(*original,*error);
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
