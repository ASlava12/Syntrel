#pragma once
#include "source_project.hpp"
#include "lang/interpreter.hpp"

namespace lang {
struct ModelOptions {
    bool enabled{};
    std::optional<std::uint64_t> depth, sample, states;
};
int prove_model(const VerifiedModule&,const SourceProject&,std::string_view,const ModelOptions&,
                const std::function<void(const Diagnostic&)>& report);
}
