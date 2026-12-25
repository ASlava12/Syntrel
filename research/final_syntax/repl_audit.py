"""Line-oriented REPL completeness, using both ordinary syntax engines."""
import json
from lark.exceptions import LarkError
from deterministic import DeterministicParser
from repl_status import PrefixParser, classify
from source_coordinates import render_diagnostic
from validate import (HERE, ROOT, SyntaxRuleError, documentation_examples,
                      normalize_source, parse_source, read_source)

CASES=[
    ("tuple_first_duplicate","val (item, (item, item)) = source","invalid"),
    ("layout_invalid_comptime_expr_colon","comptime(1):","invalid"),
    ("layout_invalid_comptime_binding_colon","val x = comptime(1):","invalid"),
    ("layout_invalid_if_after_expr","val x = 1 if ready:","invalid"),
    ("layout_invalid_suite_head","if :","invalid"),
    ("layout_missing_comptime_suite","comptime:","incomplete"),
    ("layout_missing_value_comptime_suite","val x = comptime:","incomplete"),
    ("contextual_result_origins","function run(result: Int):\n    ensures true\n    ensures true\n    pass","invalid"),
    ("identifier_invalid_open_parameter","function f(name\u200d,\n","invalid"),
    ("identifier_invalid_open_group","val x = (name😀\n","invalid"),
    ("identifier_non_nfc_open_group","val x = (cafe\u0301\n","invalid"),
    ("identifier_invalid_open_triple_field",'val text = f"""first\n{name\u200d}\n',"invalid"),
    ("identifier_valid_open_parameter","function f(имя,\n","incomplete"),
    ("identifier_valid_open_triple_field",'val text = f"""first\n{имя}\n',"incomplete"),
    ("identifier_looking_open_triple_text",'val text = f"""name\u200d cafe\u0301\n',"incomplete"),
    ("format_numeric_before_bad_delimiter",'val value = f"{1e+ ]}"',"invalid"),
    ("format_numeric_suffix_before_inner_quote",'val value = f"{1f"bad }"}"',"invalid"),
    ("format_open_triple_known_numeric_error",'val value = f"""first\n{1e+}\n',"invalid"),
    ("format_open_triple_valid_numeric_field",'val value = f"""first\n{0xFF}\n',"incomplete"),
    ("format_open_triple_numeric_text",'val value = f"""first\n1e+ 0b102\n',"incomplete"),
    ("pattern_group_conflict","match source:\n    case (A(val item) | B(val item), C(val item) | D(val item)):\n        pass","invalid"),
    ("physical_bom","\ufeffval x = 1","invalid"),
    ("physical_bidi_crlf",'val text = "😀"\r\n# имя \u202e',"invalid"),
    ("physical_nul_open_triple",'val text = """first\r\n😀\0',"invalid"),
    ("physical_explicit_escape",r'val text = "\u{202E}\u{FEFF}\x00"',"complete"),
    ("format_escape_before_brace",r'val value = f"\{item}"',"invalid"),
    ("format_escaped_scalar_braces",r'val value = f"\x7B{item}\u{7D}"',"complete"),
    ("format_open_triple_known_escape_error",'val value = f"""first\\q\n',"invalid"),
    ("text_open_triple_deferred_escape_error",'val value = """first\\q\n',"incomplete"),
    ("text_closed_triple_escape_error",'val value = """first\\q\nend"""',"invalid"),
    ("zero_escape_ambiguous",r'val value = "\012"',"invalid"),
    ("zero_escape_explicit",r'val value = "\x0012"',"complete"),
    ("zero_escape_raw",r'val value = r"\012"',"complete"),
    ("zero_escape_closed_triple",'val value = """first\n\\012\nend"""',"invalid"),
    ("zero_escape_unclosed_triple",'val value = """first\n\\012\n',"incomplete"),
    ("sealed_duplicate_before_group","val item = 1\nval item = 2\nval next = (\n","invalid"),
    ("sealed_return_before_attribute","return 1\n@tag\nfunction next(\n","invalid"),
    ("sealed_duplicate_before_triple",'val item = 1\nval item = 2\n"""unfinished\n',"invalid"),
    ("sealed_if_without_else","val item = if ready:\n    1\nval next = (\n","invalid"),
    ("extendable_if_else","val item = if ready:\n    1\nelse:\n    val next = (\n","incomplete"),
    ("extendable_attribute_chain","@tag\n@other\nfunction next(\n","incomplete"),
    ("default_previous_parameter","function run(first, second = first):\n    pass","complete"),
    ("default_forward_parameter","function run(first = second, second = 1):\n    pass","invalid"),
    ("default_self_parameter","function run(value = value):\n    pass","invalid"),
    ("default_forward_field","struct Item:\n    first: Int = second\n    second: Int = 1","invalid"),
    ("default_open_parameter_list","function run(first, second = first,\n","incomplete"),
    ("match_terminal_wildcard","match input:\n    case _:\n        pass","complete"),
    ("match_unreachable_arm","match input:\n    case _:\n        pass\n    case A:\n        pass","invalid"),
    ("match_guarded_wildcard","match input:\n    case _ if check():\n        pass\n    case A:\n        pass","complete"),
    ("match_unreachable_alternative","match input:\n    case _ | A:\n        pass","invalid"),
    ("match_final_alternative","match input:\n    case A | _:\n        pass","complete"),
    ("signed_conversion","val result = -128 as Int[8]","complete"),
    ("power_conversion","val result = base ** -exponent as Float[64]","complete"),
    ("conversion_before_power","val result = base as Float[64] ** exponent","invalid"),
    ("grouped_conversion_power","val result = (base as Float[64]) ** exponent","complete"),
    ("conversion_incomplete_type","val result = -128 as Int[\n","incomplete"),
    ("pipe_predicate_bad_input","val value = ready and flag |> check","invalid"),
    ("pipe_predicate_bad_output","val value = flag |> check and ready","invalid"),
    ("pipe_predicate_grouped_input","val value = (ready and flag) |> check","complete"),
    ("pipe_predicate_grouped_output","val value = ready and (flag |> check)","complete"),
    ("pipe_predicate_open_group","val value = ready and (flag |> check\n","incomplete"),
    ("import_distinct_tail","import a.geometry\nimport a.physics","complete"),
    ("import_tail_conflict","import a.geometry\nimport b.geometry","invalid"),
    ("import_name_decl_conflict","val calc = 1\nfrom math import sin as calc","invalid"),
    ("import_group_conflict","from a import item\nfrom b import (\n    item,\n)","invalid"),
    ("import_group_open","from a import item\nfrom b import (\n    other,\n","incomplete"),
    ("assert_condition", 'assert ready()?, "not ready"', "complete"),
    ("assert_message_propagation", "assert ready, load_message()?", "invalid"),
    ("assert_message_field_propagation", 'assert ready, f"{load_message()?}"', "invalid"),
    ("assert_message_local_lambda", "assert ready, explain(() => Ok(load()?))", "complete"),
    ("assert_message_open_group", "assert ready, (\n", "incomplete"),
    ("empty", "", "complete"),
    ("trivia", "# comment\n", "complete"),
    ("expression", "val x = 1", "complete"),
    ("suite", "function f():\n", "incomplete"),
    ("suite_no_lf", "function f():", "incomplete"),
    ("suite_comments", "function f():\n    # comment\n", "incomplete"),
    ("suite_done", "function f():\n    pass\n", "complete"),
    ("wrong_indent", "if ready:\nprint(x)\n", "invalid"),
    ("left_group", "val x = (\n", "incomplete"),
    ("nested_group", "val x = f([\n    1,\n", "incomplete"),
    ("unclosed_group_physical_eof","val x = (1","incomplete"),
    ("field_mismatched_group",'val x = f"{(value]}"',"invalid"),
    ("field_unclosed_quote_boundary",'val x = f"{value"',"invalid"),
    ("mismatched_group", "val x = ([)\n", "invalid"),
    ("operator", "val x = 1 +\n", "invalid"),
    ("group_operator", "val x = (1 +\n", "incomplete"),
    ("bad_number", "val x = 1e+\n", "invalid"),
    ("triple", 'val x = """one\n', "incomplete"),
    ("raw_triple", 'val x = r"""one\n', "incomplete"),
    ("single", 'val x = "one\n', "invalid"),
    ("format_triple", 'val x = f"""one\n', "incomplete"),
    ("format_field", 'val x = f"""one {value\n', "invalid"),
    ("format_closed_invalid_field", 'val x = f"one {value +}"\n', "invalid"),
    ("unexpected_character", "val x = $\n", "invalid"),
    ("attribute_no_lf", "@tag", "incomplete"),
    ("format_closed", 'val x = f"""one {value}\nend"""\n', "complete"),
    ("attribute", "@tag\n", "incomplete"),
    ("attribute_nested", "function f():\n    @tag\n", "incomplete"),
    ("attribute_group", "@tag(\n    1,\n", "incomplete"),
    ("attribute_done", "@tag\nfunction f():\n    pass\n", "complete"),
    ("ignore_block_suite","ignore do:\n","incomplete"),
    ("ignore_block_complete","ignore do:\n    load()\n","complete"),
    ("ignore_if_value","ignore if ready:\n    load()\n","incomplete"),
    ("ignore_if_complete","ignore if ready:\n    load()\nelse:\n    fallback()\n","complete"),
    ("ignore_if_not_tail","ignore if ready:\n    load()\nprint(1)\n","invalid"),
    ("ignore_loop_invalid","ignore while ready:\n    pass\n","invalid"),
    ("value_if", "val x = if ready:\n    1\n", "incomplete"),
    ("value_if_trivia", "val x = if ready:\n    1\n# next\n", "incomplete"),
    ("value_if_not_tail", "val x = if ready:\n    1\nprint(x)\n", "invalid"),
    ("value_else_suite", "val x = if ready:\n    1\nelse:\n", "incomplete"),
    ("value_else_done", "val x = if ready:\n    1\nelse:\n    2\n", "complete"),
    ("export_contract", '@export("C")\npublic function f() -> Unit:\n    requires true\n', "incomplete"),
    ("export_bodyless", '@export("C")\npublic function f() -> Unit\n', "invalid"),
    ("export_contract_not_tail", '@export("C")\npublic function f() -> Unit:\n    requires true\nprint(1)\n', "invalid"),
    ("export_contract_body", '@export("C")\npublic function f() -> Unit:\n    requires true\n    pass\n', "complete"),
    ("extern_contract_bodyless", '@extern("C")\nfunction f() -> Unit:\n    requires true\n', "complete"),
    ("function_contract", "function f():\n    requires true\n", "incomplete"),
    ("match", "match value:\n", "incomplete"),
    ("import_group", "from math import (\n", "incomplete"),
    ("prior_bad_group", "val = (\n", "invalid"),
    ("prior_bad_literal", 'val = """one\n', "invalid"),
    ("prior_bad_statement", "val = 1\nval x = (\n", "invalid"),
    ("return_top", "return 1\n", "invalid"),
    ("missing_colon", "function f()\n", "invalid"),
    ("crlf", "function f():\r\n    pass\r\n", "complete"),
    ("crlf_incomplete", "function f():\r\n", "incomplete"),
]


def sealed_prefix_audit(engines,failures):
    # The error in a closed prefix is independent of the unfinished next
    # unit. Use the ordinary compiler diagnostic of that exact prefix as
    # an oracle, rendered in the full physical source.
    bad_prefixes=[
        "val item = 1\nval item = 2\n",
        "val (item, (item, item)) = source\n",
        "return 1\n",
        "function bad():\n    val item = 1\n    val item = 2\n",
        "match input:\n    case _:\n        pass\n    case A:\n        pass\n",
        "function bad(first = later, later = 1):\n    pass\n",
        "import a.geometry\nimport b.geometry\n",
        'val data = {"key": 1, "key": 2}\n',
        "assert ready, load_message()?\n",
        "val result = ready and flag |> check\n",
        "function run(result: Int):\n    ensures true\n    ensures true\n    pass\n",
        "distinct type Positive[value] = Int where value > 0\n",
        "interface Reader:\n    function read[Self]() -> Int\n",
        "val result = if ready:\n    1\n",
        "@tag\nfunction bad():\n    requires true\n",
        '@entry\nfunction run():\n    pass\nprint("invalid")\n',
        'val text = "😀"\r\nval имя = 1\r\nval имя = 2\r\n',
    ]
    tails=[
        "val next = (\n",
        'val next = """unfinished\n',
        '"""standalone unfinished\n',
        "@tag\nfunction next(\n",
        "@tag\n@other\nfunction next(\n",
        "val next = if ready:\n    1\n",
        "@tag\nfunction next():\n    requires true\n",
        "if ready:\n",
        "from math import (\n",
    ]
    valid_prefixes=[
        "val item = 1\n",
        "function good():\n    pass\n",
        "match input:\n    case _:\n        pass\n",
        '@tag\nfunction good():\n    pass\n',
        'val text = """first\nreturn 1\n@tag\nelse:\n"""\n',
        "val nested = (\n    # comment\n    1 +\n    2\n)\n",
        'val text = "😀"\r\nval имя = 1\r\n',
    ]
    extendable=[
        "val result = if ready:\n    1\nelse:\n    val next = (\n",
        "val result = if ready:\n    1\nelif other:\n    val next = (\n",
        "val item = 1\nval result = if ready:\n    1\nelse:\n    val next = (\n",
        "@tag\n@other\nfunction next(\n",
        "function next():\n    requires true\n    val item = (\n",
        "val result = (\n    # comment\n    call(\n",
        'val result = """open\nval item = 1\nval item = 2\n',
        "val item = 1\nval item = (\n", # unfinished current unit, not yet sealed
    ]
    rejects=continuations=0
    for engine,parser,prefix in engines:
        for bad in bad_prefixes:
            try:
                parse_source(bad,parser)
            except SyntaxRuleError as exc:
                for tail in tails:
                    source=bad+tail
                    expected=render_diagnostic(source,exc)
                    actual=classify(source,parser,prefix)
                    rejects+=1
                    if actual["state"]!="invalid" or actual["diagnostic"]!=expected:
                        failures.append(dict(id="sealed_error",engine=engine,source=source,
                                             expected=expected,actual=actual))
            else:
                failures.append(dict(id="sealed_oracle",engine=engine,source=bad,reason="bad prefix accepted"))
        for source in [p+t for p in valid_prefixes for t in tails]+extendable:
            continuations+=1
            actual=classify(source,parser,prefix)
            if actual["state"]!="incomplete":
                failures.append(dict(id="extendable_unit",engine=engine,source=source,
                                     expected="incomplete",actual=actual))
    return rejects,continuations


def run(reference):
    engines=[("earley",reference,PrefixParser("earley")),
             ("deterministic",DeterministicParser(),PrefixParser("deterministic"))]
    failures=[]
    manual_counts={state:0 for state in ("complete","incomplete","invalid")}
    grammar_checks={"operator":"unexpected_token","format_closed_invalid_field":"unexpected_eof",
                    "unexpected_character":"unexpected_character","attribute":"unexpected_eof",
                    "attribute_no_lf":"unexpected_eof","attribute_nested":"unexpected_token"}
    grammar_status_checks=0
    delimiter_status_checks=0
    physical_status_checks=0
    pattern_group_status_checks=0
    numeric_status_checks=0
    identifier_status_checks=0
    contextual_status_checks=0
    layout_precedence_status_checks=0
    tuple_status_checks=0
    delimiter_fragments={"unclosed_group_physical_eof":"end of input at 1:11",
                         "field_mismatched_group":"opening delimiter at 1:12",
                         "field_unclosed_quote_boundary":"quote encountered here at 1:17"}
    physical_fragments={"physical_bom":("1:1: ","without BOM"),
                        "physical_bidi_crlf":("2:7: ","U+202E"),
                        "physical_nul_open_triple":("2:2: ","U+0000")}
    numeric_fragments={"format_numeric_before_bad_delimiter":("1:19: ","expected exponent decimal digit"),
                       "format_numeric_suffix_before_inner_quote":("1:17: ","following word require a separator"),
                       "format_open_triple_known_numeric_error":("2:5: ","expected exponent decimal digit")}
    identifier_fragments={"identifier_invalid_open_parameter":("1:16: ","default-ignorable",False),
                          "identifier_invalid_open_group":("1:14: ","XID_Continue",False),
                          "identifier_non_nfc_open_group":("1:10: ","not NFC",False),
                          "identifier_invalid_open_triple_field":("2:6: ","default-ignorable",True)}
    layout_grammar_fragments={"layout_invalid_comptime_expr_colon":("1:12: ",":"),
                              "layout_invalid_comptime_binding_colon":("1:20: ",":"),
                              "layout_invalid_if_after_expr":("1:11: ","if"),
                              "layout_invalid_suite_head":("1:4: ",":")}
    for ident,source,expected in CASES:
        manual_counts[expected]+=1
        for engine,parser,prefix in engines:
            status=classify(source,parser,prefix)
            if status["state"]!=expected:
                failures.append(dict(id=ident,engine=engine,expected=expected,actual=status))
            if ident in delimiter_fragments:
                delimiter_status_checks+=1
                if delimiter_fragments[ident] not in (status.get("diagnostic") or ""):
                    failures.append(dict(id=ident,engine=engine,reason="related delimiter REPL location",actual=status,
                                         expected=delimiter_fragments[ident]))
            if ident in physical_fragments:
                physical_status_checks+=1
                location,fragment=physical_fragments[ident]
                message=status.get("diagnostic") or ""
                if not message.startswith(location) or fragment not in message or status.get("grammar") is not None:
                    failures.append(dict(id=ident,engine=engine,reason="physical source REPL diagnostic",actual=status))
            if ident in numeric_fragments:
                numeric_status_checks+=1
                location,fragment=numeric_fragments[ident]
                message=status.get("diagnostic") or ""
                if (not message.startswith(location+"invalid interpolation expression: ")
                        or fragment not in message or status.get("grammar") is not None):
                    failures.append(dict(id=ident,engine=engine,reason="numeric field REPL diagnostic",actual=status))
            if ident in identifier_fragments:
                identifier_status_checks+=1
                location,fragment,formatted=identifier_fragments[ident]
                message=status.get("diagnostic") or ""
                prefix=("invalid interpolation expression: " if formatted else "")
                if (not message.startswith(location+prefix+"identifier must be an NFC Unicode XID identifier:")
                        or fragment not in message or status.get("grammar") is not None):
                    failures.append(dict(id=ident,engine=engine,reason="identifier REPL diagnostic",actual=status))
            if ident in layout_grammar_fragments:
                layout_precedence_status_checks+=1
                location,received=layout_grammar_fragments[ident]
                info=status.get("grammar",{})
                if (not (status.get("diagnostic") or "").startswith(location+"unexpected ")
                        or info.get("kind")!="unexpected_token" or info.get("received")!=repr(received)):
                    failures.append(dict(id=ident,engine=engine,reason="REPL grammar masked by layout",actual=status))
            if ident in {"layout_missing_comptime_suite","layout_missing_value_comptime_suite"}:
                layout_precedence_status_checks+=1
                if (status.get("reason")!="suite" or "expected an indented block" not in (status.get("diagnostic") or "")
                        or status.get("grammar") is not None):
                    failures.append(dict(id=ident,engine=engine,reason="REPL genuine suite continuation",actual=status))
            if ident=="pattern_group_conflict":
                pattern_group_status_checks+=1
                message=status.get("diagnostic") or ""
                if message!=("2:44: duplicate pattern binding: item; previous binding at 2:17; "
                             "alternate previous pattern binding at 2:31; alternate duplicate pattern binding at 2:58"):
                    failures.append(dict(id=ident,engine=engine,reason="REPL pattern group points",actual=status))
            if ident=="contextual_result_origins":
                contextual_status_checks+=1
                message=status.get("diagnostic") or ""
                if message!=("1:14: result is contextual in ensures; rename the conflicting header binding; "
                             "contextual result introduced here at 2:5; same contextual result in another ensures at 3:5"):
                    failures.append(dict(id=ident,engine=engine,reason="REPL contextual origins",actual=status))
            if ident=="tuple_first_duplicate":
                tuple_status_checks+=1
                if status.get("diagnostic")!="1:13: duplicate tuple binding: item; previous binding at 1:6":
                    failures.append(dict(id=ident,engine=engine,reason="REPL first duplicate in whole tuple",actual=status))
            if ident in grammar_checks:
                grammar_status_checks+=1
                if (status.get("grammar",{}).get("kind")!=grammar_checks[ident]
                        or ident=="attribute_no_lf" and not status["diagnostic"].startswith("1:5: ")):
                    failures.append(dict(id=ident,engine=engine,reason="structured REPL diagnostic",actual=status))
            try:
                parse_source(source,parser)
                accepted=True
            except (SyntaxRuleError,LarkError):
                accepted=False
            if accepted!=(expected=="complete"):
                failures.append(dict(id=ident,engine=engine,reason="ordinary file acceptance changed"))
    sealed_rejections,sealed_continuations=sealed_prefix_audit(engines,failures)
    sources=[(f"doc-{i}",src) for i,src in enumerate(documentation_examples(),1)]
    sources.extend((str(p.relative_to(ROOT)),read_source(p)) for p in sorted((ROOT/"examples").glob("*.lsyn")))
    sources.extend((row["id"],row["source"]) for row in json.loads((HERE/"cases.json").read_text())["valid"])
    prefixes={}
    for ident,source in sources:
        source=normalize_source(source)
        if not source.endswith("\n"):
            source+="\n"
        for i,ch in enumerate(source):
            if ch=="\n":
                partial=source[:i+1]
                previous=prefixes.get(partial)
                full=(i+1==len(source))
                if previous is None or full:
                    prefixes[partial]=(ident,full)
    counts={state:0 for state in ("complete","incomplete","invalid")}
    for source,(ident,full) in prefixes.items():
        statuses={engine:classify(source,parser,prefix) for engine,parser,prefix in engines}
        states={status["state"] for status in statuses.values()}
        for status in statuses.values():
            counts[status["state"]]+=1
        if len(states)!=1 or "invalid" in states or full and states!={"complete"}:
            failures.append(dict(id=ident,source=source,full=full,statuses=statuses))
    report=dict(manual_cases=len(CASES),manual_counts=manual_counts,grammar_status_checks=grammar_status_checks,delimiter_status_checks=delimiter_status_checks,
                physical_status_checks=physical_status_checks,
                pattern_group_status_checks=pattern_group_status_checks,
                numeric_status_checks=numeric_status_checks,
                identifier_status_checks=identifier_status_checks,
                contextual_status_checks=contextual_status_checks,
                layout_precedence_status_checks=layout_precedence_status_checks,
                tuple_status_checks=tuple_status_checks,
                sealed_prefix_rejections=sealed_rejections,sealed_prefix_continuations=sealed_continuations,
                corpus_sources=len(sources),unique_line_prefixes=len(prefixes),
                corpus_classifications=counts,failures=failures,
                limitations=["physical-line submissions, not arbitrary character prefixes",
                             "structural completeness, not HIR or type validation",
                             "no execution or persistent REPL state"])
    (HERE/"repl-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"REPL: {len(CASES)} explicit cases, {len(prefixes)} unique line prefixes of {len(sources)} sources, "
          f"{counts}, {len(failures)} failures")
    print(f"REPL sealed units: {sealed_rejections} preceding errors, {sealed_continuations} valid continuations")
    for failure in failures[:12]:
        print(json.dumps(failure,ensure_ascii=True)[:1600])
    if failures:
        raise AssertionError("REPL completeness")
