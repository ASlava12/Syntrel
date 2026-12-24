"""Check nested f-literal boundaries, field trees and absolute token spans."""
import json
import sys

from lark.exceptions import LarkError

from deterministic import DeterministicParser
from naming import source_trees, translate
from tree_utils import tokens
from validate import HERE, SyntaxRuleError, format_fields, parse_source

# Literal source, raw text/field parts, total parsed field count including
# nested f-literals. Literal parts are intentionally raw: no runtime executed.
CASES=[
    ("same_quotes",'f"Name: {user["name"]}"',
     [("literal","Name: "),("expression",'user["name"]'),("literal","")],1),
    ("calls_and_characters",'''f"{format("#", '}', '"')}"''',
     [("literal",""),("expression",'''format("#", '}', '"')'''),("literal","")],1),
    ("same_quote_nesting",'f"{f"{f"{value}"}"}"',
     [("literal",""),("expression",'f"{f"{value}"}"'),("literal","")],3),
    ("same_triple_quotes",'f"""{f"""{value}"""}"""',
     [("literal",""),("expression",'f"""{value}"""'),("literal","")],2),
    ("raw_and_bytes",r'f"{r"C:\Users\Alice"} {b"ABC\x00"}"',
     [("literal",""),("expression",r'r"C:\Users\Alice"'),("literal"," "),
      ("expression",r'b"ABC\x00"'),("literal","")],2),
    ("escaped_braces",r'f"{{value}} \u{1F600} {value}"',
     [("literal",r"{{value}} \u{1F600} "),("expression","value"),("literal","")],1),
    ("literal_braces_no_field",'f"{{key: value}}"',
     [("literal","{{key: value}}")],0),
    ("map_expression",'f"{ {"key": value} }"',
     [("literal",""),("expression",'{"key": value}'),("literal","")],1),
    ("multiline_outer",'f"""start\n    {f"{user["name"]}"}\nend"""',
     [("literal","start\n    "),("expression",'f"{user["name"]}"'),("literal","\nend")],2),
    ("multifield",'f"{user["name"]}: {f"{user["score"]}"}"',
     [("literal",""),("expression",'user["name"]'),("literal",": "),
      ("expression",'f"{user["score"]}"'),("literal","")],3),
    ("escaped_quote",r'f"literal \" {format("x")}"',
     [("literal",r'literal \" '),("expression",'format("x")'),("literal","")],1),
    ("unicode", 'f"Имя: {пользователь["имя"]}"',
     [("literal","Имя: "),("expression",'пользователь["имя"]'),("literal","")],1),
]


def absolute_offset(source,line,column):
    lines=source.splitlines(keepends=True)
    return sum(map(len,lines[:line-1]))+column-1


def nest(expression,depth):
    for _ in range(depth):
        expression='f"{'+expression+'}"'
    return expression


def run(reference):
    failures=[]
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    span_checks=0
    field_checks=0
    for ident,literal,expected_parts,expected_fields in CASES:
        source="val message = "+literal+"\nprint(message)"
        for engine,parser in engines:
            try:
                tree=parse_source(source,parser)
                root=next(t for t in tokens(tree) if t.type=="FORMAT_STRING")
                parts=[(kind,text) for kind,text,_ in format_fields(root)]
                views=list(source_trees(tree))
                field_checks+=1
                if str(root)!=literal or parts!=expected_parts or len(views)-1!=expected_fields:
                    failures.append(dict(id=ident,engine=engine,parts=parts,expected_parts=expected_parts,
                                         field_count=len(views)-1,expected_fields=expected_fields))
                for view,line,column in views:
                    for token in tokens(view):
                        start_line,start_col=translate(token,line,column)
                        offset=absolute_offset(source,start_line,start_col)
                        span_checks+=1
                        if source[offset:offset+len(str(token))]!=str(token):
                            failures.append(dict(id=ident,engine=engine,token=str(token),
                                                 line=start_line,column=start_col,reason="wrong absolute span"))
            except (LarkError,SyntaxRuleError,RecursionError) as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))

    depth=300
    old_limit=sys.getrecursionlimit()
    try:
        # Linear lexical mode stacks and iterative field validation must not
        # depend on a host recursion limit smaller than the f-string nesting.
        sys.setrecursionlimit(200)
        for engine,parser in engines:
            source="val value = 1\nval message = "+nest("value",depth)
            try:
                tree=parse_source(source,parser)
                views=list(source_trees(tree))
                references=tree.meta.binding_scope["known_references"]
                wanted=source.splitlines()[1].rindex("value")+1
                deepest=[r for r in references if r["name"]=="value"]
                if len(views)!=depth+1 or len(deepest)!=1 or (deepest[0]["line"],deepest[0]["column"])!=(2,wanted):
                    failures.append(dict(id="deep_valid",engine=engine,views=len(views),references=references))
            except (LarkError,SyntaxRuleError,RecursionError) as exc:
                failures.append(dict(id="deep_valid",engine=engine,reason=str(exc)))
            source="val message = "+nest("f(a = 1, a = 2)",depth)
            try:
                parse_source(source,parser)
                failures.append(dict(id="deep_error",engine=engine,reason="accepted duplicate name"))
            except SyntaxRuleError as exc:
                first=source.index("a = 1")+1
                second=source.index("a = 2")+1
                if ((exc.line,exc.column)!=(1,second)
                        or exc.related!=(("previous binding",1,first),)
                        or exc.message.count("invalid interpolation expression:")!=1):
                    failures.append(dict(id="deep_error",engine=engine,message=str(exc),related=exc.related))
            except (LarkError,RecursionError) as exc:
                failures.append(dict(id="deep_error",engine=engine,reason=str(exc)))
            source="val message = "+nest("([value)]",depth)
            try:
                parse_source(source,parser)
                failures.append(dict(id="deep_delimiter",engine=engine,reason="accepted mismatched delimiter"))
            except SyntaxRuleError as exc:
                opening=source.index("[value")+1
                closing=source.index(")]")+1
                if ((exc.line,exc.column)!=(1,closing)
                        or exc.related!=(("opening delimiter",1,opening),)
                        or "expected ]" not in exc.message):
                    failures.append(dict(id="deep_delimiter",engine=engine,message=str(exc),related=exc.related))
            except (LarkError,RecursionError) as exc:
                failures.append(dict(id="deep_delimiter",engine=engine,reason=str(exc)))
    finally:
        sys.setrecursionlimit(old_limit)
    report=dict(cases=len(CASES),field_checks=field_checks,absolute_token_span_checks=span_checks,
                depth=depth,host_recursion_limit=200,deep_checks=3*len(engines),failures=failures,
                limitations=["lexical parts and field trees only; no runtime formatting or performance guarantee"])
    (HERE/"format-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Format: {field_checks} field checks, {span_checks} absolute token spans, "
          f"{report['deep_checks']} depth-{depth} checks, {len(failures)} failures")
    for failure in failures[:12]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("format literal boundaries/coordinates")
