#pragma once
#include "lang/hir.hpp"
#include <map>
#include <set>

namespace lang::frontend {
struct Limits {
    std::size_t source_bytes{4*1024*1024};
    std::size_t tokens{1'000'000};
    std::size_t nesting{256};
    VerifyLimits numeric{};
    bool iterative_groups{}; // delimiter stack is separate from recursive syntax
};
// For local programs and interactive cells, keep depth checks and let the input
// buffer and token vector grow as needed, including for pasted source.
inline constexpr Limits local_input{.source_bytes=SIZE_MAX,.tokens=SIZE_MAX,.iterative_groups=true};

// First production-language subset: ASCII functions, product/sum types and control flow.
// Unsupported Syntax 1.0 constructs are diagnosed, not assigned new meanings.
std::string documentation(std::string_view source,std::size_t begin);
// Reads a parsed declaration's signature, contract clauses and preceding ## comments.
std::string describe_function(std::string_view source,const hir::Definition& function);
// Declarations from a single source, keyed by their source byte offsets.
std::map<std::size_t,std::string> describe_functions(std::string_view source,const std::vector<Span>& sites);
// Batch form for catalogs. Keys are method declaration offsets. Comments are separate.
std::map<std::size_t,std::string> method_signatures(std::string_view source,const hir::Program& program);
std::string describe_requirement(std::string_view source,const Span& site,std::string_view resolved);
std::string describe_alias(std::string_view source,const hir::AliasDefinition& alias);
std::string describe_constant(std::string_view source,const hir::Constant& constant);
Value parse_blob_literal(std::string_view source,std::string file,Limits limits={});
hir::Program parse(std::string_view source,std::string file,Limits limits={});
struct SourceName { std::string text; Span span; };
struct Import {
    SourceName module;
    std::optional<SourceName> member;
    SourceName local;
};
struct SourceUnit {
    hir::Program program;
    std::optional<SourceName> module;
    std::vector<Import> imports;
    std::set<std::string> exported;
    std::optional<Span> map_literal{};
    std::vector<std::string> tests{}; // Explicit test roots, in source order.
};
SourceUnit parse_source_unit(std::string_view source,std::string file,Limits limits={});
bool completion_site(std::string_view source,std::vector<std::string>& locals,
                     std::vector<std::size_t>& readers,const hir::Program& declarations,
                     std::string_view* receiver=nullptr);
struct CellInput : SourceUnit { // only completed top-level units when incomplete
    bool complete{};
    // Start of each name's last potential local use, including declaration
    // sites, patterns, captures and interpolation, excluding member selectors.
    std::map<std::string,std::size_t,std::less<>> identifiers;
    bool indexed{};
};
// Invalid input raises the same Diagnostic as ordinary source parsing.
CellInput parse_cell(std::string_view source,std::string file,Limits limits={});
} // namespace lang::frontend
