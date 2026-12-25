"""Metamorphic source-layout tests and precise reference diagnostics.

Only whitespace/comment changes outside literal tokens are used. Tree equality
is a syntactic invariant here, not a claim about doc-comment attachment or
production formatter correctness.
"""
import json
import re
import tempfile
from pathlib import Path
from lark import Token
from tree_utils import tokens as tree_tokens, equal as trees_equal
from lark.exceptions import LarkError
from deterministic import DeterministicParser
from source_coordinates import ENCODINGS, SourceMap, diagnostic_points

from validate import DOC, HERE, ROOT, documentation_examples, LITERAL_TYPES, parse_source, normalize_source, SyntaxRuleError, coordinate, read_source


def with_interline_layout(source, tree, mode):
    source=normalize_source(source).rstrip("\n")+"\n"
    protected=set()
    for token in (t for t in tree_tokens(tree) if t.type in LITERAL_TYPES):
        # Never insert a line break or trailing spaces inside a multiline
        # string's token, including multiline raw/format strings.
        protected.update(range(token.line,token.end_line))
    out=[]
    for i,line in enumerate(source.splitlines(keepends=True),1):
        if i in protected:
            out.append(line)
            continue
        if mode=="trailing":
            out.append(line.rstrip("\n")+"   \n")
        else:
            out.append(line)
            # Blank/comment-only lines at arbitrary indentation are neutral.
            out.append("  # layout probe\n       \n" if mode=="comments" else "\n")
    return "".join(out)


def diagnostic_cases():
    return [
        ("indent_after_comments","if ready:\n  # note\n  pass","pass","new block requires"),
        ("dedent_after_comments","if ready:\n    work()\n# note\n  pass","pass","dedent does not match"),
        ("first_indent","\n# comment\n  val x = 1","val","first significant line"),
        ("mismatched_delimiter","val x = (1]","]","mismatched closing delimiter"),
        ("unclosed_delimiter","val x = (1","(","unclosed delimiter"),
        ("unmatched_delimiter",")",")","unmatched closing delimiter"),
        ("f_context",'function f():\n    defer:\n        print(f"{ load()? }")',"?","cannot propagate"),
        ("nested_f_context",'function f():\n    defer:\n        print(f"""{f"{load()?}"}""")',"?","cannot propagate"),
        ("multiline_f_lex",'val x = f"""first\n    {  1and true}"""',"and","numeric literal"),
        ("unclosed_field",'val x = f"before {value"',"{" ,"unclosed f-string field"),
        ("empty_field",'val x = f"before { }"',"{" ,"empty interpolation field"),
        ("closing_field",'val x = f"before }"',"}","single closing brace"),
        ("mismatched_field",'val x = f"{(value]}"',"]","mismatched delimiter in f-string"),
        ("invalid_escape",r'val x = "abc\q"',r"\q","unknown escape"),
        ("format_escape_after_braces",r'val x = f"{{text}} {value} abc\q"',r"\q","unknown escape"),
        ("format_escape_multiline",'val x = f"""first\n    {{text}} '+r'\q'+'"""',r"\q","unknown escape"),
        ("physical_control",'val x = "a'+chr(0)+'b"',chr(0),"physical source character"),
        ("physical_line_separator",'# comment'+chr(0x2028),chr(0x2028),"physical source character"),
        ("ungrouped_import_comma","from math import sin, # note\nprint(sin(0))",",","trailing comma requires parentheses around the from-import list"),
        ("grouped_duplicate_import","from math import (\n    sin,\n    cos as sin,\n)","sin,\n)","duplicate import binding: sin; previous binding at 2:5"),
        ("grouped_duplicate_parent","interface X extends (\n    Printable,\n    Printable,\n):\n    function f()","Printable,\n):","duplicate interface constraint or parent"),
    ]

def layout_precedence_audit(reference,failures):
    """A later balanced logical-line layout error must not hide a bad head."""
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    malformed=[
        ("comptime_expr","comptime(1)⟦:",":",0),
        ("comptime_binding","val x = comptime(1)⟦:",":",0),
        ("comptime_ignore","ignore comptime(1)⟦:",":",0),
        ("comptime_return","function f():\n    return comptime(1)⟦:",":",4),
        ("misplaced_if","val x = 1 ⟦if ready:","if",0),
        ("reserved_binder","val ⟦if = 1:","if",0),
        ("if_condition","if ⟦:",":",0),
        ("function_name","function ⟦():","(",0),
        ("for_binder","for ⟦in values:","in",0),
        ("with_binder","with val ⟦= acquire():","=",0),
        ("match_subject","match ⟦:",":",0),
        ("case_pattern","match input:\n    case ⟦:",":",4),
        ("struct_name","struct ⟦:",":",0),
        ("function_result_type","function f() -> ⟦:",":",0),
        ("type_annotation","val x: Int⟦:",":",0),
        ("ordinary_assignment","value = (a + b)⟦:",":",0),
        ("misplaced_function","val x = 1 ⟦function f():","function",0),
        ("lambda_rhs","val value = (x) => x⟦:",":",0),
        ("function_type_binding","val value: (Int) -> Int = x⟦:",":",0),
        ("complex_target_lambda","data.rows[choose(1)] += (x) => x⟦:",":",0),
        ("visibility_function","public function ⟦():","(",0),
        ("unicode_crlf",'function f():\r\n    val имя = comptime(show("😀"))⟦:',":",4),
    ]
    grammar_checks=layout_checks=editor_checks=0
    for ident,marked,received,indent in malformed:
        before,after=marked.split("⟦")
        prefix=before.replace("\r\n","\n")
        position=coordinate(prefix,len(prefix))
        byte=len(before.encode("utf-8"))
        last=prefix.rsplit("\n",1)[-1]
        for tail in ("","\n","\n# trailing note","\n"+" "*indent+"pass",
                     "\n"+" "*(indent+2)+"pass","\n"+" "*(indent+8)+"pass",
                     "\n"+" "*(indent+4)+"pass"):
            source=before+after+tail
            if ident=="unicode_crlf":
                source=source.replace("\r\n","\n").replace("\n","\r\n")
            mapping=SourceMap(source)
            for engine,parser in engines:
                grammar_checks+=1
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    info=exc.grammar or {}
                    if ((exc.line,exc.column)!=position or info.get("kind")!="unexpected_token"
                            or info.get("received")!=repr(received) or exc.related
                            or (exc.continuation or {}).get("kind")!="grammar_prefix"):
                        failures.append(dict(id=ident,engine=engine,source=source,reason="late layout hid earlier grammar token",
                                             actual=str(exc),expected=position,received=received))
                        continue
                    for encoding in ENCODINGS:
                        editor_checks+=1
                        point=diagnostic_points(mapping,exc,encoding)["primary"]
                        column={"utf-8":len(last.encode("utf-8")),"utf-16":len(last.encode("utf-16-le"))//2,
                                "utf-32":len(last)}[encoding]
                        if point["original_byte_offset"]!=byte or point["editor"]!={"line":position[0]-1,"character":column}:
                            failures.append(dict(id=ident,engine=engine,source=source,reason="early grammar editor position",actual=point))
                except LarkError as exc:
                    failures.append(dict(id=ident,engine=engine,source=source,reason=str(exc)))
                else:
                    failures.append(dict(id=ident,engine=engine,source=source,reason="accepted malformed header"))
    # A genuine suite head still reports the physical body position, not a
    # synthetic EOF or generic parser error. Include all statement families
    # and value-block slots, plus marked arrows/lvalues/annotations.
    suites=[
        ("if","if ready",0),("elif","if ready:\n    pass\nelif other",0),
        ("else","if ready:\n    pass\nelse",0),("while","while ready",0),
        ("for","for item in values",0),("with","with val item = acquire()",0),
        ("do","do",0),("typed_do","do -> (Int) -> Int",0),("unsafe","unsafe",0),
        ("defer","defer",0),("comptime","comptime",0),("match","match input",0),
        ("case","match input:\n    case _",4),("init","init",0),("deinit","deinit",0),
        ("function","function run(value: (Int) -> Int) -> Int",0),
        ("struct","struct Item",0),("enum","enum State",0),("interface","interface Check",0),
        ("impl","impl Check for Item",0),("extend","extend Item",0),
        ("decorated","@tag\npublic function run()",0),
        ("value_binding","val result = if ready",0),
        ("value_assignment","data.rows[choose(1)] += do -> Int",0),
        ("value_return","function run():\n    return with acquire()",4),
        ("value_ignore","ignore comptime",0),
        ("visible_binding","public val result = comptime",0),
    ]
    for ident,header,indent in suites:
        source_head=header+":"
        colon=coordinate(source_head,len(header))
        for tail,column,fragment,continuation in [
                ("",1,"expected an indented block","suite"),
                ("\n"+" "*indent+"pass",indent+1,"expected an indented block","suite"),
                ("\n"+" "*(indent+2)+"pass",indent+3,"new block requires exactly four",None),
                ("\n"+" "*(indent+8)+"pass",indent+9,"new block requires exactly four",None)]:
            source=source_head+tail
            for engine,parser in engines:
                layout_checks+=1
                try: parse_source(source,parser)
                except SyntaxRuleError as exc:
                    if ((exc.line,exc.column)!=(colon[0]+1,column) or fragment not in exc.message
                            or exc.related!=(("block opened here",*colon),)
                            or (exc.continuation or {}).get("kind")!=continuation or exc.grammar is not None):
                        failures.append(dict(id=ident,engine=engine,source=source,reason="valid suite layout diagnostic changed",actual=str(exc)))
                except LarkError as exc:
                    failures.append(dict(id=ident,engine=engine,source=source,reason=str(exc)))
                else:
                    failures.append(dict(id=ident,engine=engine,source=source,reason="accepted missing/invalid suite"))
    # Dedicated indentation and incomplete-delimiter diagnostics remain.
    other=[
        ("unexpected_indent","val x = 1\n    pass",(2,5),"unexpected indentation",(("previous logical line ends",1,9),)),
        ("dedent","if ready:\n    pass\n  pass",(3,3),"dedent does not match",()),
        ("pipe_continuation","val x = source\n    |> f",(2,5),"pipeline continuation requires parentheses",()),
        ("import_comma","from math import sin,",(1,21),"trailing comma requires parentheses",()),
        ("partial_lambda","val x = captures [item] (name]",(1,30),"mismatched closing delimiter",(("opening delimiter",1,25),)),
    ]
    for ident,source,point,fragment,related in other:
        for engine,parser in engines:
            layout_checks+=1
            try: parse_source(source,parser)
            except SyntaxRuleError as exc:
                if (exc.line,exc.column)!=point or fragment not in exc.message or exc.related!=related:
                    failures.append(dict(id=ident,engine=engine,source=source,reason="dedicated layout diagnostic changed",actual=str(exc)))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,source=source,reason=str(exc)))
            else:
                failures.append(dict(id=ident,engine=engine,source=source,reason="accepted invalid layout"))
    return dict(layout_grammar_precedence_checks=grammar_checks,layout_preserved_diagnostic_checks=layout_checks,
                layout_grammar_editor_checks=editor_checks)


def run(parser):
    corpus=[(f"doc:{i}",source) for i,source in
           enumerate(documentation_examples(),1)]
    corpus.extend((str(f.relative_to(ROOT)),read_source(f)) for f in sorted((ROOT/"examples").glob("*.lsyn")))
    fixtures=json.loads((HERE/"cases.json").read_text())
    corpus.extend(("positive:"+case["id"],case["source"]) for case in fixtures["valid"])
    failures=[]
    variants=0
    for name,source in corpus:
        source=normalize_source(source)
        reference=parse_source(source,parser)
        transforms={
            "crlf":source.replace("\n","\r\n"),
            "no_final_newline":source.rstrip("\n"),
            "leading_comment_blank":"  # header\n\n"+source,
            "trailing_comment":source.rstrip("\n")+"\n    # end",
            "interline_comments":with_interline_layout(source,reference,"comments"),
            "interline_blanks":with_interline_layout(source,reference,"blank"),
            "trailing_spaces":with_interline_layout(source,reference,"trailing"),
        }
        for mode,variant in transforms.items():
            variants+=1
            try:
                actual=parse_source(variant,parser)
                if not trees_equal(actual,reference):
                    failures.append(dict(id=name,mode=mode,reason="tree changed",source=source,variant=variant))
            except (LarkError,SyntaxRuleError) as exc:
                failures.append(dict(id=name,mode=mode,reason=str(exc),source=source,variant=variant))
    spacing_pairs=[
        ("with_tuple_header","with val (reader, writer) = acquire():\n    use(reader, writer)","with val (\n    reader,\n    writer,\n) = acquire():\n    use(reader, writer)"),
        ("arithmetic","val x = a + b * c","val x=a+b*c"),
        ("separate_signs","val x = a - -b","val x=a- -b"),
        ("numeric_word","val x = 1 in values","val x=1  in  values"),
        ("named_call","val x = f(a = 1, b = 2)","val x=f( a=1 ,b=2 )"),
        ("nested_call","val x = outer(inner(a), b)","val x=outer(\n    inner( a ),\n    b\n)"),
        ("specialization","val x = f::[Int](value)","val x=f ::[ Int ] ( value )"),
        ("subscript","val x = data[1:2:3]","val x=data[ 1 : 2 : 3 ]"),
        ("pipeline","val x = (source |> f? |> g)","val x=(\n    source\n    |> f?\n    |> g\n)"),
        ("value_block","val x = if flag:\n    1\nelse:\n    2","val x=if flag:  # note\n    1\n# gap\nelse:\n    2"),
        ("pattern","match x:\n    case A(val n) | B(val n):\n        print(n)","match x:\n    case A( val n )|B(val n):\n        print( n )"),
        ("function_type","val f: (borrow Buffer, inout State) -> Unit = source","val f:( borrow Buffer,inout State )->Unit=source"),
        ("metadata","@tag(name = \"x\")\nfunction f():\n    pass","@tag( name=\"x\" )\n# comment\nfunction f( ):\n    pass"),
        ("unicode","val размер = 1\nval 資料 = размер","val размер=1\nval 資料=размер"),
        ("f_string_boundary",'val x = f"{value}"','val x=f"{value}"'),
        ("import_group","from math import sin, cos as cosine, tan","from math import (\n    sin,\n    cos as cosine, # note\n    tan,\n)"),
        ("import_single_group","from math import sin","from math import (sin,)"),
        ("import_preserve_alias","from math import sin as s, sin as sine","from math import (sin as s, sin as sine,)"),
        ("parent_group","interface Named[T] extends Printable[T], Comparable[T]:\n    function name() -> Text","interface Named[T] extends (\n    Printable[T],\n    Comparable[T],\n):\n    function name() -> Text"),
        ("parent_single_group","interface Named extends Printable:\n    function name() -> Text","interface Named extends (Printable,):\n    function name() -> Text"),
    ]
    for name,original,variant in spacing_pairs:
        try:
            if not trees_equal(parse_source(original,parser),parse_source(variant,parser)):
                failures.append(dict(id=name,mode="spacing",reason="tree changed",source=original,variant=variant))
        except (LarkError,SyntaxRuleError) as exc:
            failures.append(dict(id=name,mode="spacing",reason=str(exc),source=original,variant=variant))

    # Assert specific source coordinates, rather than merely rejection.
    diagnostics=diagnostic_cases()
    for name,source,marker,description in diagnostics:
        wanted=coordinate(normalize_for_coordinates(source),normalize_for_coordinates(source).index(marker))
        try:
            parse_source(source,parser)
            failures.append(dict(id=name,mode="diagnostic",reason="accepted",source=source))
        except (LarkError,SyntaxRuleError) as exc:
            actual=(getattr(exc,"line",None),getattr(exc,"column",None))
            if wanted!=actual or description not in str(exc):
                failures.append(dict(id=name,mode="diagnostic",wanted=wanted,actual=actual,reason=str(exc),source=source))

    # Byte-level failure cannot be represented as a valid Python str.
    # Keep sample files in a temporary directory, never the worktree.
    encoding_cases=2
    with tempfile.TemporaryDirectory(prefix="lang-encoding-check-") as tmp:
        path=Path(tmp)/"sample.lsyn"
        for label,raw,wanted,accepted in [
            ("valid_utf8",'# Кириллица\nval имя = 1'.encode("utf-8"),None,True),
            ("invalid_utf8",b"# comment\r\nval x = "+bytes([255]),(2,9),False),
        ]:
            path.write_bytes(raw)
            try:
                parse_source(read_source(path),parser)
                if not accepted:
                    failures.append(dict(id=label,mode="encoding",reason="accepted invalid UTF-8"))
            except (LarkError,SyntaxRuleError) as exc:
                actual=(getattr(exc,"line",None),getattr(exc,"column",None))
                if accepted or actual!=wanted or "invalid UTF-8" not in str(exc):
                    failures.append(dict(id=label,mode="encoding",wanted=wanted,actual=actual,reason=str(exc)))

    precedence=layout_precedence_audit(parser,failures)
    report=dict(corpus=len(corpus),layout_variants=variants,spacing_pairs=len(spacing_pairs),
                diagnostic_cases=len(diagnostics),encoding_cases=encoding_cases,failures=failures,**precedence,
                limitations=["tree equality after syntactically neutral layout changes",
                             "not full formatter round-trip, doc-comment association, typing or execution"])
    (HERE/"layout-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Layout: {variants} corpus variants, {len(spacing_pairs)} spacing pairs, {len(diagnostics)} diagnostic locations, {encoding_cases} encoding cases, {len(failures)} failures")
    print(f"Layout/grammar precedence: {precedence['layout_grammar_precedence_checks']} early grammar checks, "
          f"{precedence['layout_preserved_diagnostic_checks']} preserved layout checks, "
          f"{precedence['layout_grammar_editor_checks']} editor positions")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("layout/diagnostic metamorphic tests failed")


def normalize_for_coordinates(source):
    return source.replace("\r\n","\n")
