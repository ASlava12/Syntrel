"""Independent primary/related source-coordinate checks for declaration errors.

The annotated fixtures mark the expected coordinates in the complete source,
not in the parse tree or in the validator's local interpolation coordinates.
"""
import json

from lark.exceptions import LarkError

from deterministic import DeterministicParser
from validate import HERE, SyntaxRuleError, parse_source
from source_coordinates import ENCODINGS, SourceMap, diagnostic_points, render_diagnostic
from syntax_diagnostics import terminal_labels, normalized_expected

PRIMARY = "⟦"
RELATED = "⟪"

# id, marked source, expected diagnostic fragment, related-location label.
CASES = [
    ("zero_escape_before_bad_format_brace", r'val text = f"⟪\0⟦1 }"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_nested_before_bad_delimiter", r'val text = f"{show("⟪\0⟦1") ]}"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_text", r'val text = "⟪\0⟦12"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_byte", r'val data = b"prefix ⟪\0⟦9"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_char", r"val c = '⟪\0⟦1'", "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_nested_field", r'val text = f"😀 {f"⟪\0⟦8"}"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("zero_escape_after_field", r'val text = f"{value} ⟪\0⟦0"', "escape cannot be followed by an ASCII decimal digit", "zero escape starts here"),
    ("default_self_dependency", "function run(⟪value: Int = ⟦value):\n    pass", "default expression references its own or a later parameter", "unavailable parameter"),
    ("default_forward_dependency", "function run(first = ⟦later, ⟪later = 1):\n    pass", "default expression references its own or a later parameter", "unavailable parameter"),
    ("default_nested_lambda_dependency", "function run(callback = () => ⟦later, ⟪later = 1):\n    pass", "default expression references its own or a later parameter", "unavailable parameter"),
    ("default_capture_dependency", "function run(callback = captures [borrow ⟦later] () => later, ⟪later = 1):\n    pass", "default expression references its own or a later parameter", "unavailable parameter"),
    ("default_field_dependency", "struct Item:\n    first: Int = ⟦later\n    ⟪later: Int = 1", "default expression references its own or a later field", "unavailable field"),
    ("default_interface_dependency", "interface Check:\n    function test(first = ⟦later, ⟪later = 1)", "default expression references its own or a later parameter", "unavailable parameter"),
    ("default_interpolation_dependency", 'function run(first = f"😀 {f"{⟦later}"}", ⟪later = 1):\n    pass', "default expression references its own or a later parameter", "unavailable parameter"),
    ("unreachable_case_wildcard", "match input:\n    ⟪case _:\n        pass\n    ⟦case Next:\n        pass", "unreachable case after an unguarded irrefutable case", "irrefutable case"),
    ("unreachable_case_capture", "match input:\n    ⟪case val item:\n        pass\n    ⟦case Next:\n        pass", "unreachable case after an unguarded irrefutable case", "irrefutable case"),
    ("unreachable_case_grouped_alt", "val result = match input:\n    ⟪case (A | (_)):\n        1\n    ⟦case B:\n        2", "unreachable case after an unguarded irrefutable case", "irrefutable case"),
    ("unreachable_alternative_wildcard", "match input:\n    case ⟪_ | ⟦Next:\n        pass", "unreachable pattern alternative after an irrefutable alternative", "irrefutable alternative"),
    ("unreachable_alternative_capture_guarded", "match input:\n    case ⟪val item | ⟦Box(val item) if check(item):\n        pass", "unreachable pattern alternative after an irrefutable alternative", "irrefutable alternative"),
    ("unreachable_alternative_nested", "match input:\n    case Some(A | ⟪(B | _) | ⟦C):\n        pass", "unreachable pattern alternative after an irrefutable alternative", "irrefutable alternative"),
    ("pipe_logical_and_input", "val result = ⟦ready and flag |> ⟪audit", "parenthesize logical or comparison expression at the pipeline boundary", "first pipeline stage"),
    ("pipe_logical_not_input", "val result = ⟦not ready |> ⟪audit", "parenthesize logical or comparison expression at the pipeline boundary", "first pipeline stage"),
    ("pipe_comparison_input", "val result = ⟦value > limit |> ⟪take audit", "parenthesize logical or comparison expression at the pipeline boundary", "first pipeline stage"),
    ("pipe_ungrouped_with_outer_group", "val result = (\n    ⟦ready or flag\n    |> ⟪audit\n)", "parenthesize logical or comparison expression at the pipeline boundary", "first pipeline stage"),
    ("pipe_predicate_nested_field", 'val text = f"😀 {f"{⟦ready and flag |> ⟪audit}"}"', "parenthesize logical or comparison expression at the pipeline boundary", "first pipeline stage"),
    ("import_file_tail_conflict", "import a.⟪geometry\nimport b.⟦geometry", "duplicate file import binding: geometry", "previous import binding"),
    ("import_file_mixed_conflict", "from a import item as ⟪geo\nimport b.item as ⟦geo", "duplicate file import binding: geo", "previous import binding"),
    ("import_file_binding_conflict", "import math as ⟪value\npublic val ⟦value = 1", "import binding conflicts with file declaration: value", "previous import binding"),
    ("import_file_declaration_conflict", "public struct ⟪Item:\n    pass\nfrom a import ⟦Item", "import binding conflicts with file declaration: Item", "previous file declaration"),
    ("import_file_tuple_conflict", "from a import ⟪item\nval (left, ⟦item) = source", "import binding conflicts with file declaration: item", "previous import binding"),
    ("import_file_foreign_conflict", '@extern("C")\nfunction ⟪calc() -> Unit\nfrom a import ⟦calc', "import binding conflicts with file declaration: calc", "previous file declaration"),
    ("slice_step_list", "val result = values⟪[start:: ⟦[1].length()]", "parenthesize a list-starting slice step", "subscription opens here"),
    ("slice_step_list_multiline", "val result = values⟪[start:\n    : # note\n    ⟦[1, 2].length()]", "parenthesize a list-starting slice step", "subscription opens here"),
    ("index_specialization", "val result = values⟪[choose⟦::[Int](x)]", "parenthesize specialization in an index", "subscription opens here"),
    ("target_index_specialization", "values⟪[offset + choose⟦::[Int](x)] += 1", "parenthesize specialization in an index", "subscription opens here"),
    ("field_index_specialization", 'val text = f"😀 {values⟪[choose⟦::[Int](x)]}"', "parenthesize specialization in an index", "subscription opens here"),
    ("map_duplicate_text", 'val data = {⟪"key": 1, ⟦"key": 2}', "duplicate literal map key", "first map key"),
    ("map_duplicate_escape", r'val data = {⟪"A": 1, ⟦"\x41": 2}', "duplicate literal map key", "first map key"),
    ("map_duplicate_raw", r'val data = {⟪r"A": 1, ⟦"\u{41}": 2}', "duplicate literal map key", "first map key"),
    ("map_duplicate_bytes", r'val data = {⟪b"A": 1, ⟦b"\x41": 2}', "duplicate literal map key", "first map key"),
    ("map_duplicate_char", r"val data = {⟪'A': 1, ⟦'\u{41}': 2}", "duplicate literal map key", "first map key"),
    ("map_duplicate_integer", "val data = {⟪0x00_FF: 1, ⟦0Xff: 2}", "duplicate literal map key", "first map key"),
    ("map_duplicate_bool", "val data = {⟪true: 1, ⟦true: 2}", "duplicate literal map key", "first map key"),
    ("map_duplicate_group", 'val data = {(⟪"key"): 1, ((⟦"key")): 2}', "duplicate literal map key", "first map key"),
    ("map_duplicate_field", 'val text = f"😀 {f"{ {⟪"key": 1, ⟦"key": 2} }"}"', "duplicate literal map key", "first map key"),
    ("ordered_argument", "f(⟪first = 1, second = 2, ⟦3)", "positional argument after named argument", "first named argument"),
    ("ordered_argument_mode", "f(⟪first = borrow input, ⟦take next)", "positional argument after named argument", "first named argument"),
    ("ordered_pipe_argument", "val result = input |> f(it, ⟪first = 1, ⟦2)", "positional argument after named argument", "first named argument"),
    ("ordered_argument_nested_f", 'val text = f"😀 {f"{call(⟪first = 1, ⟦2)}"}"', "positional argument after named argument", "first named argument"),
    ("ordered_parameter", "function f(⟪first: Int = 1, second: Int = 2, ⟦last: Int):\n    pass", "required parameter after default parameter", "first default parameter"),
    ("ordered_parameter_attribute_mode", "function f(@tag borrow ⟪first: Int = 1, @tag take ⟦last: Int):\n    pass", "required parameter after default parameter", "first default parameter"),
    ("ordered_discard_parameter", "function f(⟪_: Int = 1, ⟦_: Int):\n    pass", "required parameter after default parameter", "first default parameter"),
    ("inout_default_pair", "function f(⟦inout value: Int = ⟪1):\n    pass", "inout parameter requires", "default value"),
    ("ordered_clauses_requires", "function f():\n    ⟪ensures true\n    ⟦requires true\n    pass", "contract order", "preceding contract clause"),
    ("ordered_clauses_effects", "function f():\n    ⟪effects []\n    ⟦ensures true\n    pass", "contract order", "preceding contract clause"),
    ("ordered_clauses_captures", "function f():\n    ⟪captures []\n    ⟦effects []\n    pass", "contract order", "preceding contract clause"),
    ("ordered_interface_contract", "interface Check:\n    function test() -> Bool:\n        ⟪ensures true\n        ⟦requires true", "contract order", "preceding contract clause"),
    ("ordered_foreign_contract", '@extern("C")\nfunction f() -> Unit:\n    ⟪ensures true\n    ⟦requires true', "contract order", "preceding contract clause"),
    ("ordered_pattern", "match source:\n    case Payload(⟪field = val item, ⟦val next, *_):\n        pass", "positional pattern after named pattern", "first named pattern"),
    ("receiver_position", "extend Point:\n    function f(⟪value: Int, borrow ⟦self: Self):\n        pass", "receiver self must be the first parameter", "first parameter"),
    ("receiver_discard_position", "interface Check:\n    function f(⟪_: Int, borrow ⟦self: Self) -> Unit", "receiver self must be the first parameter", "first parameter"),
    ("receiver_default_pair", "extend Point:\n    function f(borrow ⟦self: Self = ⟪value):\n        pass", "receiver self cannot have a default value", "default value"),
    ("delimiter_mismatch", "val value = ⟪(1⟦]", "mismatched closing delimiter", "opening delimiter"),
    ("delimiter_specialization_mismatch", "val value = convert⟪::[Int⟦)", "mismatched closing delimiter", "opening delimiter"),
    ("delimiter_unclosed", "val value = ⟦(1\n⟪", "unclosed delimiter", "end of input"),
    ("field_delimiter_mismatch", 'val text = f"😀 {⟪(value⟦]}"', "mismatched delimiter in f-string field", "opening delimiter"),
    ("field_specialization_mismatch", 'val text = f"{convert⟪::[Int⟦)}"', "mismatched delimiter in f-string field", "opening delimiter"),
    ("nested_field_delimiter_mismatch", 'val text = f"😀 {f"{⟪[value⟦)}"}"', "mismatched delimiter in f-string field", "opening delimiter"),
    ("field_unmatched_closer", 'val text = f"⟪{value⟦)}"', "unmatched delimiter in f-string field", "field opened here"),
    ("field_unclosed_quote", 'val text = f"⟦{value⟪"', "unclosed f-string field", "quote encountered here"),
    ("field_unclosed_line", 'val text = f"⟦{value⟪\n', "unclosed f-string field", "physical line ends here"),
    ("field_multiline_boundary", 'val text = f"""⟪{value⟦\nmore}"""', "f-string field must be a single expression", "field opened here"),
    ("field_comment_boundary", 'val text = f"⟪{value ⟦# comment}"', "f-string field must be a single expression", "field opened here"),
    ("format_literal_line", 'val text = ⟪f"hello⟦\n', "single-line format string contains a physical newline", "format string opened here"),
    ("format_literal_escape_line", 'val text = ⟪f"hello\\⟦\n', "single-line format string contains a physical newline", "format string opened here"),
    ("missing_block_eof","if ready⟪:\n⟦","expected an indented block","block opened here"),
    ("missing_block_indent","if ready⟪:\n⟦print(1)","expected an indented block","block opened here"),
    ("comment_only_block","function f()⟪:\n    # comment only\n⟦","expected an indented block","block opened here"),
    ("missing_nested_block","if ready:\n    if inner⟪:\n⟦print(1)","expected an indented block","block opened here"),
    ("wrong_block_indent","if ready⟪:\n  # note\n  ⟦pass","new block requires exactly four additional spaces","block opened here"),
    ("unexpected_indent","val value = ⟪1\n    ⟦print(value)","unexpected indentation; previous logical line does not open a block","previous logical line ends"),
    ("unexpected_nested_indent","if ready:\n    pas⟪s\n        ⟦print(1)","unexpected indentation; previous logical line does not open a block","previous logical line ends"),
    ("argument", "f(⟪a = 1, ⟦a = 2)", "duplicate argument name: a", "previous binding"),
    ("multiline_argument", "f(\n    ⟪value = 1,\n    ⟦value = 2,\n)", "duplicate argument name: value", "previous binding"),
    ("attribute_argument", "@tag(⟪name = 1, ⟦name = 2)\nstruct Item:\n    pass", "duplicate argument name: name", "previous binding"),
    ("parameter", "function f(@tag borrow ⟪value: Int, inout ⟦value: Int):\n    pass", "duplicate parameter: value", "previous binding"),
    ("lambda_parameter", "val f = (_, ⟪x, _, ⟦x) => x", "duplicate lambda parameter: x", "previous binding"),
    ("generic_parameter", "function f[T, comptime ⟪N: Int, comptime ⟦N: Int]():\n    pass", "duplicate generic parameter: N", "previous binding"),
    ("capture", "val f = captures [borrow ⟪item, share ⟦item] () => item", "duplicate capture: item", "previous binding"),
    ("nested_tuple", "val (⟪first, (⟦first, second)) = source", "duplicate tuple binding: first", "previous binding"),
    ("with_nested_tuple_duplicate", "with val (⟪reader, (writer, ⟦reader)) = acquire():\n    pass", "duplicate tuple binding: reader", "previous binding"),
    ("nested_tuple_reverse", "val ((first, ⟪second), ⟦second) = source", "duplicate tuple binding: second", "previous binding"),
    ("struct_field", "struct Item:\n    @tag\n    ⟪field: Int\n    public var ⟦field: Text", "duplicate struct field: field", "previous binding"),
    ("enum_variant", "enum State:\n    ⟪Ready\n    @tag\n    ⟦Ready", "duplicate enum variant: Ready", "previous binding"),
    ("enum_payload", "enum State:\n    Ready(⟪x: Int, @tag ⟦x: Int)", "duplicate variant field: x", "previous binding"),
    ("record_literal", "val item = record(⟪x = 1, ⟦x = 2)", "duplicate record field: x", "previous binding"),
    ("record_type", "val item: record(⟪x: Int, @tag ⟦x: Text) = source", "duplicate record field: x", "previous binding"),
    ("constructor_rest_duplicate", "match source:\n    case Payload(val item, ⟪*_, ⟦*_):\n        pass", "constructor pattern permits only one rest marker", "first rest marker"),
    ("constructor_rest_nonfinal", "match source:\n    case Payload(⟦*_, ⟪name = val item):\n        pass", "constructor rest marker must be final", "following subpattern"),
    ("constructor_rest_duplicate_named", "match source:\n    case Payload(⟪name = val first, ⟦name = val second, *_):\n        pass", "duplicate pattern field: name", "previous binding"),
    ("record_pattern_duplicate_field", "match source:\n    case record(⟪name = val first, ⟦name = val second):\n        pass", "duplicate record pattern field: name", "previous binding"),
    ("record_pattern_duplicate_marker", "match source:\n    case record(name = val name, ⟪*_, ⟦*_):\n        pass", "record pattern permits only one rest marker", "first rest marker"),
    ("record_pattern_marker_not_final", "match source:\n    case record(⟦*_, ⟪name = val name):\n        pass", "record rest marker must be final", "following field"),
    ("record_pattern_duplicate_capture", "match source:\n    case record(first = val ⟪item, second = val ⟦item):\n        pass", "duplicate pattern binding: item", "previous binding"),
    ("rest_duplicate_marker", "match source:\n    case [⟪*val first, ⟦*_]:\n        pass", "list pattern permits only one rest element", "first rest element"),
    ("rest_duplicate_name", "match source:\n    case [val ⟪item, *val ⟦item]:\n        pass", "duplicate pattern binding: item", "previous binding"),
    ("rest_duplicate_nested_name", "match source:\n    case [[*val ⟪item], *val ⟦item]:\n        pass", "duplicate pattern binding: item", "previous binding"),
    ("pattern_capture", "match source:\n    case (val ⟪a, val ⟦a):\n        pass", "duplicate pattern binding: a", "previous binding"),
    ("nested_pattern_capture", "match source:\n    case (Some(val ⟪item), [val ⟦item]):\n        pass", "duplicate pattern binding: item", "previous binding"),
    ("pattern_field", "match source:\n    case Item(⟪a = val x, ⟦a = val y):\n        pass", "duplicate pattern field: a", "previous binding"),
    ("alternative_names", "match source:\n    case ⟪A(val a) | ⟦B(val b):\n        pass", "pattern alternatives must bind the same names (missing a; unexpected b)", "first alternative"),
    ("alternative_names_after_map_merge", "match source:\n    case ⟪A(val first, val second, val item) | ⟦B(val second, val other, val first):\n        pass", "pattern alternatives must bind the same names (missing item; unexpected other)", "first alternative"),
    ("qualified_effect", "function f():\n    effects [⟪network.read, ⟦network.read]\n    pass", "duplicate effect: network.read", "previous binding"),
    ("generic_constraint", "function f[T: ⟪A & ⟦A]():\n    pass", "duplicate interface constraint or parent", "previous constraint or parent"),
    ("interface_parent", "interface X extends (\n    ⟪A[Int],\n    ⟦A[Int],\n):\n    function f()", "duplicate interface constraint or parent", "previous constraint or parent"),
    ("import_alias", "from math import (\n    sin as ⟪value,\n    cos as ⟦value,\n)", "duplicate import binding: value", "previous binding"),
    ("effect_clause", "function f():\n    ⟪effects [io]\n    ⟦effects [io]\n    pass", "effects and captures may occur only once", "previous clause"),
    ("capture_clause", "function f():\n    ⟪captures [a]\n    ⟦captures [b]\n    pass", "effects and captures may occur only once", "previous clause"),
    ("generic_value_conflict", "function f[⟪T](⟦T: Int):\n    pass", "value parameter name conflicts with generic parameter: T", "previous generic parameter"),
    ("function_capture_conflict", "function f(borrow ⟪item: Item):\n    captures [borrow ⟦item]\n    pass", "capture name conflicts with parameter: item", "previous parameter"),
    ("lambda_capture_conflict", "val f = captures [borrow ⟪item] (⟦item) => item", "capture name conflicts with parameter: item", "previous capture"),
    ("generic_capture_conflict", "function f[⟪T]():\n    captures [borrow ⟦T]\n    pass", "capture name conflicts with generic parameter: T", "previous generic parameter"),
    ("extern_attribute", "⟪@extern(\"C\")\n⟦@extern(\"C\")\nfunction f() -> Unit", "exactly one @extern attribute", "previous attribute"),
    ("export_attribute", "⟪@export(\"C\")\n⟦@export(\"C\")\nfunction f() -> Unit:\n    pass", "duplicate @export attribute", "previous attribute"),
    ("entry_attribute", "⟪@entry\n⟦@entry\nfunction f():\n    pass", "duplicate @entry attribute", "previous attribute"),
    ("entry_multiple", "⟪@entry\nfunction first():\n    pass\n⟦@entry\nfunction second():\n    pass", "only one @entry is allowed in a module", "previous @entry"),
    ("abi_named_duplicate", "@extern(⟪\"C\", ⟦abi = \"C\")\nfunction f() -> Unit", "@extern argument abi was supplied more than once", "previous argument"),
    ("abi_positional_duplicate", "@export(⟪\"C\", ⟦\"symbol\")\nfunction f() -> Unit:\n    pass", "accepts one positional ABI argument", "previous argument"),
    ("module_duplicate", "⟪module first\n⟦module second", "module must occur once", "previous module declaration"),
    ("init_duplicate", "⟪init:\n    pass\n⟦init:\n    pass", "duplicate init_block", "previous lifecycle block"),
    ("deinit_duplicate", "⟪deinit:\n    pass\n⟦deinit:\n    pass", "duplicate deinit_block", "previous lifecycle block"),
    ("lexical_scope", "val ⟪item = 1\nval ⟦item = 2", "duplicate lexical binding item", "previous val"),
    ("format_argument", 'val text = f"{f(⟪a = 1, ⟦a = 2)}"', "invalid interpolation expression: duplicate argument name: a", "previous binding"),
    ("format_lambda", 'val text = f"{(⟪x, ⟦x) => x}"', "duplicate lambda parameter: x", "previous binding"),
    ("nested_format", 'val text = f"""{f"{f(⟪a = 1, ⟦a = 2)}"}"""', "duplicate argument name: a", "previous binding"),
    ("multiline_format", 'val text = f"""prefix\n    {f(⟪a = 1, ⟦a = 2)}\nend"""', "duplicate argument name: a", "previous binding"),
    ("unicode_crlf", 'val текст = f"""начало\r\n    {f(⟪имя = 1, ⟦имя = 2)}\r\nконец"""', "duplicate argument name: имя", "previous binding"),
]


# Cover all structural block-opening families. These are complete headers
# followed by EOF, so the diagnostic must explain the missing body rather
# than report an unrelated type/argument error.
for ident,header in [
    ("while","while ready"),("for","for item in values"),
    ("with","with val (reader, writer) = acquire()"),("do","do"),
    ("typed_do","do -> Int"),("unsafe","unsafe"),("defer","defer"),
    ("comptime","comptime"),("init","init"),("deinit","deinit"),
    ("match","match value"),("struct","struct Item"),("enum","enum State"),
    ("interface","interface Service"),("impl","impl Service for Item"),
    ("extend","extend Item"),("public_function","public function f()"),
    ("value_if","val result = if ready"),("compound_with","count += with val item = acquire()"),
    ("value_return","function f():\n    return do"),
    ("case","match value:\n    case Some(val item)"),
    ("elif","if ready:\n    pass\nelif waiting"),
    ("else","if ready:\n    pass\nelse"),
]:
    CASES.append(("missing_suite_"+ident,header+"⟪:\n⟦","expected an indented block","block opened here"))


def decode_source(marked):
    normalized=marked.replace("\r\n","\n")
    line=column=1
    positions={}
    for scalar in normalized:
        if scalar in (PRIMARY,RELATED):
            assert scalar not in positions
            positions[scalar]=(line,column)
        elif scalar=="\n":
            line+=1
            column=1
        else:
            column+=1
    assert positions.keys()=={PRIMARY,RELATED}
    return marked.replace(PRIMARY,"").replace(RELATED,""),positions


# Expected sets are conservative subsets of a parser's state. Earley and
# LALR can offer different alternatives without differing on acceptance.
GRAMMAR_CASES=[
    ("conversion_power_operand", "val result = base as Float[64] ⟦** exponent", "unexpected_token", "'**'", ["'*'","'and'"]),
    ("field_conversion_power_operand", 'val text = f"😀 {base as Int ⟦** exponent}"', "unexpected_token", "'**'", ["'*'"]),
    ("pipe_boolean_operand", "val result = flag |> audit ⟦and ready", "unexpected_token", "'and'", ["'|>'"]),
    ("pipe_comparison_operand", "val result = flag |> audit? ⟦== ready", "unexpected_token", "'=='", ["'|>'"]),
    ("binding_operator","val value ⟦17\n","unexpected_token","'17'",["':'","'='"]),
    ("pipe_call","val result = input |> ⟦\n","unexpected_token","end of line",["identifier"]),
    ("pipe_receiver","val result = input |> processor.⟦\n","unexpected_token","end of line",["identifier"]),
    ("missing_operand","val value = 1 +⟦\n","unexpected_token","end of line",["identifier","integer literal","'('"]),
    ("missing_colon","for value in things⟦\n","unexpected_token","end of line",["':'"]),
    ("keyword_identifier","val ⟦if = 1","unexpected_token","'if'",["identifier"]),
    ("unknown_character","val value = ⟦$","unexpected_character","'$'",[]),
    ("tab_character","val value = ⟦\t1","unexpected_character","'\\t'",[]),
    ("attribute_eof","@tag\n⟦","unexpected_eof","end of input",["'function'"]),
    ("attribute_virtual_eof","@tag⟦","unexpected_eof","end of input",["'function'"]),
    ("attribute_nested_eof","function f():\n    @tag\n⟦","unexpected_token","end of block",["'function'"]),
    ("field_eof",'val text = f"😀 {value +⟦}"',"unexpected_eof","end of input",["identifier","integer literal","'('"]),
    ("nested_field_eof",'val text = f"😀 {f"{value +⟦}"}"',"unexpected_eof","end of input",["identifier","integer literal","'('"]),
    ("field_eof_spaces",'val text = f"{value +⟦   }"',"unexpected_eof","end of input",["identifier"]),
    ("field_unexpected_token",'val text = f"😀 {value + ⟦* 2}"',"unexpected_token","'*'",["identifier"]),
    ("field_unexpected_character",'val text = f"😀 {value + ⟦$}"',"unexpected_character","'$'",[]),
    ("field_crlf",'val text = f"""first\r\n😀 {value +⟦}\r\nend"""',"unexpected_eof","end of input",["identifier"]),
    ("long_unexpected_token","val value ⟦"+"9"*300,"unexpected_token","'"+"9"*48+"…'",["'='"]),
]


def grammar_audit(engines,failures):
    positions=0
    inventory={}
    for engine,parser in engines:
        catalogue=terminal_labels(parser)
        inventory[engine]=len(catalogue)
        names=[t.name for t in parser.terminals if t.name not in parser.ignore_tokens]
        if set(names)-catalogue.keys():
            failures.append(dict(engine=engine,reason="missing terminal labels",names=sorted(set(names)-catalogue.keys())))
        if normalized_expected(["NAME","TARGET_NAME","_LPAR","_ARROW_LPAR","_LAMBDA_LPAR","NAME"],catalogue)!=["'('","identifier"]:
            failures.append(dict(engine=engine,reason="virtual label aliases not deduplicated"))
        for ident,marked,kind,received,required in GRAMMAR_CASES:
            before,after=marked.split(PRIMARY)
            source=before+after
            mapping=SourceMap(source)
            byte=len(before.encode("utf-8"))
            virtual=ident=="attribute_virtual_eof"
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                info=exc.grammar or {}
                expected=info.get("expected",[])
                invalid_labels=any(label not in catalogue.values() for label in expected)
                if (info.get("kind")!=kind or info.get("received")!=received
                        or not set(required)<=set(expected) or invalid_labels
                        or expected!=sorted(set(expected),key=lambda label:(not label.startswith("'"),label))
                        or kind=="unexpected_character" and expected
                        or received not in exc.message
                        or ident in {"missing_operand","field_eof","nested_field_eof","field_eof_spaces","field_crlf"}
                            and "expected an expression" not in exc.message
                        or "field" in ident and not exc.message.startswith("invalid interpolation expression:")
                        or exc.related):
                    failures.append(dict(id=ident,engine=engine,reason="grammar diagnostic content",
                                         actual=info,message=exc.message,expected_required=required))
                if "field" in ident and exc.continuation is not None:
                    failures.append(dict(id=ident,engine=engine,reason="closed interpolation marked as continuable"))
                physical=mapping.from_original_byte(byte)
                rendered=render_diagnostic(source,exc)
                expected_prefix=f"{physical.line+1}:{physical.scalar+1}: "
                if not rendered.startswith(expected_prefix):
                    failures.append(dict(id=ident,engine=engine,reason="physical diagnostic display",
                                         actual=rendered,expected_prefix=expected_prefix))
                for encoding in ENCODINGS:
                    positions+=1
                    report=diagnostic_points(mapping,exc,encoding)
                    pos=mapping.from_original_byte(byte)
                    if (report["primary"]["original_byte_offset"]!=byte
                            or report["primary"]["editor"]!=pos.lsp(encoding)
                            or report["primary"]["virtual_eof"]!=virtual
                            or report.get("grammar")!=info):
                        failures.append(dict(id=ident,engine=engine,encoding=encoding,
                                             reason="grammar diagnostic coordinates",actual=report,expected_byte=byte,
                                             expected_editor=pos.lsp(encoding),expected_virtual=virtual))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="raw parser error escaped",actual=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,reason="accepted invalid grammar case"))
    return positions,inventory


def rendering_corpus(engines,failures):
    fixtures=json.loads((HERE/"cases.json").read_text())["invalid"]
    count=grammar_count=structured_points=0
    for row in fixtures:
        source=row["source"]
        for engine,parser in engines:
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                try:
                    output=render_diagnostic(source,exc)
                    assert output
                    count+=1
                    # All fixtures are decoded UTF-8 snapshots, including
                    # those rejected by physical-source validation. Check
                    # their actual structured primary/related coordinates,
                    # not only the printable CLI fallback.
                    mapping=SourceMap(source)
                    for encoding in ENCODINGS:
                        report=diagnostic_points(mapping,exc,encoding)
                        rows=[report["primary"],*report["related"]]
                        assert len(rows)==1+len(exc.related)
                        for point in rows:
                            position=mapping.from_lsp(**point["editor"],encoding=encoding)
                            assert position.original_byte_offset==point["original_byte_offset"]
                            assert position.normalized_offset==point["normalized_offset"]
                            assert mapping.from_original_byte(position.original_byte_offset)==position
                            structured_points+=1
                    if exc.grammar is not None:
                        grammar_count+=1
                        assert all(label in terminal_labels(parser).values()
                                   for label in exc.grammar["expected"])
                except (ValueError,AssertionError) as defect:
                    failures.append(dict(id=row["id"],engine=engine,reason="corpus diagnostic rendering",
                                         diagnostic=str(exc),error=repr(defect)))
            except LarkError as exc:
                failures.append(dict(id=row["id"],engine=engine,reason="raw parser error escaped",
                                     diagnostic=str(exc)))
            else:
                failures.append(dict(id=row["id"],engine=engine,reason="invalid corpus source accepted"))
    return count,grammar_count,structured_points


def multiple_delimiter_diagnostics(engines,failures):
    # More than one related point is useful when the unclosed field
    # itself contains another unclosed group or quoted literal.
    cases=[
        ('val text = f"😀 {call("', "unclosed f-string field", "{",
         [("quote encountered here",'"',True),("unclosed inner delimiter","(",False)]),
        ('val text = f"{call(\n', "unclosed f-string field", "{",
         [("physical line ends here","\n",False),("unclosed inner delimiter","(",False)]),
        ('val text = f"""{"bad\nrest}"""', "multi-line f-string field", "\n",
         [("field opened here","{",False),("opening quote",'"bad',False)]),
        ("val value = )", "unmatched closing delimiter", ")", []),
        ('val text = f"stray }"', "single closing brace in format string", "}", []),
    ]
    primary_checks=related_checks=editor_checks=0
    def point(source,marker,last=False):
        offset=source.rindex(marker) if last else source.index(marker)
        prefix=source[:offset]
        return prefix.count("\n")+1,len(prefix.rsplit("\n",1)[-1])+1
    for source,fragment,primary,related in cases:
        expected=tuple((label,*point(source,marker,last)) for label,marker,last in related)
        for engine,parser in engines:
            primary_checks+=1
            related_checks+=len(expected)
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if (exc.line,exc.column)!=point(source,primary) or fragment not in exc.message or exc.related!=expected:
                    failures.append(dict(engine=engine,source=source,reason="multiple delimiter locations",
                                         actual=str(exc),related=exc.related,expected=expected))
                mapping=SourceMap(source)
                for encoding in ENCODINGS:
                    report=diagnostic_points(mapping,exc,encoding)
                    if len(report["related"])!=len(related):
                        failures.append(dict(engine=engine,source=source,reason="multiple related editor count"))
                        continue
                    for row,(label,marker,last) in zip(report["related"],related):
                        editor_checks+=1
                        offset=source.rindex(marker) if last else source.index(marker)
                        prefix=source[:offset]
                        tail=prefix.rsplit("\n",1)[-1]
                        col={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                             "utf-32":len(tail)}[encoding]
                        if (row["label"]!=label or row["original_byte_offset"]!=len(prefix.encode("utf-8"))
                                or row["editor"]!={"line":prefix.count("\n"),"character":col}):
                            failures.append(dict(engine=engine,source=source,reason="related editor coordinate",actual=row))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source,reason="raw delimiter error",actual=str(exc)))
            else:
                failures.append(dict(engine=engine,source=source,reason="accepted invalid delimiter structure"))
    return primary_checks,related_checks,editor_checks


def pattern_group_conflicts(engines,failures):
    """A repeated logical binder may have multiple physical sites on either side."""
    # The source markers distinguish the first and subsequent occurrences of
    # each of the two groups. They are independent of the pattern tree.
    earlier_extra="⟨"
    later_extra="⟩"
    labels={RELATED:"previous binding",earlier_extra:"alternate previous pattern binding",
            later_extra:"alternate duplicate pattern binding"}

    def group(count,first,extra):
        if count==1:
            return "val "+first+"item"
        return "("+" | ".join(f"P{i}(val {first if i==0 else extra}item)"
                              for i in range(count))+")"

    containers=[
        ("tuple","({left}, {right})"),
        ("list","[{left}, {right}]"),
        ("record","record(first = {left}, second = {right})"),
        ("payload_positional","Pair({left}, {right})"),
        ("payload_named","Pair(first = {left}, second = {right}, *_)"),
        ("nested","Outer(record(first = ({left},), second = [{right}]))"),
        # The second outer alternative is a separate hypothetical branch,
        # not a site of either group in the diagnosed first branch.
        ("outer_alternative","Wrapper(({left}, {right})) | Alternate(val item)"),
    ]
    cases=[]
    for ident,template in containers:
        for a in range(1,4):
            for b in range(1,4):
                pattern=template.format(left=group(a,RELATED,earlier_extra),
                                        right=group(b,PRIMARY,later_extra))
                cases.append((f"{ident}_{a}_{b}","match input:\n    case "+pattern+":\n        pass","item"))
    cases.extend([
        ("ungrouped","match input:\n    case (A(val ⟪item) | B(val ⟨item), val ⟦item):\n        pass","item"),
        ("rest_groups","match input:\n    case ([*val ⟪item] | A(val ⟨item), B(val ⟦item) | [*val ⟩item]):\n        pass","item"),
        ("mixed_capture_rest","match input:\n    case [A(val ⟪item) | B(val ⟨item), *val ⟦item]:\n        pass","item"),
        ("nested_alternatives","match input:\n    case ((A(val ⟪item) | (B(val ⟨item) | C(val ⟨item))), ((D(val ⟦item) | E(val ⟩item)) | F(val ⟩item))):\n        pass","item"),
        ("unicode_crlf",'match input:\r\n    case (\r\n        A("😀", val ⟪имя) | B(val ⟨имя),\r\n        C("é", val ⟦имя) | D(val ⟩имя),\r\n    ) if valid(имя):\r\n        pass',"имя"),
        ("unrelated_binders","match input:\n    case (A(val ⟪item, val other) | B(val ⟨item, val other), C(val ⟦item, val other) | D(val ⟩item, val other)):\n        pass","item"),
        ("larger_previous","match input:\n    case (A(val ⟪item, val first, val second) | B(val ⟨item, val first, val second), C(val ⟦item) | D(val ⟩item)):\n        pass","item"),
        ("larger_duplicate_order","match input:\n    case ((val other, val ⟪item), (val ⟦item, (val first, val second, val other))):\n        pass","item"),
        ("prior_accumulator_swapped","match input:\n    case (A(val ⟪item) | B(val ⟨item), record(a = val first, b = val second, c = val third), C(val ⟦item, val extra) | D(val ⟩item, val extra)):\n        pass","item"),
        ("reversed_duplicate_branch","match input:\n    case ((val other, val ⟪item), A(val ⟦item, val other, val extra) | B(val extra, val other, val ⟩item)):\n        pass","item"),
        ("prior_child_not_first","match input:\n    case (record(a = val first, b = val second, c = val third), A(val ⟪item) | B(val ⟨item), C(val ⟦item) | D(val ⟩item)):\n        pass","item"),
        ("nested_prior_map","match input:\n    case (Outer(record(payload = A(val ⟪item, val extra) | B(val ⟨item, val extra), other = val other)), C(val ⟦item) | D(val ⟩item)):\n        pass","item"),
        ("many_sites","match input:\n    case ("+group(32,RELATED,earlier_extra)+", "+group(32,PRIMARY,later_extra)+"):\n        pass","item"),
    ])
    primary_checks=related_checks=editor_checks=0
    for ident,marked,name in cases:
        physical=[]
        offsets=[]
        byte=0
        for ch in marked:
            if ch in {PRIMARY,*labels}:
                offsets.append((ch,byte))
            else:
                physical.append(ch)
                byte+=len(ch.encode("utf-8"))
        source="".join(physical)
        raw=source.encode("utf-8")
        mapping=SourceMap(source)

        def expected(byte,encoding):
            prefix=raw[:byte].decode("utf-8").replace("\r\n","\n")
            line=prefix.count("\n")
            tail=prefix.rsplit("\n",1)[-1]
            column={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                    "utf-32":len(tail)}[encoding]
            return dict(line=line,character=column)

        primary_byte=next(byte for ch,byte in offsets if ch==PRIMARY)
        related_bytes=[(labels[ch],byte) for ch,byte in offsets if ch in labels]
        position=expected(primary_byte,"utf-32")
        wanted_primary=(position["line"]+1,position["character"]+1)
        wanted_related=[]
        for label,byte in related_bytes:
            p=expected(byte,"utf-32")
            wanted_related.append((label,p["line"]+1,p["character"]+1))
        for engine,parser in engines:
            primary_checks+=1
            related_checks+=len(wanted_related)
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=wanted_primary or exc.related!=tuple(wanted_related)
                        or exc.message!="duplicate pattern binding: "+name):
                    failures.append(dict(id=ident,engine=engine,reason="pattern group collision",actual=str(exc),
                                         expected=wanted_primary,related=wanted_related))
                    continue
                for encoding in ENCODINGS:
                    report=diagnostic_points(mapping,exc,encoding)
                    wanted=[(None,primary_byte),*related_bytes]
                    actual=[report["primary"],*report["related"]]
                    for row,(label,byte) in zip(actual,wanted):
                        editor_checks+=1
                        if (row.get("label")!=label or row["editor"]!=expected(byte,encoding)
                                or row["original_byte_offset"]!=byte
                                or not raw[byte:].startswith(name.encode("utf-8"))):
                            failures.append(dict(id=ident,engine=engine,encoding=encoding,
                                                 reason="pattern group editor location",actual=row,byte=byte))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="grammar error instead of pattern conflict",actual=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,reason="accepted conflicting pattern groups"))
    return dict(pattern_group_conflict_cases=len(cases),pattern_group_conflict_primary=primary_checks,
                pattern_group_conflict_related=related_checks,pattern_group_conflict_editor=editor_checks)


def contextual_origin_conflicts(engines,failures):
    """The written header binder conflicts with a contextual origin, not a token named result/value/Self."""
    cases=[]
    result_label={RELATED:"contextual result introduced here",
                  "⟨":"same contextual result in another ensures"}
    result_owners=[
        ("parameter","function run(⟦result: Int):\n{clauses}\n    pass",4),
        ("generic","function run[⟦result]():\n{clauses}\n    pass",4),
        ("constant_generic","function run[comptime ⟦result: Int]():\n{clauses}\n    pass",4),
        ("capture","function run():\n{clauses}\n    captures [borrow ⟦result]\n    pass",4),
        ("interface","interface Check:\n    function run(⟦result: Int) -> Int:\n{clauses}",8),
        ("interface_generic","interface Check:\n    function run[⟦result]() -> Int:\n{clauses}",8),
        ("extend","extend Item:\n    function run(⟦result: Int):\n{clauses}\n        pass",8),
        ("impl","impl Check for Item:\n    function run(⟦result: Int):\n{clauses}\n        pass",8),
        ("foreign",'@extern("C")\nfunction run(⟦result: Int) -> Int:\n{clauses}',4),
        ("export",'@export("C")\nfunction run(⟦result: Int) -> Int:\n{clauses}\n    return 0',4),
        ("nested","function outer():\n    function run(⟦result: Int):\n{clauses}\n        pass",8),
        ("attributed_crlf",'function run(\n    @tag("😀") borrow ⟦result: Int,\n):\n{clauses}\n    pass',4),
    ]
    for owner,template,indent in result_owners:
        for count in (1,2,3):
            clauses="\n".join([" "*indent+"requires true"]+
                              [" "*indent+(RELATED if i==0 else "⟨")+"ensures true" for i in range(count)])
            source=template.format(clauses=clauses)
            if owner=="attributed_crlf":
                source=source.replace("\n","\r\n")
            cases.append((f"result_{owner}_{count}",source,"result is contextual in ensures",result_label))
    value_label={RELATED:"contextual value introduced here"}
    cases.extend([
        ("where_type_generic","distinct type Positive[⟦value] = Int ⟪where value > 0",
         "value is contextual in where",value_label),
        ("where_const_generic","distinct type Positive[comptime ⟦value: Int] = Int ⟪where value > 0",
         "value is contextual in where",value_label),
        ("where_multiline_crlf",'distinct type Positive[\r\n    @tag("😀") comptime\r\n    ⟦value: Int,\r\n] = Int ⟪where value > 0',
         "value is contextual in where",value_label),
    ])
    self_label={RELATED:"contextual Self introduced by this associated declaration"}
    self_owners=[
        ("interface","@tag\npublic ⟪interface Reader[{generic}]:\n    function read() -> Int",
         "@tag\npublic ⟪interface Reader:\n    function ready() -> Bool\n    function read[{generic}]() -> Int"),
        ("impl","@tag\n⟪impl [{generic}] Reader for Buffer:\n    function read() -> Int:\n        return 0",
         "@tag\n⟪impl Reader for Buffer:\n    function ready() -> Bool:\n        return true\n    function read[{generic}]() -> Int:\n        return 0"),
        ("extend","@tag\n⟪extend [{generic}] Buffer:\n    function read() -> Int:\n        return 0",
         "@tag\n⟪extend Buffer:\n    function ready() -> Bool:\n        return true\n    function read[{generic}]() -> Int:\n        return 0"),
    ]
    for owner,owner_template,member_template in self_owners:
        for place,template,fragment in [
                ("owner",owner_template,"Self is contextual in interface/impl/extend declarations"),
                ("member",member_template,"Self is contextual in associated type signatures")]:
            for kind,generic in [("type","⟦Self"),("const",'@tag("😀") comptime ⟦Self: Int')]:
                source=template.format(generic=generic)
                if kind=="const":
                    source=source.replace("\n","\r\n")
                cases.append((f"self_{owner}_{place}_{kind}",source,fragment,self_label))

    primary_checks=related_checks=editor_checks=0
    for ident,marked,fragment,labels in cases:
        physical=[]
        offsets=[]
        byte=0
        for ch in marked:
            if ch in {PRIMARY,*labels}:
                offsets.append((ch,byte))
            else:
                physical.append(ch)
                byte+=len(ch.encode("utf-8"))
        source="".join(physical)
        raw=source.encode("utf-8")
        mapping=SourceMap(source)
        def expected(byte,encoding="utf-32"):
            prefix=raw[:byte].decode("utf-8").replace("\r\n","\n")
            line=prefix.count("\n")
            tail=prefix.rsplit("\n",1)[-1]
            column={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                    "utf-32":len(tail)}[encoding]
            return dict(line=line,character=column)
        primary_byte=next(byte for ch,byte in offsets if ch==PRIMARY)
        related_bytes=[(labels[ch],byte) for ch,byte in offsets if ch in labels]
        point=expected(primary_byte)
        wanted_primary=(point["line"]+1,point["character"]+1)
        wanted_related=[]
        for label,byte in related_bytes:
            p=expected(byte)
            wanted_related.append((label,p["line"]+1,p["character"]+1))
        for engine,parser in engines:
            primary_checks+=1
            related_checks+=len(wanted_related)
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=wanted_primary or exc.related!=tuple(wanted_related)
                        or fragment not in exc.message):
                    failures.append(dict(id=ident,engine=engine,reason="contextual origin conflict",actual=str(exc),
                                         expected=wanted_primary,related=wanted_related))
                    continue
                for encoding in ENCODINGS:
                    report=diagnostic_points(mapping,exc,encoding)
                    expected_rows=[(None,primary_byte),*related_bytes]
                    actual=[report["primary"],*report["related"]]
                    for row,(label,byte) in zip(actual,expected_rows):
                        editor_checks+=1
                        if (row.get("label")!=label or row["editor"]!=expected(byte,encoding)
                                or row["original_byte_offset"]!=byte):
                            failures.append(dict(id=ident,engine=engine,encoding=encoding,reason="contextual editor origin",actual=row))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="grammar error instead of contextual conflict",actual=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,reason="accepted contextual header collision"))
    # These spellings do not become reserved outside their context.
    valid=[
        "function run(result: Int):\n    requires result > 0\n    return result",
        "function run():\n    captures [result]\n    return result",
        "function run():\n    ensures valid(result)\n    val result = 1\n    return result",
        "function run():\n    ensures valid((result) => result)\n    pass",
        "distinct type Positive[value] = Int",
        "function run[Self](value: Self):\n    return value",
        "struct Holder[Self]:\n    value: Self",
        "extend Item:\n    function run(value: Self):\n        function nested[Self]():\n            pass\n        return value",
        "interface Reader:\n    function read(borrow self: Self) -> Self",
    ]
    valid_checks=0
    for engine,parser in engines:
        for source in valid:
            valid_checks+=1
            try:
                parse_source(source,parser)
            except (LarkError,SyntaxRuleError) as exc:
                failures.append(dict(engine=engine,source=source,reason="contextual name unexpectedly reserved",actual=str(exc)))
    return dict(contextual_origin_conflict_cases=len(cases),contextual_origin_primary=primary_checks,
                contextual_origin_related=related_checks,contextual_origin_editor=editor_checks,
                contextual_origin_valid=valid_checks)


def tuple_target_conflicts(engines,failures):
    """The first repeated leaf in the entire target is the primary conflict."""
    # Additional later duplicate occurrences are deliberately left unmarked.
    # The expected pair comes from the entire target's physical source order,
    # not from which nested tuple happens to be visited first.
    targets=[
        ("outer_then_inner","(⟪item, (⟦item, item))","item"),
        ("competing_names","(⟪a, (b, ⟦a, b))","a"),
        ("nested_singleton","((⟪item,), ((⟦item, item), _))","item"),
        ("discards","(⟪item, ((_, ⟦item), item))","item"),
        ("sibling_tuples","((⟪left, other), (⟦left, (other, left)))","left"),
        ("inner_first","(outer, (⟪item, (⟦item, item)))","item"),
        ("earliest_inner","((⟪item, ⟦item), item)","item"),
        ("unicode","(⟪имя, (other, ⟦имя, other))","имя"),
    ]
    contexts=[
        ("val","val {target} = source"),
        ("var","var {target} = source"),
        ("annotated","val {target}: TupleType = source"),
        ("value_do","val {target} = do:\n    source"),
        ("value_if","var {target} = if ready:\n    source\nelse:\n    other"),
        ("for","for {target} in values:\n    pass"),
        ("with","with val {target} = acquire():\n    pass"),
        ("value_with","val result = with val {target} = acquire():\n    source"),
        ("local","function run():\n    val {target} = source\n    pass"),
    ]
    cases=[]
    for shape,target,name in targets:
        for context,template in contexts:
            source=template.format(target=target)
            if shape=="unicode":
                source=('val text = "😀"\n'+source).replace("\n","\r\n")
            cases.append((shape+"_"+context,source,name))
    cases.append(("multiline_crlf",'val text = "😀"\r\nval (\r\n    ⟪имя,\r\n    (other,\r\n      ⟦имя, other),\r\n) = source',"имя"))
    deep="(⟦item, item)"
    for i in range(128):
        deep=f"(part{i}, "+deep+")"
    cases.append(("deep_target","val (⟪item, "+deep+") = source","item"))
    primary_checks=related_checks=editor_checks=0
    for ident,marked,name in cases:
        source,positions=decode_source(marked)
        wanted=positions[PRIMARY]
        related=(("previous binding",*positions[RELATED]),)
        mapping=SourceMap(source)
        bytes_by_marker={marker:len(marked[:marked.index(marker)].replace(PRIMARY,"").replace(RELATED,"").encode("utf-8"))
                         for marker in (PRIMARY,RELATED)}
        raw=source.encode("utf-8")
        for engine,parser in engines:
            primary_checks+=1
            related_checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=wanted or exc.related!=related
                        or exc.message!="duplicate tuple binding: "+name):
                    failures.append(dict(id=ident,engine=engine,reason="tuple target first duplicate",actual=str(exc),
                                         expected=wanted,related=related))
                    continue
                for encoding in ENCODINGS:
                    report=diagnostic_points(mapping,exc,encoding)
                    for row,marker in ((report["primary"],PRIMARY),(report["related"][0],RELATED)):
                        editor_checks+=1
                        byte=bytes_by_marker[marker]
                        prefix=raw[:byte].decode("utf-8").replace("\r\n","\n")
                        line=prefix.count("\n")
                        tail=prefix.rsplit("\n",1)[-1]
                        column={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                                "utf-32":len(tail)}[encoding]
                        if (row["original_byte_offset"]!=byte or row["editor"]!={"line":line,"character":column}
                                or not raw[byte:].startswith(name.encode("utf-8"))):
                            failures.append(dict(id=ident,engine=engine,encoding=encoding,reason="tuple duplicate editor point",actual=row))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="grammar error instead of tuple collision",actual=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,reason="accepted duplicate target"))
    return dict(tuple_target_conflict_cases=len(cases),tuple_target_primary=primary_checks,
                tuple_target_related=related_checks,tuple_target_editor=editor_checks)


def ordered_forms_audit(engines,failures):
    from itertools import product, permutations
    checks=accepted=rejected=0

    def point(source,offset):
        prefix=source[:offset]
        return prefix.count("\n")+1,len(prefix.rsplit("\n",1)[-1])+1

    def check(source,expected,fragment,label):
        nonlocal checks,accepted,rejected
        for engine,parser in engines:
            checks+=1
            try:
                parse_source(source,parser)
                accepted+=1
                if expected is not None:
                    failures.append(dict(engine=engine,source=source,reason="accepted order violation",expected=expected))
            except SyntaxRuleError as exc:
                rejected+=1
                if (expected is None or (exc.line,exc.column)!=expected[0] or
                        exc.related!=((label,*expected[1]),) or fragment not in exc.message):
                    failures.append(dict(engine=engine,source=source,reason="ordered form diagnostic",
                                         actual=str(exc),related=exc.related,expected=expected))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source,reason="raw grammar error",actual=str(exc)))

    # For each list independently specify the monotone 0*1* contract.
    # Position/label spellings and offsets are constructed before parsing.
    for family,open_shape in (("argument",False),("parameter",False),("pattern",False),("pattern",True)):
        for size in range(1,5):
            for order in product((0,1),repeat=size):
                if family=="argument":
                    prefix,suffix="f(",")"
                    entries=[f"value_{i}" if kind==0 else f"name_{i} = 1" for i,kind in enumerate(order)]
                    fragment,label="positional argument after named argument","first named argument"
                elif family=="parameter":
                    prefix,suffix="function f(","):\n    pass"
                    entries=[f"value_{i}: Int"+(" = 1" if kind else "") for i,kind in enumerate(order)]
                    fragment,label="required parameter after default parameter","first default parameter"
                else:
                    prefix="match value:\n    case Payload("
                    suffix=(", *_" if open_shape else "")+"):\n        pass"
                    entries=["_" if kind==0 else f"field_{i} = _" for i,kind in enumerate(order)]
                    fragment,label="positional pattern after named pattern","first named pattern"
                source=prefix+", ".join(entries)+suffix
                offsets=[]
                cursor=len(prefix)
                for item in entries:
                    offsets.append(cursor)
                    cursor+=len(item)+2
                first=next((i for i,kind in enumerate(order) if kind==1),None)
                violation=next((i for i,kind in enumerate(order) if kind==0 and first is not None and i>first),None)
                expected=None if violation is None else (point(source,offsets[violation]),point(source,offsets[first]))
                check(source,expected,fragment,label)

    clause_text=("requires true","ensures true","effects []","captures []")
    for order in permutations(range(4)):
        source="function f():\n"+"".join("    "+clause_text[i]+"\n" for i in order)+"    pass"
        violation=next((i for i in range(1,len(order)) if order[i-1]>order[i]),None)
        expected=None if violation is None else ((violation+2,5),(violation+1,5))
        check(source,expected,"contract order","preceding contract clause")
    check("function f():\n    requires true\n    requires false\n    ensures true\n    ensures false\n    effects []\n    captures []\n    pass",
          None,"contract order","preceding contract clause")
    check("function f():\n    requires true\n    ensures true\n    ensures false\n    requires true\n    pass",
          ((5,5),(4,5)),"contract order","preceding contract clause")
    return checks,accepted,rejected


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    for ident,marked,fragment,label in CASES:
        source,positions=decode_source(marked)
        wanted=positions[PRIMARY]
        related=((label,*positions[RELATED]),)
        for engine,parser in engines:
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                actual=(exc.line,exc.column)
                rendered=f"{label} at {related[0][1]}:{related[0][2]}"
                if actual!=wanted or exc.related!=related or fragment not in str(exc) or rendered not in str(exc):
                    failures.append(dict(id=ident,engine=engine,expected=wanted,
                                         expected_related=related,actual=actual,related=exc.related,
                                         message=str(exc)))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="grammar rejection before targeted diagnostic",message=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,reason="accepted invalid source"))
    order_checks,order_accepted,order_rejected=ordered_forms_audit(engines,failures)
    multi_primary,multi_related,multi_editor=multiple_delimiter_diagnostics(engines,failures)
    group_conflicts=pattern_group_conflicts(engines,failures)
    contextual_origins=contextual_origin_conflicts(engines,failures)
    tuple_conflicts=tuple_target_conflicts(engines,failures)
    grammar_positions,inventory=grammar_audit(engines,failures)
    rendered_corpus,grammar_corpus,structured_corpus_points=rendering_corpus(engines,failures)
    result=dict(cases=len(CASES),engines=len(engines),primary_checks=len(CASES)*len(engines),
                grammar_cases=len(GRAMMAR_CASES),grammar_positions=grammar_positions,
                multi_delimiter_primary=multi_primary,multi_delimiter_related=multi_related,multi_delimiter_editor=multi_editor,
                ordered_form_checks=order_checks,ordered_form_accepted=order_accepted,ordered_form_rejected=order_rejected,
                terminal_catalogue_sizes=inventory,rendered_invalid_corpus=rendered_corpus,
                grammar_invalid_corpus=grammar_corpus,
                structured_corpus_points=structured_corpus_points,
                related_checks=len(CASES)*len(engines),failures=failures,**group_conflicts,**contextual_origins,**tuple_conflicts,
                limitations=["point positions in normalized source and mapped UTF-8/16/32 editor encodings, not visual highlight ranges",
                             "expected labels describe parser-state alternatives, not guaranteed repairs"])
    (HERE/"diagnostic-results.json").write_text(json.dumps(result,ensure_ascii=True,indent=2)+"\n")
    print(f"Diagnostics: {len(CASES)} scenarios, {result['primary_checks']} primary and "
          f"{result['related_checks']} related locations; {len(GRAMMAR_CASES)} grammar scenarios, "
          f"{grammar_positions} editor positions; {order_checks} ordered forms; {rendered_corpus} invalid corpus diagnostics, "
          f"{structured_corpus_points} corpus editor points, {len(failures)} failures")
    print(f"Pattern group conflicts: {group_conflicts['pattern_group_conflict_primary']} primary, "
          f"{group_conflicts['pattern_group_conflict_related']} related, "
          f"{group_conflicts['pattern_group_conflict_editor']} editor locations")
    print(f"Contextual origins: {contextual_origins['contextual_origin_primary']} primary, "
          f"{contextual_origins['contextual_origin_related']} related, "
          f"{contextual_origins['contextual_origin_editor']} editor locations, "
          f"{contextual_origins['contextual_origin_valid']} valid contexts")
    print(f"Whole tuple targets: {tuple_conflicts['tuple_target_primary']} primary, "
          f"{tuple_conflicts['tuple_target_related']} related, {tuple_conflicts['tuple_target_editor']} editor locations")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("primary/related diagnostic coordinates")
