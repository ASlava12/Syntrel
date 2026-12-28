#pragma once
#include "lang/hir.hpp"
#include <functional>

namespace lang::hir {
// Shared by REPL completion and diagnostics for an unresolved receiver call.
template<class Emit>
void builtin_method_names(const Type& type,Emit builtin) {
    if (type.is_collection() || type.is_blob()) builtin({"get","try_slice","is_empty"});
    if (type.is_collection() || type.is_blob() || type.nominal=="Enumerated") builtin({"iter"});
    if (type.nominal=="Range" || type.nominal=="SequenceCursor" || type.nominal=="NumberedCursor")
        builtin({"iter","next"});
    if (type.is_collection()) builtin({"length"});
    if (type.is_list()) builtin({"append","insert","remove_at","to_array"});
    if (type.is_array() && type.sequence_element()==Type::natural(8)) builtin({"to_bytes"});
    if (type.is_blob()) builtin({"byte_length","join","eq_ignore_ascii_case","starts_with","ends_with","strip_prefix","strip_suffix","contains","split_once","rsplit_once"});
    if (type.is_text()) builtin({"scalar_length","encode_utf8","parse_float","parse_int","ascii_lower","find_byte_offset","rfind_byte_offset","slice_bytes","trim","trim_byte_range","next_field_byte_range","prev_field_byte_range"});
    if (type==Type::bytes()) builtin({"count_byte","decode_utf8","parse_int","find","find_any","rfind","skip_any","to_array","read_le","read_be","read_le_at","read_be_at"});
    if (type.is_char()) builtin({"code_point","to_text"});
    if (type.is_float()) builtin({"to_text"});
    if (type.is_fixed_number()) builtin({"to_le_bytes","to_be_bytes"});
    if (type.is_integer()) builtin({"try_as"});
    if (type.is_shared()) builtin({"get"});
}

std::optional<ExprKind> binary_blob_method(std::string_view name);
std::string payload_hint(const Type& receiver,std::string_view member);
std::string method_hint(const Type& receiver,const Expr& call,const SourceNamespaces* namespaces,
                        const std::function<bool(const std::string&)>& occupied);
}
