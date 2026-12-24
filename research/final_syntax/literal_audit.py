"""Compare valid token spellings and check precise malformed-literal locations.

The grammar's valid regular expressions are an independent oracle for the
numeric/ordinary-quote scanner. Both parsers share the new scanner; comparing
them alone would not detect a common scanner regression.
"""
import json
import re

from lark.exceptions import LarkError

from deterministic import DeterministicParser
from literal_lexer import scan_number, scan_numeric_candidate, scan_ordinary_literal, scan_escape, LiteralScanError
from naming import source_trees
from source_coordinates import SourceMap, token_span
from tree_utils import tokens
from validate import HERE, GRAMMAR, SyntaxRuleError, parse_source, coordinate, parse_escapes, string_content, format_fields


def valid_numbers():
    numbers={"0","1","9","10","1234567890","1_000_000","9"*6000}
    for prefix,forms in [
        ("0x",("0","f","F","0123456789abcdef","AB_CD","0_0","f_F")),
        ("0o",("0","7","01234567","7_0","0_0")),
        ("0b",("0","1","101010","1_0_1","0_0")),
    ]:
        for p in (prefix,prefix.upper()):
            numbers.update(p+f for f in forms)
    for integer in ("0","1","12","1_234","9_9"):
        for fractional in ("","0","05","0_5","99_00"):
            base=integer+("."+fractional if fractional else "")
            numbers.add(base)
            for letter in ("e","E"):
                for sign in ("","+","-"):
                    for exponent in ("0","09","1","1_0_0"):
                        numbers.add(base+letter+sign+exponent)
    return sorted(numbers,key=lambda value:(len(value),value))


QUOTED=[
    ("TEXT_STRING",'""'),("TEXT_STRING",'"hello"'),("TEXT_STRING",r'"\u{1F600}\xFF"'),
    ("TEXT_STRING",r'"a\"b"'),("TEXT_STRING",'"""line 1\nline 2"""'),
    ("TEXT_STRING",'""""""'),("RAW_STRING",r'r"C:\Users\Alice"'),
    ("RAW_STRING",'r"""line 1\nline 2"""'),("RAW_STRING",'r""'),
    ("BYTE_STRING",r'b"ABC\x00\xFF"'),("BYTE_STRING",'b""'),
    ("CHAR","'я'"),("CHAR","'😀'"),("CHAR","'é'"),("CHAR",r"'\u{301}'"),
    ("CHAR",r"'\xFF'"),("CHAR",r"'\n'"),("CHAR",r"'\0'"),("CHAR",r"'\''"),
    ("CHAR",r"'\\'"),("CHAR","'#'"),
]

# Marker ⟦ denotes the exact bad scalar or the logical end-of-line;
# ⟪ denotes an optional associated opening quote.
BAD=[
    ("binary_digit","val x = 0b10⟦2","base-2 numeric literal"),
    ("octal_digit","val x = 0o7⟦8","base-8 numeric literal"),
    ("hex_missing_digit","val x = 0x⟦G","expected hexadecimal digit"),
    ("hex_suffix","val x = 0x1⟦G","base-16 numeric literal"),
    ("leading_zero","val x = 0⟦01","leading zero"),
    ("leading_zero_separator","val x = 0⟦_1","leading zero"),
    ("double_separator","val x = 1⟦__2","digit separator"),
    ("trailing_separator","val x = 1⟦_","digit separator"),
    ("base_separator","val x = 0b⟦_1","digit separator"),
    ("fraction_separator","val x = 1.2⟦_","digit separator"),
    ("exponent_missing_digit","val x = 1e+⟦","expected exponent decimal digit"),
    ("exponent_separator","val x = 1e⟦_2","digit separator"),
    ("exponent_bad_digit","val x = 1e-⟦x","expected exponent decimal digit"),
    ("word_after_integer","val x = 1⟦and true","following word require a separator"),
    ("word_after_float","val x = 1.0⟦as Float[64]","following word require a separator"),
    ("leading_fraction_point","val x = ⟦.5","digits on both sides"),
    ("trailing_fraction_point","val x = 1⟦.","digits on both sides"),
    ("extra_fraction_point","val x = 1.2⟦.3","extra decimal point"),
    ("non_decimal_fraction","val x = 0x1⟦.2","non-decimal numeric literal"),
    ("empty_char","val c = '⟦'","exactly one Unicode scalar, got 0"),
    ("multiple_char","val c = 'a⟦b'","exactly one Unicode scalar, got 2"),
    ("combining_char","val c = 'e⟦́'","exactly one Unicode scalar, got 2"),
    ("escaped_second_scalar",r"val c = 'a⟦\u{301}'","exactly one Unicode scalar, got 2"),
    ("bad_char_unicode",r"val c = '⟦\u{xyz}'","expected u{1–6 hex digits}"),
    ("bad_char_hex",r"val c = '⟦\x4'","expected two hex digits"),
    ("char_surrogate",r"val c = '⟦\u{D800}'","escape is not a Unicode scalar"),
    ("char_unknown_escape",r"val c = '⟦\q'","unknown escape"),
    ("non_ascii_byte",'val c = b"⟦я"',"non-ASCII byte literal"),
    ("unclosed_text",'val text = ⟪"unfinished⟦',"Text literal must close before a physical newline"),
    ("unclosed_raw",'val text = r⟪"unfinished⟦',"raw Text literal must close before a physical newline"),
    ("unclosed_char","val c = ⟪'a⟦","Char literal must close before a physical newline"),
    ("unclosed_byte",'val c = b⟪"a⟦',"Bytes literal must close before a physical newline"),
    ("unclosed_triple",'val text = ⟦"""unfinished',"unterminated Text literal"),
    ("triple_bytes",'val c = b""⟦"ABC"""',"Bytes literal does not support triple quotes"),
    ("nested_number",'val text = f"{f"{0b10⟦2}"}"',"base-2 numeric literal"),
    ("nested_exponent",'val text = f"{1e+⟦}"',"expected exponent decimal digit"),
    ("nested_char",'''val text = f"{f"{'a⟦b'}"}"''',"exactly one Unicode scalar, got 2"),
    ("unicode_crlf",'val текст = f"""начало\r\n    {0o7⟦8}\r\nконец"""',"base-8 numeric literal"),
]


def marked_source(marked):
    text=marked.replace("\r\n","\n")
    clean=[]
    positions={}
    for ch in text:
        if ch in {"⟦","⟪"}:
            positions[ch]=coordinate("".join(clean),len(clean))
        else:
            clean.append(ch)
    return marked.replace("⟦","").replace("⟪",""),positions


def pattern(kind):
    return re.compile(re.search(r"^"+kind+r"\.\d+: /(.+)/$",GRAMMAR.read_text(),re.M)[1])


def zero_escape_audit(engines,failures):
    # The short NUL escape must not visually masquerade as an octal
    # escape. Both participants are independently marked in every context.
    templates=[
        'val text = "prefix {} tail"',
        'val data = b"prefix {} tail"',
        "val letter = '{}'",
        'val text = """first\r\n😀 {} last\r\n"""',
        'val text = f"😀 {} {{literal}}"',
        'val text = f"{value} {} tail"',
        'val text = f"{f"inner {}"}"',
        'val text = f"{show("{}")}"',
        'val data = {"{}": 1}',
        'match input:\n    case "{}":\n        pass',
        'function run(value = "{}"):\n    pass',
        '@tag("{}")\nstruct Item:\n    pass',
    ]
    rejects=payload_checks=format_checks=0
    for engine,parser in engines:
        for digit in "0123456789":
            for suffix in ("","23","9"):
                for template in templates:
                    # Avoid Python format treating f-field/map braces as
                    # placeholders; only the explicit marker is replaced.
                    source,positions=marked_source(template.replace("{}",r"⟪\0⟦"+digit+suffix,1))
                    rejects+=1
                    try:
                        parse_source(source,parser)
                    except SyntaxRuleError as exc:
                        if ((exc.line,exc.column)!=positions["⟦"]
                                or "escape cannot be followed by an ASCII decimal digit" not in exc.message
                                or exc.related!=(("zero escape starts here",*positions["⟪"]),)):
                            failures.append(dict(engine=engine,source=source,reason="zero escape diagnostic",
                                                 actual=str(exc),expected=positions))
                    else:
                        failures.append(dict(engine=engine,source=source,reason="accepted ambiguous zero escape"))
        payloads=[]
        for digit in "0123456789":
            for prefix,kind in (("","TEXT_STRING"),("b","BYTE_STRING")):
                payloads.extend([
                    (kind,prefix+'"'+r"\x00"+digit+'"',"\0"+digit),
                    (kind,prefix+'"'+r"\\0"+digit+'"',"\\0"+digit),
                ])
            payloads.extend([
                ("TEXT_STRING",'"'+r"\u{0}"+digit+'"',"\0"+digit),
                ("RAW_STRING",'r"'+r"\0"+digit+'"',"\\0"+digit),
                ("TEXT_STRING",'"""'+r"\x00"+digit+'"""',"\0"+digit),
            ])
        payloads.extend([
            ("TEXT_STRING",r'"\0"',"\0"),
            ("CHAR",r"'\0'","\0"),
            ("CHAR",r"'\x00'","\0"),
            ("BYTE_STRING",r'b"\0A"',"\0A"),
            ("TEXT_STRING",r'"\0x"',"\0x"),
            ("TEXT_STRING",r'"\0_"',"\0_"),
            ("TEXT_STRING",r'"\0９"',"\0９"),
            ("TEXT_STRING",r'"\0٢"',"\0٢"),
            ("TEXT_STRING",r'"\0\n"',"\0\n"),
            ("TEXT_STRING",r'"\x00ABC"',"\0ABC"),
            ("BYTE_STRING",r'b"\x00ABC"',"\0ABC"),
        ])
        for kind,spelling,expected in payloads:
            payload_checks+=1
            source="val value = "+spelling
            try:
                tree=parse_source(source,parser)
                token=next(t for t in tokens(tree) if t.type==kind)
                content=string_content(token)
                actual=(content if kind=="RAW_STRING" else
                        parse_escapes(content,"bytes" if kind=="BYTE_STRING" else "text",token))
                if actual!=expected or str(token)!=spelling:
                    failures.append(dict(engine=engine,source=source,reason="changed literal payload or spelling",
                                         expected=expected,actual=actual))
            except (SyntaxRuleError,LarkError,StopIteration) as exc:
                failures.append(dict(engine=engine,source=source,reason="explicit zero spelling rejected",actual=str(exc)))
        for digit in "0123456789":
            for spelling,expected in [
                (r'f"\x00'+digit+r' {value}\0"',["\0"+digit+" ","\0"]),
                (r'f"\0{value}'+digit+'"',["\0",digit]),
                (r'f"{value}\x00'+digit+'"',["","\0"+digit]),
            ]:
                format_checks+=1
                try:
                    tree=parse_source("val value = "+spelling,parser)
                    token=next(t for t in tokens(tree) if t.type=="FORMAT_STRING")
                    actual=[parse_escapes(segment,"text",token,offset)
                            for kind,segment,offset in format_fields(token) if kind=="literal"]
                    if actual!=expected:
                        failures.append(dict(engine=engine,source=spelling,reason="format literal segments",expected=expected,actual=actual))
                except (SyntaxRuleError,LarkError,StopIteration) as exc:
                    failures.append(dict(engine=engine,source=spelling,reason="explicit zero f-segments rejected",actual=str(exc)))
    return dict(zero_escape_rejections=rejects,zero_escape_payload_checks=payload_checks,
                zero_escape_format_checks=format_checks)


def shared_escape_audit(engines,failures):
    # A malformed escape in an otherwise closed literal must not be
    # misreported as a later format brace / delimiter error.
    malformed=[
        (r"⟦\q","unknown escape q"),(r"⟦\a","unknown escape a"),
        (r"⟦\{","unknown escape {"),(r"⟦\}","unknown escape }"),
        (r"⟦\xG1","expected two hex digits after x escape"),
        (r"⟦\x1","expected two hex digits after x escape"),
        (r"⟦\u{}","expected u{1–6 hex digits}"),
        (r"⟦\u{not_hex}","expected u{1–6 hex digits}"),
        (r"⟦\u{1234567}","expected u{1–6 hex digits}"),
        (r"⟦\u{D800}","escape is not a Unicode scalar"),
        (r"⟦\u{110000}","escape is not a Unicode scalar"),
        (r"⟪\0⟦12","escape cannot be followed by an ASCII decimal digit"),
    ]
    templates=[
        ('val value = "before ESCAPE after"',False,False),
        ("val value = 'ESCAPE'",False,False),
        ('val value = """first\r\n😀 ESCAPE\r\nend"""',False,False),
        ('val value = b"before ESCAPE after"',True,False),
        ('val value = f"before ESCAPE }"',False,True),
        ('val value = f"{item} ESCAPE }"',False,True),
        ('val value = f"{f"ESCAPE }"}"',False,True),
        ('val value = f"{show("ESCAPE") ]}"',False,False),
        ('val value = f"{show(b"ESCAPE") ]}"',True,False),
    ]
    precedence_checks=newline_checks=direct_checks=payload_checks=0
    for engine,parser in engines:
        for marked,fragment in malformed:
            for template,bytes_only,formatted in templates:
                source,positions=marked_source(template.replace("ESCAPE",marked))
                want=("Unicode escapes are not byte literals" if bytes_only and r"\u" in marked else fragment)
                related=(("zero escape starts here",*positions["⟪"]),) if "⟪" in positions else ()
                precedence_checks+=1
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    if ((exc.line,exc.column)!=positions["⟦"] or want not in exc.message
                            or exc.related!=related
                            or formatted and ("unknown escape {" in want or "unknown escape }" in want)
                                and "use {{ or }}" not in exc.message):
                        failures.append(dict(engine=engine,source=source,reason="shared escape error precedence",actual=str(exc),
                                             expected=want,positions=positions))
                else:
                    failures.append(dict(engine=engine,source=source,reason="invalid escape accepted"))
        for prefix in ("",'f'):
            for newline in ("\n","\r\n"):
                marked='val value = '+prefix+'"""first⟦\\'+newline+'next"""'
                source,positions=marked_source(marked)
                newline_checks+=1
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    if ((exc.line,exc.column)!=positions["⟦"] or
                            "backslash before physical newline is not a line continuation" not in exc.message
                            or "\n" in exc.message or exc.related):
                        failures.append(dict(engine=engine,source=source,reason="multiline escape diagnostic",actual=str(exc)))
                else:
                    failures.append(dict(engine=engine,source=source,reason="backslash swallowed a physical newline"))
        for marked in (r'val value = b"⟦я \q"',r'val value = f"{show(b"⟦я \q") ]}"'):
            source,positions=marked_source(marked)
            precedence_checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=positions["⟦"] or "non-ASCII byte literal" not in exc.message
                        or exc.related):
                    failures.append(dict(engine=engine,source=source,reason="earlier byte content error masked",actual=str(exc)))
            else:
                failures.append(dict(engine=engine,source=source,reason="non-ASCII byte content accepted"))
        # Exact values from independent scalar expectations; scanner end
        # includes only the intended spelling, not following text/braces.
        values=[
            (r"\\","\\"),(r'\"','"'),(r"\'","'"),(r"\n","\n"),
            (r"\r","\r"),(r"\t","\t"),(r"\0","\0"),
            (r"\x00","\0"),(r"\x41","A"),(r"\xFF","ÿ"),
            (r"\u{0}","\0"),(r"\u{1F600}","😀"),(r"\u{10FFFF}",chr(0x10ffff)),
            (r"\u{7B}","{"),(r"\x7D","}"),
        ]
        for spelling,value in values:
            direct_checks+=1
            if scan_escape("prefix"+spelling+"!",6)!=(6+len(spelling),value):
                failures.append(dict(engine=engine,source=spelling,reason="escape end/value oracle"))
            for prefix in ("","f"):
                source='val value = '+prefix+'"'+spelling+'"'
                try:
                    tree=parse_source(source,parser)
                    token=next(t for t in tokens(tree) if t.type in {"TEXT_STRING","FORMAT_STRING"})
                    content=string_content(token)
                    actual=parse_escapes(content,"text",token)
                    payload_checks+=1
                    if actual!=value or (prefix and any(kind=="expression" for kind,_,_ in format_fields(token))):
                        failures.append(dict(engine=engine,source=source,reason="escaped field misclassification/value",actual=actual,expected=value))
                except (LarkError,SyntaxRuleError,StopIteration) as exc:
                    failures.append(dict(engine=engine,source=source,reason=str(exc)))
        for spelling,expected_parts in [
            (r'f"\x7B{value}\u{7D}"',[("literal",r"\x7B"),("expression","value"),("literal",r"\u{7D}")]),
            (r'f"\\{value}"',[("literal",r"\\"),("expression","value"),("literal","")]),
            (r'f"\u{7B}"',[("literal",r"\u{7B}")]),
        ]:
            tree=parse_source("val value = "+spelling,parser)
            token=next(t for t in tokens(tree) if t.type=="FORMAT_STRING")
            parts=[(kind,part) for kind,part,_ in format_fields(token)]
            payload_checks+=1
            if parts!=expected_parts:
                failures.append(dict(engine=engine,source=spelling,reason="escape vs field delimiter",actual=parts,expected=expected_parts))
        raw=r'r"\q \u{bogus} \{"'
        tree=parse_source("val value = "+raw,parser)
        token=next(t for t in tokens(tree) if t.type=="RAW_STRING")
        payload_checks+=1
        if string_content(token)!=r"\q \u{bogus} \{":
            failures.append(dict(engine=engine,source=raw,reason="raw escape spelling changed"))
        parse_source('val value = f"{show('+raw+')}"',parser)
        payload_checks+=1
    return dict(shared_escape_precedence_checks=precedence_checks,
                shared_escape_newline_checks=newline_checks,
                shared_escape_direct_checks=direct_checks,
                shared_escape_payload_checks=payload_checks)


def shared_numeric_audit(engines,failures):
    """Whole numeric tokens and early lexical errors in ordinary/f fields."""
    malformed=[
        ("0b10⟦2","base-2 numeric literal"),("0o7⟦8","base-8 numeric literal"),
        ("0x⟦G","expected hexadecimal digit"),("0x1⟦G","base-16 numeric literal"),
        ("0x⟦","expected hexadecimal digit"),("0⟦01","leading zero"),
        ("0⟦_1","leading zero"),("1⟦__2","digit separator"),("1⟦_","digit separator"),
        ("0b⟦_1","digit separator"),("1.2⟦_","digit separator"),
        ("1e+⟦","expected exponent decimal digit"),("1e⟦_2","digit separator"),
        ("1e-⟦x","expected exponent decimal digit"),("1⟦and true","following word require a separator"),
        ("1.0⟦as Float[64]","following word require a separator"),
        ("⟦.5","digits on both sides"),("1⟦.","digits on both sides"),
        ("1.2⟦.3","extra decimal point"),("0x1⟦.2","non-decimal numeric literal"),
        ("1⟦имя","following word require a separator"),
        ('1⟦f"bad }"',"following word require a separator"),
        ('1⟦r"bad }"',"following word require a separator"),
        ('1⟦b"bad }"',"following word require a separator"),
    ]
    contexts=[
        ("ordinary","val value = NUMBER",False),
        ("ordinary_later_delimiter","val value = NUMBER ]",False),
        ("field_closed",'val value = f"{NUMBER}"',True),
        ("field_later_delimiter",'val value = f"{NUMBER ]}"',True),
        ("field_later_text_brace",'val value = f"{NUMBER} }"',True),
        ("field_call_later_delimiter",'val value = f"{show(NUMBER ]}"',True),
        ("nested_field",'val value = f"{f"{NUMBER ]}"}"',True),
        ("triple_unicode_crlf",'val value = f"""first\r\n😀 {NUMBER ]}\r\nend"""',True),
    ]
    precedence_checks=token_checks=direct_checks=text_checks=0
    for engine,parser in engines:
        for marked,fragment in malformed:
            for context,template,formatted in contexts:
                source,positions=marked_source(template.replace("NUMBER",marked))
                precedence_checks+=1
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    if ((exc.line,exc.column)!=positions["⟦"] or fragment not in exc.message
                            or exc.message.startswith("invalid interpolation expression: ")!=formatted
                            or exc.related or exc.continuation is not None or exc.grammar is not None):
                        failures.append(dict(engine=engine,context=context,source=source,
                                             reason="shared numeric error precedence",actual=str(exc),
                                             expected=positions["⟦"],fragment=fragment))
                except LarkError as exc:
                    failures.append(dict(engine=engine,context=context,source=source,reason="raw parser error for number",actual=str(exc)))
                else:
                    failures.append(dict(engine=engine,context=context,source=source,reason="accepted malformed numeric candidate"))

    # Retain exact spellings, including an arbitrarily large integer, rather
    # than decode to the Python host's numeric types. Test actual nested AST
    # token spans independently of the format boundary scanner.
    selected=[
        ("0","INT"),("1","INT"),("123_456","INT"),("0xf","INT"),
        ("0xFF_00","INT"),("0O17","INT"),("0B1010","INT"),
        ("0.0","FLOAT"),("1_234.0_5e-2_0","FLOAT"),("9e+100","FLOAT"),
        ("9"*6000,"INT"),
    ]
    valid_contexts=[
        "val value = NUMBER",
        'val value = f"{NUMBER}"',
        'val value = f"{show(NUMBER)}"',
        'val value = f"{f"{NUMBER}"}"',
        'val value = f"""first\r\n😀 {NUMBER}\r\nend"""',
    ]
    for value,kind in selected:
        for engine,parser in engines:
            for template in valid_contexts:
                source=template.replace("NUMBER",value)
                expected_byte=len(template[:template.index("NUMBER")].encode("utf-8"))
                token_checks+=1
                try:
                    tree=parse_source(source,parser)
                    mapping=SourceMap(source)
                    found=[(token,line,column) for view,line,column in source_trees(tree)
                           for token in tokens(view) if token.type in {"INT","FLOAT"}]
                    if len(found)!=1:
                        failures.append(dict(engine=engine,value=value[:80],reason="numeric field token count",actual=len(found)))
                        continue
                    token,line,column=found[0]
                    begin,end=token_span(mapping,token,line,column)
                    if (token.type!=kind or str(token)!=value or begin.original_byte_offset!=expected_byte
                            or end.original_byte_offset!=expected_byte+len(value)):
                        failures.append(dict(engine=engine,value=value[:80],reason="numeric field token span",actual=token.type))
                except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                    failures.append(dict(engine=engine,value=value[:80],source=template,reason=str(exc)))
        for suffix in ("}"," ]"," + item"):
            direct_checks+=1
            wrapped="prefix "+value+suffix
            actual=scan_numeric_candidate(wrapped,7)
            if actual!=(7+len(value),kind):
                failures.append(dict(value=value[:80],reason="numeric candidate exclusive end",actual=actual))
    for candidate in ("item1","f2",'"1e+"',".member","-1",""):
        direct_checks+=1
        if scan_numeric_candidate("prefix "+candidate,7) is not None:
            failures.append(dict(candidate=candidate,reason="non-numeric candidate became number"))

    # Numeric-looking data in strings, identifiers, and literal f segments
    # must not acquire expression-level numeric tokenization.
    texts=[
        ('val value = f"1e+ 0b102 1f {item1}"',[]),
        ('val value = f"{show("1e+")} {r"0b102"} {b"1f"}"',[]),
        ('val value = f"{f2(r2, b3, item1)}"',[]),
        ('val value = f"{(1).as_text()} {1 in values} {1 as Int}"',["1","1","1"]),
        ('val value = f"{0xf + 1}"',["0xf","1"]),
        ('val value = f"{show(0xF, 0.5, 1e-2)}"',["0xF","0.5","1e-2"]),
    ]
    for engine,parser in engines:
        for source,wanted in texts:
            text_checks+=1
            try:
                tree=parse_source(source,parser)
                actual=[str(token) for view,_,_ in source_trees(tree) for token in tokens(view)
                        if token.type in {"INT","FLOAT"}]
                if actual!=wanted:
                    failures.append(dict(engine=engine,source=source,reason="wrong numeric context",actual=actual,expected=wanted))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,source=source,reason=str(exc)))
    return dict(shared_numeric_precedence_checks=precedence_checks,shared_numeric_token_checks=token_checks,
                shared_numeric_direct_checks=direct_checks,shared_numeric_text_checks=text_checks)


def map_key_audit(engines,failures):
    # Each group is an independently specified primitive literal value.
    # The offset identifies its literal token inside optional grouping.
    groups=[
        [('"A"',0),('r"A"',0),(r'"\x41"',0),(r'"\u{41}"',0),('"""A"""',0),('("A")',1)],
        [('"B"',0),(r'"\x42"',0)],
        [(r'"\n"',0),('"""\n"""',0),('r"""\n"""',0)],
        [(r'"\0"',0),(r'"\u{0}"',0)],
        [(r'"\x0012"',0),(r'"\u{0}12"',0)],
        [('b"A"',0),(r'b"\x41"',0)],
        [(r'b"\x0012"',0),(r'b"\x00\x31\x32"',0)],
        [("'A'",0),(r"'\x41'",0),(r"'\u{41}'",0)],
        [("1000",0),("1_000",0),("(1000)",1)],
        [("0x00_FF",0),("0Xff",0),("0xff",0)],
        [("0b00_1",0),("0B1",0)],
        [("0o00_7",0),("0O7",0)],
        [("true",0),("(true)",1)],
        [("false",0),("(false)",1)],
        [("()",0),("(())",1)],
    ]
    duplicate_checks=distinct_checks=deferred_checks=order_checks=0

    def point(source,offset):
        prefix=source[:offset]
        return prefix.count("\n")+1,len(prefix.rsplit("\n",1)[-1])+1

    def pair(left,right,duplicate,category):
        nonlocal duplicate_checks,distinct_checks,deferred_checks
        a,ao=left;b,bo=right
        prefix="val data = {"
        second=prefix+a+": 1, "
        source=second+b+": 2}"
        primary=point(source,len(second)+bo)
        related=(("first map key",*point(source,len(prefix)+ao)),)
        for engine,parser in engines:
            if duplicate: duplicate_checks+=1
            elif category=="deferred": deferred_checks+=1
            else: distinct_checks+=1
            try:
                parse_source(source,parser)
                if duplicate:
                    failures.append(dict(engine=engine,source=source[:160],reason="accepted equal literal keys",category=category))
            except SyntaxRuleError as exc:
                if (not duplicate or (exc.line,exc.column)!=primary or exc.related!=related
                        or "duplicate literal map key" not in exc.message):
                    failures.append(dict(engine=engine,source=source[:160],reason="literal key decision",
                                         actual=str(exc),related=exc.related,expected=related if duplicate else None))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source[:160],reason="raw parser error",actual=str(exc)))

    for group in groups:
        for left in group:
            for right in group:
                pair(left,right,True,"same primitive value")
    for i,group in enumerate(groups):
        for j,other in enumerate(groups):
            if i!=j:
                pair(group[0],other[0],False,"different primitive identity")
    # These need actual type/effect/equality resolution, not spelling tests.
    for a,b in [
        ("10","0xA"),("1.0","1.0"),("-1","-1"),("1 + 0","1"),
        ("load()","load()"),("value","value"),('f"{value}"','f"{value}"'),
        ("1 as Int","1 as Int"),('("a").size','("a").size'),
        ('"é"',r'"e\u{301}"'),("lazy(1)","lazy(1)"),
    ]:
        pair((a,0),(b,0),False,"deferred")
    # More decimal digits than the host's default string-to-int limit.
    huge="9"*6000
    pair((huge,0),(huge[:3000]+"_"+huge[3000:],0),True,"arbitrary precision spelling")

    from validate import children
    source="val data = {key_one(): value_one(), key_two(): value_two()}"
    for engine,parser in engines:
        tree=parse_source(source,parser)
        items=children(next(tree.find_data("map_literal")),"map_item")
        actual=[]
        for item in items:
            k,v=children(item)
            actual.append((source[k.meta.start_pos:k.meta.end_pos],source[v.meta.start_pos:v.meta.end_pos]))
        order_checks+=1
        if actual!=[("key_one()","value_one()"),("key_two()","value_two()")]:
            failures.append(dict(engine=engine,reason="map entry order",actual=actual))
        for sample in ['val data = {"a": {"a": 1}, "b": {"a": 1}}',
                       'val data = {"a": 1, "b": 1}',"val data = {}"]:
            distinct_checks+=1
            try:
                parse_source(sample,parser)
            except (SyntaxRuleError,LarkError) as exc:
                failures.append(dict(engine=engine,source=sample,reason="unrelated map keys/values rejected",actual=str(exc)))
    return dict(map_duplicate_checks=duplicate_checks,map_distinct_checks=distinct_checks,
                map_deferred_checks=deferred_checks,map_order_checks=order_checks)


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    numbers=valid_numbers()
    reference_patterns={k:pattern(k) for k in ("INT","FLOAT",*dict.fromkeys(k for k,_ in QUOTED))}
    failures=[]
    for value in numbers:
        wanted="FLOAT" if reference_patterns["FLOAT"].fullmatch(value) else "INT"
        try:
            actual=scan_number(value,0)
            if not reference_patterns[wanted].fullmatch(value) or actual!=(len(value),wanted):
                failures.append(dict(source=value[:80],actual=actual,expected=[len(value),wanted]))
        except LiteralScanError as exc:
            failures.append(dict(source=value[:80],reason=str(exc)))
    for kind,value in QUOTED:
        try:
            actual=scan_ordinary_literal(value,0)
            if not reference_patterns[kind].fullmatch(value) or actual!=(len(value),kind):
                failures.append(dict(source=value,actual=actual,expected=[len(value),kind]))
        except LiteralScanError as exc:
            failures.append(dict(source=value,reason=str(exc)))

    # A representative numeric subset, including extremely large decimal
    # input, plus all quoted forms, must retain the exact original token.
    selected=["0","123_456","0xFF_00","0O17","0B1010","0.0","1_234.0_5e-2_0","9e+100","9"*6000]
    positives=[("FLOAT" if reference_patterns["FLOAT"].fullmatch(v) else "INT",v) for v in selected]+QUOTED
    token_checks=decode_checks=0
    for kind,value in positives:
        source="val value = "+value+"\nprint(value)"
        for engine,parser in engines:
            token_checks+=1
            try:
                tree=parse_source(source,parser)
                literal=next(t for t in tokens(tree) if t.type==kind)
                if (str(literal)!=value or literal.start_pos!=12
                        or literal.end_pos!=12+len(value)):
                    failures.append(dict(engine=engine,kind=kind,source=value[:80],reason="literal token span"))
                # Check escaped Text/Char vs byte semantics without numeric
                # conversion of integer/float spellings.
                if value in {r"'\xFF'",r'b"ABC\x00\xFF"',r'"\u{1F600}\xFF"'}:
                    decode_checks+=1
                    actual=parse_escapes(string_content(literal),"bytes" if kind=="BYTE_STRING" else "text",literal)
                    expected={r"'\xFF'":"ÿ",r'b"ABC\x00\xFF"':"ABC\0ÿ",r'"\u{1F600}\xFF"':"😀ÿ"}[value]
                    if actual!=expected:
                        failures.append(dict(engine=engine,source=value,reason="escape payload differs"))
            except (SyntaxRuleError,LarkError,StopIteration) as exc:
                failures.append(dict(engine=engine,kind=kind,source=value[:80],reason=str(exc)))

    for ident,marked,fragment in BAD:
        source,positions=marked_source(marked)
        wanted=positions["⟦"]
        related=(("opening quote",*positions["⟪"]),) if "⟪" in positions else ()
        for engine,parser in engines:
            try:
                parse_source(source,parser)
                failures.append(dict(id=ident,engine=engine,reason="accepted malformed literal"))
            except SyntaxRuleError as exc:
                if (exc.line,exc.column)!=wanted or fragment not in str(exc) or exc.related!=related:
                    failures.append(dict(id=ident,engine=engine,actual=str(exc),
                                         actual_related=exc.related,expected=wanted,expected_related=related))
            except LarkError as exc:
                failures.append(dict(id=ident,engine=engine,reason="generic parser error",message=str(exc)))

    map_report=map_key_audit(engines,failures)
    zero_report=zero_escape_audit(engines,failures)
    shared_report=shared_escape_audit(engines,failures)
    numeric_report=shared_numeric_audit(engines,failures)
    report=dict(numeric_regex_checks=len(numbers),quoted_regex_checks=len(QUOTED),
                token_checks=token_checks,escape_value_checks=decode_checks,
                diagnostic_cases=len(BAD),diagnostic_checks=len(BAD)*len(engines),failures=failures,**map_report,**zero_report,**shared_report,**numeric_report,
                limitations=["valid token boundaries and lexical escapes; no typed range, numeric rounding or runtime evaluation",
                             "map key checks cover only conservative primitive literal identities; HIR resolves other key equality and uniqueness"])
    (HERE/"literal-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Literal: {len(numbers)} numeric regex checks, {len(QUOTED)} quoted checks, "
          f"{token_checks} token checks, {report['diagnostic_checks']} exact diagnostics, "
          f"{map_report['map_duplicate_checks']} duplicate map keys, {map_report['map_deferred_checks']} deferred keys, {len(failures)} failures")
    print(f"Zero escape: {zero_report['zero_escape_rejections']} rejections, "
          f"{zero_report['zero_escape_payload_checks']} payloads, {zero_report['zero_escape_format_checks']} f-segment checks")
    print(f"Shared escapes: {shared_report['shared_escape_precedence_checks']} prior errors, "
          f"{shared_report['shared_escape_newline_checks']} newline checks, "
          f"{shared_report['shared_escape_direct_checks']} direct and {shared_report['shared_escape_payload_checks']} payload checks")
    print(f"Shared numeric tokens: {numeric_report['shared_numeric_precedence_checks']} prior errors, "
          f"{numeric_report['shared_numeric_token_checks']} retained token spans, "
          f"{numeric_report['shared_numeric_direct_checks']} direct boundaries and "
          f"{numeric_report['shared_numeric_text_checks']} text/identifier context checks")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("literal boundary/diagnostic audit")
