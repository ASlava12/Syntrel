"""Deterministic cross-product checks for compositional syntax and scope.

These are deliberately bounded, typed-ignorant grammar checks. They repeat
the same construct in different contexts to detect missing validation paths.
"""
import json
from pathlib import Path
from lark.exceptions import LarkError

from validate import parse_source, SyntaxRuleError, HERE
from naming import naming_audit

CONTEXTS = [
    ("script", "val value = <EXPR>", True),
    ("typed_do_script", "val outcome = do -> Result[Value, Error]:\n    val value = <EXPR>\n    Ok(value)", True),
    ("typed_do_defer", "function f():\n    defer:\n        val outcome = do -> Result[Value, Error]:\n            val value = <EXPR>\n            Ok(value)", True),
    ("plain_do_defer", "function f():\n    defer:\n        val outcome = do:\n            val value = <EXPR>\n            Ok(value)", False),
    ("typed_do_entry_initializer", "val outcome = do -> Result[Value, Error]:\n    val value = <EXPR>\n    Ok(value)\n@entry\nfunction start():\n    pass", True),
    ("typed_do_comptime", "comptime:\n    val outcome = do -> Result[Value, Error]:\n        val value = <EXPR>\n        Ok(value)", True),
    ("typed_do_inner_defer", "val outcome = do -> Result[Value, Error]:\n    defer:\n        print(<EXPR>)\n    Ok(value)", False),
    ("entry_initializer_before", "val value = <EXPR>\n@entry\nfunction start():\n    pass", False),
    ("entry_initializer_after", "@entry\nfunction start():\n    pass\nval value = <EXPR>", False),
    ("entry_visible_initializer", "public val value = <EXPR>\n@entry\nfunction start():\n    pass", False),
    ("entry_body", "@entry\nfunction start():\n    val value = <EXPR>", True),
    ("function", "function f():\n    val value = <EXPR>", True),
    ("nested_function_in_defer", "function f():\n    defer:\n        function inner():\n            val value = <EXPR>", True),
    ("function_default", "function f(value = <EXPR>):\n    pass", False),
    ("field_default", "struct Value:\n    value: Text = <EXPR>", False),
    ("attribute", "@tag(<EXPR>)\nstruct Value:\n    pass", False),
    ("attribute_inline", "function f(@tag(<EXPR>) value: Text):\n    pass", False),
    ("contract_requires", "function f():\n    requires check(<EXPR>)\n    pass", False),
    ("contract_ensures", "function f():\n    ensures check(<EXPR>)\n    pass", False),
    ("interface_contract", "interface I:\n    function f():\n        ensures check(<EXPR>)", False),
    ("invariant", "struct Value:\n    value: Text\n    invariant check(<EXPR>)", False),
    ("distinct_where", "distinct type Value = Text where check(<EXPR>)", False),
    ("defer", "function f():\n    defer:\n        print(<EXPR>)", False),
    ("defer_local_loop", "function f():\n    defer:\n        for item in values:\n            print(<EXPR>)", False),
    ("comptime", "comptime:\n    print(<EXPR>)", False),
    ("comptime_expression", "val value = comptime(<EXPR>)", False),
    ("compiletime_function", "comptime:\n    function f():\n        val value = <EXPR>", True),
    ("type_constant", "val value: Array[Int, comptime(<EXPR>)] = source", False),
    ("lazy", "function f():\n    val value = lazy(<EXPR>)", False),
    ("init", "init:\n    print(<EXPR>)", False),
    ("deinit", "deinit:\n    print(<EXPR>)", False),
    ("with_body", "function f():\n    with resource:\n        print(<EXPR>)", True),
    ("loop", "function f():\n    for item in values:\n        print(<EXPR>)", True),
]
EXPRESSIONS = [
    ("plain", "load()", None),
    ("direct", "load()?", "context"),
    ("grouped", "(load()?)", "context"),
    ("format", 'f"{load()?}"', "context"),
    ("format_nested", 'f"""{f"{load()?}"}"""', "context"),
    ("pipeline", "source |> load?", "context"),
    ("lambda", "() => load()?", None),
    ("format_lambda", 'f"{() => load()?}"', None),
    ("pipeline_lambda", "() => source |> load?", None),
]
LAYOUTS = [
    ("normal", ""),
    ("comment", "# header\n"),
    ("blank", "\n\n"),
]


def run(parser):
    failures=[]
    count=0
    for context,template,can_propagate in CONTEXTS:
        for expression,expr,rule in EXPRESSIONS:
            wanted=can_propagate if rule=="context" else True
            for layout,prefix in LAYOUTS:
                source=prefix+template.replace("<EXPR>",expr)
                count+=1
                try:
                    parse_source(source,parser)
                    actual=True
                    diagnostic=None
                except (LarkError,SyntaxRuleError) as exc:
                    actual=False
                    diagnostic=str(exc)
                if actual!=wanted or (not wanted and "cannot propagate" not in (diagnostic or "")):
                    failures.append(dict(context=context,expression=expression,layout=layout,
                                        expected=wanted,actual=actual,source=source,diagnostic=diagnostic))
    # The syntax remains permissive; lint warnings must be separate from errors.
    naming_cases=[
        ("canonical", "struct UserProfile:\n    user_name: Text\nfunction read_file(file_path: Text):\n    val file_content = load(file_path)", 0, 0),
        ("noncanonical", "struct user_profile:\n    userName: Text\nfunction readFile(filePath: Text):\n    val fileContent = load(filePath)", 5, 0),
        ("unicode", "struct 数据:\n    名称: Text\nval размер = 1", 0, 0),
        ("constant_candidate", "val MAX_SIZE = 42", 0, 1),
        ("external_names", '@extern("C", symbol = "SomeExternal")\nfunction some_external() -> Unit', 0, 0),
        ("same_casing_different_names", "val someObject = 1\nval some_object = 2", 1, 0),
    ]
    for label,source,warnings,deferred in naming_cases:
        tree=parse_source(source,parser)
        report=naming_audit([(label,tree)])
        actual=(len(report["exceptions"]),len(report["deferred"]))
        if actual!=(warnings,deferred):
            failures.append(dict(context="naming",case=label,expected=[warnings,deferred],actual=actual,source=source))
    result=dict(contexts=len(CONTEXTS),expressions=len(EXPRESSIONS),layouts=len(LAYOUTS),
                context_cases=count,naming_cases=len(naming_cases),failures=failures,
                limitations=["syntax/context only; not type checking or execution",
                             "finite cross-product, not proof of ambiguity freedom"])
    (HERE/"stress-results.json").write_text(json.dumps(result,ensure_ascii=False,indent=2)+"\n")
    print(f"Stress: {count} context checks, {len(naming_cases)} naming checks, {len(failures)} failures")
    for failure in failures[:12]:
        print(json.dumps(failure,ensure_ascii=False))
    if failures:
        raise AssertionError("compositional syntax stress checks failed")
