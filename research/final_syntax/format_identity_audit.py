"""Check layout identity including nested f-fields, and unsafe changes."""
import json
import sys

from lark.exceptions import LarkError

from deterministic import DeterministicParser
from format_identity import equivalent, rewrite_boundaries, source_equivalent
from format_audit import nest
from composition_audit import SEED, program, r
from tree_utils import equal
from validate import HERE, ROOT, SyntaxRuleError, documentation_examples, normalize_source, parse_source, read_source

# Same expression structure and exact literal payload (positive), or
# distinctions a formatter must not erase (negative).
PAIRS=[
    ("operator_spacing",'f"{a+b}"','f"{a + b}"',True),
    ("boundary_spacing",'f"{value}"','f"{  value  }"',True),
    ("nested_spacing",'f"{f"{x+1}"}"','f"{ f"{ x + 1 }" }"',True),
    ("map_spacing",'f"{ {key: value} }"','f"{  { key : value }  }"',True),
    ("pipeline_lambda",'f"{data |> ((x)=>process(config,x))}"',
     'f"{ data |> ((x) => process(config, x)) }"',True),
    ("multiline_text",'f"""start\n    {value+1}\nend"""',
     'f"""start\n    { value + 1 }\nend"""',True),
    ("literal_and_field",'f"{{literal}} {value}"','f"{{literal}} { value }"',True),
    ("nested_raw_literal",'f"{r"a b"}"','f"{ r"a b" }"',True),
    ("escape_spelling_same",r'f"\x41 {x}"',r'f"\x41 { x }"',True),
    ("attribute_expression",'f"{record(name=value)}"','f"{record( name = value )}"',True),
    ("map_vs_doubled_brace",'f"{ {key: value} }"','f"{{key: value}}"',False),
    ("text_whitespace",'f"prefix  {x}"','f"prefix {x}"',False),
    ("multiline_literal_indent",'f"""first\n    {x}"""','f"""first\n  {x}"""',False),
    ("field_name",'f"{x}"','f"{y}"',False),
    ("field_order",'f"{x}{y}"','f"{y}{x}"',False),
    ("field_operator",'f"{a+b}"','f"{a-b}"',False),
    ("propagation",'f"{load()?}"','f"{load()}"',False),
    ("ordinary_literal_data",'f"{r"a b"}"','f"{r"ab"}"',False),
    ("literal_escape_spelling",r'f"\x41 {x}"','f"A {x}"',False),
    ("quote_width",'f"{x}"','f"""{x}"""',False),
    ("explicit_grouping",'f"{a+b}"','f"{(a+b)}"',False),
    ("nested_literal_text",'f"{f"prefix {x}"}"','f"{f"prefix  {x}"}"',False),
    ("lambda_argument_order",'f"{data |> ((x) => f(x, config))}"',
     'f"{data |> ((x) => f(config, x))}"',False),
    ("ordinary_text","\"a b\"","\"ab\"",False),
]


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    pair_checks=0
    for ident,a,b,wanted in PAIRS:
        for engine,parser in engines:
            pair_checks+=1
            try:
                left=parse_source("val value = "+a,parser)
                right=parse_source("val value = "+b,parser)
                actual=equivalent(left,right)
                if actual!=wanted or equal(left,right):
                    failures.append(dict(id=ident,engine=engine,expected=wanted,actual=actual,
                                         raw_equal=equal(left,right)))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))

    corpus=[(f"doc:{i}",source) for i,source in enumerate(documentation_examples(),1)]
    corpus.extend((str(f.relative_to(ROOT)),read_source(f)) for f in sorted((ROOT/"examples").glob("*.lang")))
    fixtures=json.loads((HERE/"cases.json").read_text())
    corpus.extend(("positive:"+case["id"],case["source"]) for case in fixtures["valid"])
    # Add a deliberately noncanonical map and nested shape, so boundary
    # normalization is exercised rather than simply re-parsing unchanged text.
    corpus.extend([
        ("map_boundary",'val value = f"{    {key: value}    }"'),
        ("nested_boundary",'val value = f"{   f"{   value   }"   }"'),
        ("adjacent_fields",'val value = f"{a}{b}{ {key: value} }"'),
        ("crlf_nested",'val value = f"""line\r\n    {f"{  value  }"}\r\nend"""'),
    ])
    generated_candidates=200
    r.seed(SEED+1)
    corpus.extend((f"generated:{i}",program()) for i in range(generated_candidates))
    source_checks=field_checks=changed_normalizations=idempotence_checks=generated_source_checks=0
    for label,source in corpus:
        if 'f"' not in source:
            continue
        source=normalize_source(source)
        for engine,parser in engines:
            try:
                tree=parse_source(source,parser)
                padded,count=rewrite_boundaries(source,tree,padding=True)
                if not count:
                    continue
                source_checks+=1
                generated_source_checks+=int(label.startswith("generated:"))
                field_checks+=count
                padded_tree=parse_source(padded,parser)
                if padded==source or not source_equivalent(source,tree,padded,padded_tree):
                    failures.append(dict(id=label,engine=engine,reason="field padding changed syntax identity"))
                normalized,_=rewrite_boundaries(padded,padded_tree)
                normalized_tree=parse_source(normalized,parser)
                changed_normalizations+=int(normalized!=padded)
                if not source_equivalent(source,tree,normalized,normalized_tree):
                    failures.append(dict(id=label,engine=engine,reason="boundary normalization changed syntax identity"))
                if label=="map_boundary" and normalized!='val value = f"{ {key: value} }"':
                    failures.append(dict(id=label,engine=engine,actual=normalized,reason="map boundary lost/canonical spacing"))
                again,_=rewrite_boundaries(normalized,normalized_tree)
                idempotence_checks+=1
                if again!=normalized:
                    failures.append(dict(id=label,engine=engine,reason="boundary normalization is not idempotent"))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(id=label,engine=engine,reason=str(exc)))

    # No implicit Python recursion in structural identity or boundary edits.
    depth=300
    deep_checks=0
    old_limit=sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(200)
        source="val value = "+nest("value",depth)
        for engine,parser in engines:
            deep_checks+=1
            try:
                tree=parse_source(source,parser)
                padded,count=rewrite_boundaries(source,tree,padding=True)
                padded_tree=parse_source(padded,parser)
                normalized,_=rewrite_boundaries(padded,padded_tree)
                if count!=depth or not equivalent(tree,padded_tree) or normalized!=source:
                    failures.append(dict(id="deep",engine=engine,reason="nested formatting identity"))
            except (SyntaxRuleError,LarkError,RecursionError,ValueError,AssertionError) as exc:
                failures.append(dict(id="deep",engine=engine,reason=str(exc)))
    finally:
        sys.setrecursionlimit(old_limit)

    metadata_checks=0
    for engine,parser in engines:
        metadata_checks+=1
        source='val value = f"{x}"'
        raw=parser.parse(source+"\n",start="start")
        valid=parse_source(source,parser)
        try:
            equivalent(raw,valid)
            failures.append(dict(id="missing_metadata",engine=engine,reason="accepted unvalidated tree"))
        except ValueError:
            pass

    report=dict(pairs=len(PAIRS),pair_checks=pair_checks,source_checks=source_checks,
                generated_candidates=generated_candidates,generated_source_checks=generated_source_checks,
                metadata_checks=metadata_checks,
                field_checks=field_checks,changed_normalizations=changed_normalizations,
                idempotence_checks=idempotence_checks,depth=depth,deep_checks=deep_checks,failures=failures,
                limitations=["conservative structural formatting identity, not full semantic equivalence",
                             "reference boundary formatter only; no doc-comment association or production formatter"])
    (HERE/"format-identity-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Format identity: {pair_checks} pairs, {source_checks} sources / {field_checks} fields, "
          f"{idempotence_checks} idempotence checks, {deep_checks} depth-{depth} checks, {len(failures)} failures")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("structured format identity")
