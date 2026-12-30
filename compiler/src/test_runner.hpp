#pragma once
#include "lang/jit.hpp"
#include "source_project.hpp"
#include "data_cost.hpp"
#include <algorithm>

namespace lang {
enum class TestMode { Interpret,Jit,Both,Aot };
inline void compare_test_outcomes(const Span& site,const std::optional<Diagnostic>& left,
                                  const std::optional<Diagnostic>& right) {
    if (!left && !right) return;
    if (left && right && left->code==right->code && left->span==right->span) throw *left;

    std::vector<RelatedSpan> sites;
    if (left) sites.push_back({"interpreter: "+std::string(left->what()),left->span});
    if (right) sites.push_back({"JIT: "+std::string(right->what()),right->span});
    throw Diagnostic("E_TEST_MISMATCH","test outcomes differ: interpreter "+
                     (left?left->code:"passed")+", JIT "+(right?right->code:"passed"),
                     site,std::move(sites));
}

// Only the explicitly selected root file supplies test names. Each invocation
// gets fresh execution state and the full per-test execution budget.
inline void run_test(const SourceProject& project,const VerifiedModule& module,
                     const std::string& name,ExecutionLimits limits={},TestMode mode=TestMode::Interpret) {
    const auto& function=module.function(project.name_for_command(name));
    if (function.inferred_effects & effect_io)
        throw Diagnostic("E_TEST","test requires I/O; tests run without external access",function.span);
    auto interpreted=[&] {
        interpret(module,function.name,{},limits,nullptr,nullptr,FileAccess::Unavailable,ProcessAccess::Unavailable);
    };
    auto compiled=[&] {
        NativeOptions options;
        options.process_limits=limits;
        try { JitProgram::compile(module,function.name,options).execute({},limits); }
        catch (const Diagnostic& d) {
            if (d.code!="E_LIMIT" || d.span.file.empty()) throw;
            // Native failures carry a span rather than the interpreter PC.
            // Suppress a hint if different instantiations disagree.
            std::vector<RelatedSpan> notes;
            for (const auto& fn:module.get().functions) for (BlockId b=0;b<fn.blocks.size();++b) {
                const auto& block=fn.blocks[b];
                for (std::size_t i=0;i<block.instructions.size();++i) {
                    if (block.instructions[i].span!=d.span) continue;
                    auto uses=detail::previous_value_uses(module,fn,b,i);
                    if (uses.empty()) continue;
                    if (!notes.empty() && (notes.size()!=uses.size() ||
                        !std::equal(notes.begin(),notes.end(),uses.begin(),[](const auto& a,const auto& b) {
                            return a.label==b.label && a.span==b.span;
                        }))) throw;
                    notes=std::move(uses);
                }
            }
            if (notes.empty()) throw;
            notes.insert(notes.end(),d.related.begin(),d.related.end());
            throw Diagnostic(d.code,d.what(),d.span,std::move(notes));
        }
    };
    if (mode==TestMode::Interpret) return interpreted();
    if (mode==TestMode::Jit) return compiled();

    if (mode!=TestMode::Both) throw Diagnostic("E_INTERNAL","expected a native test suite");

    // A failed assertion must not prevent the second engine from running.
    auto outcome=[](auto execute)->std::optional<Diagnostic> {
        try { execute(); }
        catch (const Diagnostic& d) { return d; }
        return {};
    };
    const auto left=outcome(interpreted);
    const auto right=outcome(compiled);
    compare_test_outcomes(function.span,left,right);
}
}
