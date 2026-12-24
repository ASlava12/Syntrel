#pragma once
#include "lang/mir.hpp"

namespace lang {
// Unspellable in source. Each variant contains one complete original error.
inline constexpr auto inferred_errors_name="<errors>";
inline bool inferred_errors(const Type& type) {
    return type.is_sum() && type.nominal==inferred_errors_name;
}

// Only exact single-field variants can represent a cause. The checker
// diagnoses ambiguous source declarations before lowering.
inline std::optional<std::uint32_t> error_tag(const Type& target,const Type& cause) {
    std::optional<std::uint32_t> tag;
    if (target.is_sum()) for (std::uint32_t i=0;i<target.elements.size();++i) {
        const auto& fields=target.elements[i].elements;
        if (fields.size()!=1 || fields.front()!=cause) continue;
        if (tag) return {};
        tag=i;
    }
    return tag;
}

// The process ABI exposes one tag. Allocate a contiguous range for each
// original enum and one tag for each other type. ConsoleError is first so
// the ABI's WriteFailed tag (1) and written count keep their meaning.
struct ProcessErrors {
    std::string name;
    std::vector<std::string> variants;
    std::vector<std::uint32_t> offsets;
    bool console{};

    explicit ProcessErrors(const Type* error) {
        if (!error) return;
        if (!inferred_errors(*error)) {
            name=error->str();
            if (error->is_sum()) variants=error->fields;
            console=*error==Type::console_error();
            return;
        }
        name=inferred_errors_name;
        for (const auto& tuple:error->elements) {
            if (!tuple.is_tuple() || tuple.elements.size()!=1)
                throw Diagnostic("E_INTERNAL","invalid inferred error payload");
            const auto& member=tuple.elements[0];
            offsets.push_back(static_cast<std::uint32_t>(variants.size()));
            if (member==Type::console_error()) {
                if (!variants.empty()) throw Diagnostic("E_INTERNAL","misplaced console error");
                console=true;
            }
            auto type=member.str();
            if (member.is_sum()) {
                for (const auto& variant:member.fields) variants.push_back(type+"."+variant);
            } else variants.push_back(std::move(type));
        }
    }
};
}
