"""Round-trip source offsets, original bytes, LSP encodings and diagnostics."""
import json
import tempfile
from pathlib import Path

from deterministic import DeterministicParser
from documentation import documentation_map
from naming import source_trees
from source_coordinates import ENCODINGS, SourceMap, diagnostic_points, token_span, render_diagnostic
from tree_utils import tokens
from validate import HERE, SyntaxRuleError, parse_source, read_source
from lark.exceptions import LarkError


RAW_CASES=[
    "",
    "abc",
    "Aé😀é\r\nж\tX\n",
    "a\r\n\r\nb\n😀",
    "漢字\n𝄞\r\n𐐀",
    "val text = f\"\"\"first 😀\r\n{value}\r\nend\"\"\"",
    "\n",
    "\r\n",
    "\ufeffval text = \"😀\"\r\n# имя \u202e",
    "A\0é\rB\n\u2028𐐀\u0085",
]

TOKEN_CASES=[
    'val имя = f"""начало 😀\r\n    {f"{user["имя"]}"}\r\nконец"""\r\nprint(имя)',
    'val value = f"{f"{(x) => x + 1}"}"\nprint(value)',
    '## Документация 😀\r\nfunction greet(\r\n    ## Вход.\r\n    имя: Text,\r\n):\r\n    print(f"Привет {имя}")',
    'val text = """first\r\nsecond 😀\nlast"""\nval letter = \'é\'',
    'val tuple = (1_000, 0xFF, "é", b"ABC")',
]

# Independently marked scalar positions (first and second participants).
DIAGNOSTICS=[
    ("format_numeric_before_delimiter_crlf",'val text = f"""first\r\n😀 {1e+⟦ ]}\r\nend"""',"expected exponent decimal digit",None),
    ("nested_format_numeric_suffix",'val text = f"😀 {f"{1⟦f"bad }"}"}"',"following word require a separator",None),
    ("format_numeric_nondecimal_point",'val text = f"😀 {0x1⟦.2 ]}"',"non-decimal numeric literal",None),
    ("format_unknown_escape_before_brace",r'val text = f"😀 ⟦\{name}"',"unknown escape {",None),
    ("nested_ordinary_escape_before_bad_delimiter",r'val text = f"😀 {show("⟦\q") ]}"',"unknown escape q",None),
    ("format_scalar_escape_before_brace",r'val text = f"😀 ⟦\u{D800} }"',"escape is not a Unicode scalar",None),
    ("triple_physical_escape_crlf",'val text = """first\r\n😀 ⟦\\\r\nend"""',"backslash before physical newline is not a line continuation",None),
    ("byte_nonascii_before_escape",r'val text = f"{show(b"⟦я \q") ]}"',"non-ASCII byte literal",None),
    ("zero_escape_triple_crlf",'val text = """first\r\n😀 ⟪\\0⟦12\r\nend"""',"escape cannot be followed by an ASCII decimal digit","zero escape starts here"),
    ("zero_escape_nested_unicode_field",r'val text = f"😀 {f"данные ⟪\0⟦9"}"',"escape cannot be followed by an ASCII decimal digit","zero escape starts here"),
    ("default_forward_unicode_crlf",'function run(\r\n    first = f"😀 {⟦имя}",\r\n    ⟪имя = "later",\r\n):\r\n    pass',"default expression references its own or a later parameter","unavailable parameter"),
    ("default_field_nested_interpolation",'struct Item:\r\n    first: Text = f"😀 {f"{⟦имя}"}"\r\n    ⟪имя: Text = "later"',"default expression references its own or a later field","unavailable field"),
    ("unreachable_case_unicode_crlf",'val text = "😀"\r\nmatch имя:\r\n    ⟪case (_):\r\n        pass\r\n    ⟦case Next:\r\n        pass',"unreachable case after an unguarded irrefutable case","irrefutable case"),
    ("unreachable_alternative_unicode_crlf",'match имя:\r\n    case Payload(value = ⟪(val данные) | ⟦Box(val данные)) if check(данные):\r\n        pass',"unreachable pattern alternative after an irrefutable alternative","irrefutable alternative"),
    ("conversion_power_unicode_crlf",'val text = "😀"\r\nval result = основание as Float[64] ⟦** exponent',"parenthesize the conversion",None),
    ("conversion_power_in_nested_field",'val text = f"😀 {f"{mask & ⟦base ** exponent as UInt[8]}"}"',"parenthesize mixed arithmetic",None),
    ("pipe_predicate_crlf",'val text = "😀"\r\nval result = (\r\n    ⟦готово and flag\r\n    |> ⟪audit\r\n)',"parenthesize logical or comparison expression at the pipeline boundary","first pipeline stage"),
    ("pipe_predicate_nested_field",'val text = f"😀 {f"{⟦готово or flag |> ⟪audit}"}"',"parenthesize logical or comparison expression at the pipeline boundary","first pipeline stage"),
    ("import_conflict_unicode_crlf",'val text = "😀"\r\nfrom a import x as ⟪имя\r\nfrom b import y as ⟦имя',"duplicate file import binding","previous import binding"),
    ("import_conflict_declaration_crlf",'val text = "😀"\r\nstruct ⟪Имя:\r\n    pass\r\nimport a as ⟦Имя',"import binding conflicts with file declaration","previous file declaration"),
    ("assert_message_unicode_crlf",'function run():\r\n    assert ready, f"😀 {load(имя)⟦?}"',"assert diagnostic message cannot propagate Result",None),
    ("assert_message_nested_field",'assert ready, f"😀 {f"{load(имя)⟦?}"}"',"assert diagnostic message cannot propagate Result",None),
    ("slice_step_crlf",'val text = "😀"\r\nval result = values⟪[start:\r\n    :\r\n    ⟦[1].length()]',"parenthesize a list-starting slice step","subscription opens here"),
    ("specialization_nested_field_crlf",'val text = f"""first\r\n😀 {f"{values⟪[choose⟦::[Int](имя)]}"}\r\nend"""',"parenthesize specialization in an index","subscription opens here"),
    ("map_duplicate_unicode_crlf",'val data = {\r\n    ⟪"😀": 1,\r\n    ⟦"😀": 2,\r\n}',"duplicate literal map key","first map key"),
    ("map_duplicate_nested_f_crlf",'val text = f"""first\r\n😀 {f"{ {⟪"имя": 1, ⟦"имя": 2} }"}\r\nend"""',"duplicate literal map key","first map key"),
    ("order_nested_crlf",'val text = f"""first\r\n😀 {f"{call(⟪имя = 1, ⟦2)}"}\r\nend"""',"positional argument after named argument","first named argument"),
    ("order_parameter_crlf",'function run(\r\n    @tag("😀") borrow ⟪первый: Int = 1,\r\n    take ⟦последний: Int,\r\n):\r\n    pass',"required parameter after default parameter","first default parameter"),
    ("order_contract_crlf",'function run():\r\n    ⟪ensures valid("😀")\r\n    ⟦requires true\r\n    pass',"contract order","preceding contract clause"),
    ("delimiter_mismatch_crlf",'val текст = "😀"\r\nval value = ⟪(1⟦]',"mismatched closing delimiter","opening delimiter"),
    ("delimiter_unclosed_virtual_eof",'val value = ⟦(1⟪',"unclosed delimiter","end of input"),
    ("delimiter_unclosed_physical_eof",'val value = ⟦(1\r\n⟪',"unclosed delimiter","end of input"),
    ("delimiter_unclosed_comment_eof",'val value = ⟦(\r\n    # comment 😀⟪',"unclosed delimiter","end of input"),
    ("field_nested_mismatch_crlf",'val text = f"""first\r\n😀 {f"{⟪(value⟦]}"}\r\nend"""',"mismatched delimiter in f-string field","opening delimiter"),
    ("field_specialization_crlf",'val text = f"""first\r\n😀 {convert⟪::[Int⟦)}\r\nend"""',"mismatched delimiter in f-string field","opening delimiter"),
    ("field_unclosed_quote",'val text = f"😀 ⟦{value⟪"',"unclosed f-string field","quote encountered here"),
    ("astral_nested",'val text = f"😀 {f"{f(⟪a = 1, ⟦a = 2)}"}"',
     "duplicate argument name", "previous binding"),
    ("astral_crlf",'val text = f"""first\r\n    😀 {f(⟪имя = 1, ⟦имя = 2)}\r\nend"""',
     "duplicate argument name", "previous binding"),
    ("combining_text",'val text = f"é {0b10⟦2}"',"base-2 numeric literal",None),
    ("unterminated_text",'val text = ⟪"😀⟦',"must close before a physical newline","opening quote"),
    ("numeric_after_unicode",'val текст = f"😀 {1e+⟦}"',"expected exponent decimal digit",None),
    ("layout_actual_eof","if ready⟪:\n⟦","expected an indented block","block opened here"),
    ("layout_virtual_eof","if ready⟪:⟦","expected an indented block","block opened here"),
]


def raw_reference(source):
    """Independent enumeration of representable original-byte boundaries."""
    offsets=[0]
    raw=source.encode("utf-8")
    i=0
    while i<len(raw):
        if raw[i:i+2]==b"\r\n":
            i+=2
        elif raw[i]<128:
            i+=1
        elif raw[i]<224:
            i+=2
        elif raw[i]<240:
            i+=3
        else:
            i+=4
        offsets.append(i)
    return offsets


def marked(source):
    # Keep original CRLF and UTF-8 bytes for the editor-side oracle, and
    # remove markers before passing the source to the parser.
    text=[]
    offsets={}
    for ch in source:
        if ch in {"⟦","⟪"}:
            offsets[ch]=len("".join(text).encode("utf-8"))
        else:
            text.append(ch)
    return "".join(text),offsets


def expected_point(source,byte,encoding):
    prefix=source.encode("utf-8")[:byte].decode("utf-8")
    normalized=prefix.replace("\r\n","\n")
    line=normalized.count("\n")
    tail=normalized.rsplit("\n",1)[-1]
    column={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
            "utf-32":len(tail)}[encoding]
    return {"line":line,"character":column}


def physical_source_audit(engines,failures):
    """Decoded-but-invalid physical source must have ordinary coordinates.

    The code-point inventory is written independently of normalize_source.
    Each template includes non-ASCII scalars; no lone CR is followed by LF.
    """
    forbidden=(*range(0x00,0x09),*range(0x0B,0x20),*range(0x7F,0xA0),
               0x061C,0x200E,0x200F,0x202A,0x202B,0x202C,0x202D,0x202E,
               0x2066,0x2067,0x2068,0x2069,0x2028,0x2029,0xFEFF)
    contexts=[
        ('# 😀\r\nval имя = 1\n# é 😀 ',' end'),
        ('val текст = "😀 ',' данные"'),
        ('val текст = f"""first\r\n😀 {show("x")} ',' end\r\n"""'),
    ]
    scenarios=[(before,chr(cp),after,f"disallowed physical source character U+{cp:04X}")
               for cp in forbidden for before,after in contexts]
    scenarios.append(("","\ufeff",'val text = "😀"\r\n',"without BOM"))
    # The first forbidden scalar wins even if another is present later,
    # including a later lone CR or Bidi control.
    scenarios.append(('val text = "😀"\r\n# имя ','\0','\rX\u202e',"U+0000"))
    scenarios.append(('val text = "😀"','\r','\r\nval next = 2',"U+000D"))
    source_checks=editor_checks=round_trips=0
    for before,ch,after,fragment in scenarios:
        source=before+ch+after
        byte=len(before.encode("utf-8"))
        raw=source.encode("utf-8")
        mapping=SourceMap(source)
        after_byte=byte+len(ch.encode("utf-8"))
        for engine,parser in engines:
            source_checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                expected=expected_point(source,byte,"utf-32")
                if (exc.line,exc.column)!=(expected["line"]+1,expected["character"]+1) or fragment not in exc.message:
                    failures.append(dict(engine=engine,source=source,reason="physical source primary",actual=str(exc)))
                if exc.related or exc.grammar is not None or exc.continuation is not None:
                    failures.append(dict(engine=engine,source=source,reason="invalid physical source acquired grammar/continuation context"))
                for encoding in ENCODINGS:
                    report=diagnostic_points(mapping,exc,encoding)
                    primary=report["primary"]
                    wanted=expected_point(source,byte,encoding)
                    editor_checks+=1
                    if (primary["editor"]!=wanted or primary["original_byte_offset"]!=byte
                            or primary["virtual_eof"] or report["related"]):
                        failures.append(dict(engine=engine,source=source,encoding=encoding,
                                             reason="physical source diagnostic mapping",expected=wanted,actual=primary))
                    for endpoint in (byte,after_byte):
                        round_trips+=1
                        pos=mapping.from_original_byte(endpoint)
                        expected_editor=expected_point(source,endpoint,encoding)
                        if (pos.lsp(encoding)!=expected_editor or
                                mapping.from_lsp(**expected_editor,encoding=encoding)!=pos or
                                mapping.from_normalized_offset(pos.normalized_offset)!=pos):
                            failures.append(dict(engine=engine,source=source,encoding=encoding,
                                                 reason="physical source point did not round trip",byte=endpoint))
                if (raw[byte:after_byte].decode("utf-8")!=ch or
                        not render_diagnostic(source,exc).startswith(f'{exc.line}:{exc.column}: ')):
                    failures.append(dict(engine=engine,source=source,reason="physical character or CLI location mismatch"))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source,reason="raw parser error for invalid physical source",actual=str(exc)))
            else:
                failures.append(dict(engine=engine,source=source,reason="accepted forbidden physical scalar"))

    # A malformed byte stream has no corresponding decoded UTF-8 snapshot.
    # Verify the original read failure without inserting replacement data.
    invalid_bytes=0
    with tempfile.TemporaryDirectory(prefix="lang-coordinate-check-") as tmp:
        path=Path(tmp)/"invalid.lang"
        for prefix,tail in [
                ("","ff"),("😀","c0af"),("имя\r\n# 😀 ","eda080"),
                ("Aé\n","f4908080"),("val text = \"","e282"),
                ("# note\r\n","80"),("Aé","e228a1"),("","f09f")]:
            invalid_bytes+=1
            data=prefix.encode("utf-8")+bytes.fromhex(tail)
            path.write_bytes(data)
            wanted=expected_point(prefix,len(prefix.encode("utf-8")),"utf-32")
            try:
                read_source(path)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=(wanted["line"]+1,wanted["character"]+1)
                        or f"at byte offset {len(prefix.encode('utf-8'))}" not in exc.message):
                    failures.append(dict(data=data.hex(),reason="invalid byte diagnostic",actual=str(exc)))
            else:
                failures.append(dict(data=data.hex(),reason="accepted malformed UTF-8"))

    host_surrogates=0
    for source in ('val text = "\ud800"','val text = "😀\udfff"'):
        for engine,parser in engines:
            host_surrogates+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if render_diagnostic(source,exc)!=str(exc):
                    failures.append(dict(engine=engine,source=source,reason="host surrogate diagnostic fallback"))
            else:
                failures.append(dict(engine=engine,source=source,reason="accepted host surrogate"))
            try:
                SourceMap(source)
            except UnicodeEncodeError:
                pass
            else:
                failures.append(dict(engine=engine,source=source,reason="invented bytes for surrogate"))
    return dict(physical_source_cases=len(scenarios),physical_source_rejections=source_checks,
                physical_source_editor_checks=editor_checks,physical_source_round_trips=round_trips,
                malformed_utf8_checks=invalid_bytes,host_surrogate_checks=host_surrogates)


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    position_checks=lsp_checks=byte_checks=invalid_checks=0
    for source in RAW_CASES:
        mapping=SourceMap(source)
        offsets=raw_reference(source)
        for scalar,byte in enumerate(offsets):
            position_checks+=1
            p=mapping.from_normalized_offset(scalar)
            if p.original_byte_offset!=byte or p.normalized_offset!=scalar:
                failures.append(dict(source=source,offset=scalar,actual=p.as_dict(),expected_byte=byte))
            byte_checks+=1
            if mapping.from_original_byte(byte)!=p:
                failures.append(dict(source=source,offset=byte,reason="byte round trip"))
            for encoding in ENCODINGS:
                lsp_checks+=1
                wanted=expected_point(source,byte,encoding)
                if p.lsp(encoding)!=wanted or mapping.from_lsp(wanted["line"],wanted["character"],encoding)!=p:
                    failures.append(dict(source=source,encoding=encoding,actual=p.lsp(encoding),expected=wanted))
        # Byte positions inside UTF-8 code units or CRLF are not boundaries.
        for byte in set(range(len(source.encode("utf-8"))+1))-set(offsets):
            invalid_checks+=1
            try:
                mapping.from_original_byte(byte)
                failures.append(dict(source=source,offset=byte,reason="accepted partial byte position"))
            except ValueError:
                pass
    mixed=SourceMap("Aé😀é\r\nж\tX\n")
    for line,character,encoding in [(0,2,"utf-8"),(0,5,"utf-8"),(0,3,"utf-16"),(0,100,"utf-16"),(3,0,"utf-32")]:
        invalid_checks+=1
        try:
            mixed.from_lsp(line,character,encoding)
            failures.append(dict(line=line,character=character,encoding=encoding,reason="accepted invalid LSP position"))
        except ValueError:
            pass
    if mixed.from_lsp(0,999,"utf-16",clamp_end=True)!=mixed.scalar_position(0,5):
        failures.append(dict(reason="explicit LSP end clamp"))
    invalid_checks+=1
    try:
        mixed.from_lsp(0,3,"utf-16",clamp_end=True)
        failures.append(dict(reason="end clamp split a scalar"))
    except ValueError:
        pass

    token_checks=0
    for source in TOKEN_CASES:
        mapping=SourceMap(source)
        original=source.encode("utf-8")
        for engine,parser in engines:
            tree=parse_source(source,parser)
            for view,line,column in source_trees(tree):
                for token in tokens(view):
                    token_checks+=1
                    a,b=token_span(mapping,token,line,column)
                    actual=original[a.original_byte_offset:b.original_byte_offset].decode("utf-8").replace("\r\n","\n")
                    if actual!=str(token) or any(mapping.from_lsp(**p.lsp(encoding),encoding=encoding)!=p
                                                   for p in (a,b) for encoding in ENCODINGS):
                        failures.append(dict(engine=engine,token=str(token),actual=actual,reason="span round trip"))

    diag_checks=related_checks=virtual_checks=0
    for ident,marked_source,fragment,label in DIAGNOSTICS:
        source,expected=marked(marked_source)
        mapping=SourceMap(source)
        for engine,parser in engines:
            try:
                parse_source(source,parser)
                failures.append(dict(id=ident,engine=engine,reason="accepted invalid source"))
            except SyntaxRuleError as exc:
                for encoding in ENCODINGS:
                    diag_checks+=1
                    report=diagnostic_points(mapping,exc,encoding)
                    primary=report["primary"]
                    wanted=expected_point(source,expected["⟦"],encoding)
                    if (fragment not in report["message"] or primary["editor"]!=wanted
                            or primary["original_byte_offset"]!=expected["⟦"]):
                        failures.append(dict(id=ident,engine=engine,encoding=encoding,actual=report,expected=wanted))
                    if ident.startswith("layout_"):
                        virtual_checks+=1
                        if primary["virtual_eof"]!=(ident=="layout_virtual_eof"):
                            failures.append(dict(id=ident,engine=engine,reason="virtual EOF flag"))
                    if label is not None:
                        related_checks+=1
                        related=report["related"]
                        wanted_related=expected_point(source,expected["⟪"],encoding)
                        if (len(related)!=1 or related[0]["label"]!=label or related[0]["editor"]!=wanted_related
                                or related[0]["original_byte_offset"]!=expected["⟪"]):
                            failures.append(dict(id=ident,engine=engine,encoding=encoding,related=related,expected=wanted_related))
                        if ident.startswith("delimiter_unclosed_"):
                            virtual_checks+=1
                            if len(related)!=1 or related[0]["virtual_eof"]!=(ident!="delimiter_unclosed_physical_eof"):
                                failures.append(dict(id=ident,engine=engine,encoding=encoding,reason="related virtual EOF flag"))
                            eof=mapping.from_original_byte(expected["⟪"])
                            if f"end of input at {eof.line+1}:{eof.scalar+1}" not in render_diagnostic(source,exc):
                                failures.append(dict(id=ident,engine=engine,reason="physical related EOF rendering"))
                    elif report["related"]:
                        failures.append(dict(id=ident,engine=engine,reason="unexpected related points"))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))

    metadata_checks=0
    source='## Документация 😀\r\nfunction run() -> Result[Text, Error]:\r\n    val имя = "x"\r\n    match value:\r\n        case =имя:\r\n            pass\r\n    val обработчик = (значение) => значение\r\n    val callback = captures [borrow обработчик] (x) => x |> обработчик\r\n    return Ok(f"😀 {имя |> обработчик} {load()?}")\r\n## Метаданные 😀\r\n@tag((метка) => f"😀 {метка}")\r\nfunction tagged():\r\n    pass'
    mapping=SourceMap(source)
    raw=source.encode("utf-8")
    for engine,parser in engines:
        tree=parse_source(source,parser)
        docs=documentation_map(source,tree)
        if len(docs)!=2:
            failures.append(dict(engine=engine,reason="metadata documentation block count",actual=len(docs)))
        for row,target_marker in zip(docs,("function","@tag")):
            for line,col,marker in [
                (row["start_line"],row["column"],"##"),
                (*row["target_site"],target_marker),
            ]:
                metadata_checks+=1
                pos=mapping.parser_position(line,col)
                if not raw[pos.original_byte_offset:].startswith(marker.encode("utf-8")):
                    failures.append(dict(engine=engine,reason="doc point mismatch",marker=marker))
        for ref in tree.meta.binding_scope["known_references"]:
            for line,col in [(ref["line"],ref["column"]),(ref["target_line"],ref["target_column"])]:
                metadata_checks+=1
                pos=mapping.parser_position(line,col)
                if not raw[pos.original_byte_offset:].startswith(ref["name"].encode("utf-8")):
                    failures.append(dict(engine=engine,reason="lexical point mismatch",reference=ref))
        for target in tree.meta.control_targets:
            metadata_checks+=1
            pos=mapping.parser_position(target["line"],target["column"])
            marker="?" if target["operation"]=="propagate_error" else "return"
            if not raw[pos.original_byte_offset:].startswith(marker.encode("utf-8")):
                failures.append(dict(engine=engine,reason="control point mismatch",target=target))
            metadata_checks+=1
            destination=mapping.parser_position(target["target_line"],target["target_column"])
            if not raw[destination.original_byte_offset:].startswith(b"function"):
                failures.append(dict(engine=engine,reason="control target point mismatch",target=target))

    physical=physical_source_audit(engines,failures)
    report=dict(raw_cases=len(RAW_CASES),position_checks=position_checks,lsp_round_trips=lsp_checks,
                metadata_point_checks=metadata_checks,
                byte_round_trips=byte_checks,invalid_positions=invalid_checks,
                token_span_checks=token_checks,diagnostic_points=diag_checks,related_points=related_checks,
                virtual_eof_checks=virtual_checks,failures=failures,**physical,
                limitations=["decoded UTF-8 source snapshots and precise parser points, not full LSP or terminal display widths",
                             "invalid Unicode source scalars retain positions; malformed UTF-8 and host surrogates have no decoded byte map"])
    (HERE/"coordinate-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Coordinates: {position_checks} positions, {lsp_checks} LSP round trips, {token_checks} token spans, "
          f"{diag_checks} primary / {related_checks} related points, {len(failures)} failures")
    print(f"Physical source: {physical['physical_source_rejections']} rejections, "
          f"{physical['physical_source_editor_checks']} editor points, "
          f"{physical['physical_source_round_trips']} boundary round trips, "
          f"{physical['malformed_utf8_checks']} malformed UTF-8 and {physical['host_surrogate_checks']} host surrogate checks")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("source-coordinate conversion")
