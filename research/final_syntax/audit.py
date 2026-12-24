"""Independent pain-oriented audit of Syntax 1.0; failures remain visible.

Run using run-check.sh --audit. Expected rejection is either normative,
a proposed guardrail (not yet syntax), or a context-boundary check.
No source program is executed and no human comprehension is measured.
"""
import json
import re
from collections import Counter
from pathlib import Path

from validate import (DOC, HERE, ROOT, documentation_examples, SyntaxRuleError, LarkError, parse_source, read_source)
from naming import naming_audit

# id, group, scope, expected acceptance, source
CASES = [
    ("layout_else", "G06", "normative", True, "if ready:\n    work()\nelse:\n    wait()"),
    ("layout_bad_dedent", "G06", "normative", False, "if ready:\n    work()\n  wait()"),
    ("layout_comment_only", "G06", "normative", True, "if ready:\n    # comment\n    work()\n    # end"),
    ("layout_tabs", "G06", "normative", False, "if ready:\n\twork()"),
    ("layout_continuation", "G06", "normative", True, "val total = (a\n    + b)"),
    ("layout_no_continuation", "G06", "normative", False, "val total = a\n    + b"),
    ("assignment_condition", "G01", "normative", False, "if x = y:\n    work()"),
    ("assignment_chain", "G01", "normative", False, "x = y = 1"),
    ("increment", "G02", "normative", False, "val a = x++"),
    ("effect_sequence", "G05", "normative", False, "val a = f(), g()"),
    ("explicit_short_circuit", "G03", "normative", True, "val ok = ready and not failed"),
    ("symbolic_logic", "G03", "normative", False, "val ok = ready && not failed"),
    ("numeric_word_boundary", "G03", "normative", False, "val ok = 1and true"),
    ("comparison_chain", "G04", "normative", False, "val ok = a < b < c"),
    ("bit_compare_parenthesized", "G04", "normative", True, "val ok = (flags & mask) != 0"),
    ("bit_compare_unparenthesized", "G04", "normative", False, "val ok = flags & mask != 0"),
    ("mixed_shift_sum", "G04", "normative", False, "val shifted = value << offset + 1"),
    ("mixed_shift_sum_grouped", "G04", "normative", True, "val shifted = value << (offset + 1)"),
    ("pipe_step", "G08", "normative", True, "val y = source |> filter(it, good) |> collect"),
    ("pipe_error_postfix", "G09", "normative", True, "val y = source |> parse?"),
    ("pipe_error_grouped", "G09", "normative", True, "val y = (source |> parse)?"),
    ("pipe_comparison_grouped", "G04", "normative", True, "val ok = (source |> transform) == target"),
    ("pipe_bound_method", "G08", "normative", True, "val y = source |> object.transform"),
    ("pipe_factory_method", "G08", "normative", False, "val y = source |> factory().transform()"),
    ("pipe_named_first", "G08", "semantic", True, "val y = source |> f(it, value = other)"),
    ("generic_index_distinct", "G07", "normative", True, "val y = f::[List[Int]](items[0])"),
    ("generic_old_angle", "G07", "normative", False, "val y = f<List[Int]>(x)"),
    ("value_if_no_else", "G06", "normative", False, "val y = if ready:\n    1"),
    ("value_do_nested_if", "G06", "semantic", True, "val y = do:\n    if ready:\n        1\n    else:\n        2"),
    ("lambda_simple", "G08", "normative", True, "val f = (x) => x + 1"),
    ("default_after_required", "G07", "normative", False, "function f(x = 0, y: Int):\n    pass"),
    ("named_duplicate", "G07", "normative", False, "f(x = 1, x = 2)"),
    ("pattern_capture_explicit", "G07", "normative", True, "match x:\n    case Some(val number):\n        print(number)"),
    ("pattern_duplicate_capture", "G07", "normative", False, "match x:\n    case (val a, val a):\n        pass"),
    ("pattern_alt_different_capture", "G07", "normative", False, "match x:\n    case A(val a) | B(val b):\n        pass"),
    ("return_defer", "G09", "normative", False, "function f():\n    defer:\n        return 1"),
    ("propagate_defer", "G09", "normative", False, "function f():\n    defer:\n        print(load()?)"),
    ("propagate_defer_interpolation", "G09", "normative", False, 'function f():\n    defer:\n        print(f"{load()?}")'),
    ("propagate_contract", "G09", "normative", False, "function f():\n    requires load()?\n    pass"),
    ("propagate_contract_interpolation", "G09", "normative", False, 'function f():\n    requires f"{load()?}" == "x"\n    pass'),
    ("propagate_comptime_interpolation", "G09", "normative", False, 'comptime:\n    print(f"{load()?}")'),
    ("propagate_attr", "G09", "normative", False, "@tag(load()?)\nfunction f():\n    pass"),
    ("propagate_default", "G09", "normative", False, "function f(x = load()? ):\n    pass"),
    ("attr_empty", "G07", "normative", False, "@entry()\nfunction main():\n    pass"),
    ("entry_and_statement", "G12", "normative", False, "@entry\nfunction main():\n    pass\nprint(1)"),
    ("entry_module_comment", "G12", "normative", True, "# comment\nmodule sample\n@entry\nfunction start():\n    pass"),
    ("legacy_names_ordinary", "G12", "normative", True, "val async = 1\nval await = 2\nval null = 3"),
    ("unicode_nfc", "accessibility", "normative", True, "val размер = 1"),
    ("unicode_mixed_scripts", "accessibility", "normative", True, "val pаy = 1"),  # advisory Unicode warnings tested in unicode_audit.py
    ("bool_truthiness", "G03", "semantic", False, "if 1:\n    work()"),
    ("immutable_reassignment", "G10", "semantic", False, "val count = 1\ncount = 2"),
    ("unhandled_result", "G09", "semantic", False, "files.read_text(path)"),
    ("camel_case_allowed", "naming", "normative", True, "val someObject = 1"),
    ("pascal_value_allowed", "naming", "normative", True, "val SomeObject = 1"),
    ("snake_type_allowed", "naming", "normative", True, "struct some_type:\n    pass"),
]

def run(parser, *, strict=False):
    results=[]
    for ident,group,scope,expected,source in CASES:
        try:
            parse_source(source,parser)
            actual=True
            diagnostic=None
        except (LarkError,SyntaxRuleError) as exc:
            actual=False
            diagnostic=str(exc).splitlines()[0]
        status="DEFERRED" if scope=="semantic" else "MATCH" if actual==expected else "GAP"
        results.append(dict(id=ident,group=group,scope=scope,expected_accept=expected,
                            actual_accept=actual,status=status,source=source,diagnostic=diagnostic))
    # The reference parse tree is not a lossless AST: verify operator distinctions.
    collisions=[]
    for a,b in [("a + b","a - b"),("a < b","a == b"),("a in b","a not in b"),("a * b","a / b")]:
        x=parser.parse(a,start="expr"); y=parser.parse(b,start="expr")
        if x==y: collisions.append([a,b])
    trees=[(f"syntax.md block {i}",parse_source(c,parser)) for i,c in
           enumerate(documentation_examples(),1)]
    trees.extend((str(f.relative_to(ROOT)),parse_source(read_source(f),parser)) for f in sorted((ROOT/"examples").glob("*.lang")))
    report={"results":results,"counts":dict(Counter(r["status"] for r in results)),
            "operator_tree_collisions":collisions,"naming":naming_audit(trees)}
    (HERE/"pain-audit.json").write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n")
    print("Audit:",report["counts"])
    for r in results:
        if r["status"]=="GAP": print(f"GAP [{r['scope']}] {r['id']}")
    print("Reference tree collisions:",collisions)
    print("Naming:",json.dumps(report["naming"],ensure_ascii=False))
    if strict and (any(r["scope"]=="normative" and r["status"]=="GAP" for r in results)
                   or collisions or report["naming"]["exceptions"] or report["naming"]["unicode_warnings"]):
        raise AssertionError("normative audit or canonical naming regression")
