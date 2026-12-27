#pragma once
#include "lang/hir.hpp"
#include <functional>

namespace lang::hir {
std::optional<ExprKind> binary_blob_method(std::string_view name);
std::string payload_hint(const Type& receiver,std::string_view member);
std::string method_hint(const Type& receiver,const Expr& call,const SourceNamespaces* namespaces,
                        const std::function<bool(const std::string&)>& occupied);
}
