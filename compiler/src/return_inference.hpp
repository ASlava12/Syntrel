#pragma once
#include "lang/hir.hpp"
#include <functional>

namespace lang::hir {
inline constexpr auto pending_cause="<pending-error>";
inline bool pending_result(const Type& result) {
    return result.is_result() && result.type_arguments[1].nominal==pending_cause;
}
struct NeedResult : Diagnostic {
    std::string name;
    std::optional<SpecializationRequest> instance;
    explicit NeedResult(const std::string& key)
        :Diagnostic("E_INFER","pending result for '"+key+"'"),name(key) {}
};
using CachedResult=std::function<const Type*(const Definition&)>;
struct LoweringInputs {
    Specializations specializations;
    Signatures dependencies;
    NameLookups name_lookups;
};
// Scoped to a single inference pass with fixed semantic limits. Never
// cache failed checks or per-call obligations such as conformance.
struct ArgumentFacts {
    bool checked{};
    std::optional<std::size_t> nodes;
    std::string function,key;
};
using ArgumentOwner=std::weak_ptr<const std::vector<Type>>;
using ArgumentMemo=std::map<ArgumentOwner,ArgumentFacts,std::owner_less<ArgumentOwner>>;
class ResultInference {
    ArgumentMemo argument_memo;
    struct DeferredBundle {
        std::vector<Function> functions;
        LoweringInputs inputs;
    };
    PreparedProgram& program;
    Limits limits;
    CachedResult cached;
    std::map<std::size_t,DeferredBundle> deferred;
    std::optional<ResolvedFunction> root_body;
    LoweringInputs emit(ResolvedFunction& body,std::vector<Function>& output);
    std::map<std::string,std::size_t> pending;
    std::map<std::string,const ModuleSymbol*> symbols;
    std::size_t registered=0,attempts=0;
    bool enabled=false;
    void register_functions();
public:
    ResultInference(PreparedProgram& ready,Limits budget,CachedResult lookup={});
    // May append specializations. Acquire definition references after prepare().
    void prepare(std::size_t index);
    LoweringInputs lower(std::size_t index,std::vector<Function>& output,
                         std::vector<Local>* bindings=nullptr,std::vector<CellAlias>* aliases=nullptr);
};
}
