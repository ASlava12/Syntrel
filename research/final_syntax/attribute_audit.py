"""Placement and known-header checking for the universal attribute syntax.

Generic attributes use the same surface grammar; target/type/repeatability
contracts of arbitrary library attributes remain HIR. No foreign code is
compiled or executed.
"""
import json
from lark.exceptions import LarkError
from validate import HERE, parse_source, SyntaxRuleError


TARGETS = [
    ("function", "<ATTR>\nfunction f(value: Int[32]) -> Int[32]:\n    return value", {"tag","export","entry"}),
    ("zero_function", "<ATTR>\nfunction f() -> Unit:\n    pass", {"tag","export","entry"}),
    ("foreign", "<ATTR>\nfunction f(value: Int[32]) -> Int[32]", {"extern"}),
    ("foreign_contract", "<ATTR>\nfunction f(value: Int[32]) -> Int[32]:\n    requires value >= 0\n    effects []", {"extern"}),
    ("module", "<ATTR>\nmodule sample", {"tag"}),
    ("init", "<ATTR>\ninit:\n    pass", {"tag"}),
    ("deinit", "<ATTR>\ndeinit:\n    pass", {"tag"}),
    ("alias", "<ATTR>\ntype Label = Text", {"tag"}),
    ("distinct_type", "<ATTR>\ndistinct type Label = Text where value != \"\"", {"tag"}),
    ("struct", "<ATTR>\nstruct Value:\n    pass", {"tag"}),
    ("field", "struct Value:\n    <ATTR>\n    value: Int", {"tag"}),
    ("enum", "<ATTR>\nenum Value:\n    Ready", {"tag"}),
    ("variant", "enum Value:\n    <ATTR>\n    Ready", {"tag"}),
    ("variant_payload", "enum Value:\n    Ready(<ATTR> value: Int)", {"tag"}),
    ("interface", "<ATTR>\ninterface Interface:\n    function f() -> Unit", {"tag"}),
    ("interface_signature", "interface Interface:\n    <ATTR>\n    function f() -> Unit", {"tag"}),
    ("interface_contract_signature", "interface Interface:\n    <ATTR>\n    function f() -> Unit:\n        effects []", {"tag"}),
    ("impl", "<ATTR>\nimpl Interface for Value:\n    function f() -> Unit:\n        pass", {"tag"}),
    ("impl_method", "impl Interface for Value:\n    <ATTR>\n    function f() -> Unit:\n        pass", {"tag"}),
    ("extend", "<ATTR>\nextend Value:\n    function f() -> Unit:\n        pass", {"tag"}),
    ("extend_method", "extend Value:\n    <ATTR>\n    function f() -> Unit:\n        pass", {"tag"}),
    ("parameter", "function f(<ATTR> value: Int):\n    pass", {"tag"}),
    ("discard_parameter", "function f(<ATTR> _: Int):\n    pass", {"tag"}),
    ("generic_parameter", "function f[<ATTR> T](value: T):\n    pass", {"tag"}),
    ("constant_parameter", "function f[<ATTR> comptime N: Int]():\n    pass", {"tag"}),
    ("record_type_field", "val value: record(<ATTR> name: Text) = source", {"tag"}),
    ("binding", "<ATTR>\nval value = 1", {"tag"}),
    ("value_binding", "<ATTR>\nval value = do:\n    1", {"tag"}),
    ("local_binding", "function f():\n    <ATTR>\n    val value = 1", {"tag"}),
    ("local_function", "function outer():\n    <ATTR>\n    function f() -> Unit:\n        pass", {"tag"}),
    ("comptime_function", "comptime:\n    <ATTR>\n    function f() -> Unit:\n        pass", {"tag"}),
    ("unsafe_function", "unsafe:\n    <ATTR>\n    function f() -> Unit:\n        pass", {"tag"}),
    ("local_foreign", "function outer():\n    <ATTR>\n    function f() -> Unit", set()),
    ("tuple_binding", "<ATTR>\nval (a, b) = pair", set()),
    ("discard_binding", "<ATTR>\nval _ = value", set()),
    ("statement", "<ATTR>\nprint(value)", set()),
    ("control_block", "<ATTR>\nif ready:\n    pass", set()),
    ("record_literal_field", "val value = record(<ATTR> name = text)", set()),
    ("call_argument", "f(<ATTR> value)", set()),
    ("lambda_parameter", "val f = (<ATTR> value) => value", set()),
    ("type_argument", "val value: List[<ATTR> Int] = source", set()),
]

ATTRIBUTES = [
    ("tag", "@tag"),
    ("tag", '@tag(name = "item")'),
    ("entry", "@entry"),
    ("extern", '@extern("C")'),
    ("export", '@export("C")'),
]


def abi_source(attribute, *, exported=False, signature="function f(value: Int[32]) -> Int[32]"):
    return attribute+"\n"+signature+(":\n    return value" if exported else "")


def run(parser):
    failures=[]
    placement_count=0
    for target,template,allowed in TARGETS:
        for kind,attr in ATTRIBUTES:
            # A one-parameter entry's type is a HIR question, including the
            # alias/inference case. Here only syntactic arity/mode is tested.
            expected=kind in allowed
            source=template.replace("<ATTR>",attr)
            placement_count+=1
            try:
                parse_source(source,parser)
                actual=True
                diagnostic=None
            except (LarkError,SyntaxRuleError) as exc:
                actual=False
                diagnostic=str(exc).splitlines()[0]
            if actual!=expected or diagnostic and "ambiguous grammar" in diagnostic:
                failures.append(dict(id=target,attribute=attr,expected=expected,
                                     actual=actual,diagnostic=diagnostic,source=source))

    cases=[]
    for exported in (False,True):
        name="export" if exported else "extern"
        for suffix,wanted in [
            ('("C")',True),
            ('(target.abi)',True),
            ('(abi = target.abi)',True),
            ('("C", symbol = "sample")',True),
            ('(abi = "C", symbol = "sample")',True),
            ('(symbol = "sample", abi = "C")',True),
            ('(symbol = "sample")',False),
            ('("C", abi = "C")',False),
            ('("C", "sample")',False),
            ('("C", symbol = "sample", extra = 1)',False),
            ('("C", unknown = "sample")',False),
            ('(unknown = "C")',False),
            ('("C", symbol = "one", symbol = "two")',False),
            ("",False),
            ("()",False),
        ]:
            cases.append((name+suffix,abi_source("@"+name+suffix,exported=exported),wanted))
        for signature,wanted in [
            ("function f(value: Int[32]) -> Int[32]", True),
            ("function f(value) -> Int[32]", False),
            ("function f(value: Int[32])", False),
            ("function f[T](value: T) -> T", False),
            ("function f(value: Int[32] = 1) -> Int[32]", False),
            ("function f(value: (borrow Buffer) -> Int[32]) -> Int[32]", True),
            ("function f(value: Ptr[UInt[8]]) -> Int[32]", True),
        ]:
            cases.append((name+"signature",abi_source("@"+name+'("C")',exported=exported,signature=signature),wanted))
    cases.extend([
        ("foreign_other_attribute",'@tag\n@extern("C")\nfunction f() -> Unit',True),
        ("foreign_other_attribute_reverse",'@extern("C")\n@tag\nfunction f() -> Unit',True),
        ("export_other_attribute",'@tag\n@export("C")\nfunction f() -> Unit:\n    pass',True),
        ("entry_other_attribute",'@tag\n@entry\nfunction f():\n    pass',True),
        ("double_extern",'@extern("C")\n@extern("C")\nfunction f() -> Unit',False),
        ("double_export",'@export("C")\n@export("C")\nfunction f() -> Unit:\n    pass',False),
        ("double_entry",'@entry\n@entry\nfunction f():\n    pass',False),
        ("entry_export",'@entry\n@export("C")\nfunction f() -> Unit:\n    pass',False),
        ("export_extern",'@export("C")\n@extern("C")\nfunction f() -> Unit',False),
        ("explicit_abi_source_visibility",'@export("C", symbol = "sample")\nprivate function f() -> Unit:\n    pass',True),
    ])
    for ident,source,wanted in cases:
        try:
            parse_source(source,parser)
            actual=True
            diagnostic=None
        except (LarkError,SyntaxRuleError) as exc:
            actual=False
            diagnostic=str(exc).splitlines()[0]
        if actual!=wanted or diagnostic and "ambiguous grammar" in diagnostic:
            failures.append(dict(id=ident,expected=wanted,actual=actual,source=source,diagnostic=diagnostic))

    result=dict(targets=len(TARGETS),placement_checks=placement_count,
                known_contract_checks=len(cases),failures=failures,
                limitations=["known attribute target/header syntax, not ABI compatibility or execution",
                             "arbitrary attribute contract resolution remains HIR"])
    (HERE/"attribute-results.json").write_text(json.dumps(result,ensure_ascii=True,indent=2)+"\n")
    print(f"Attributes: {placement_count} placement checks, {len(cases)} known-contract checks, {len(failures)} failures")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("attribute placement/contract checks failed")
