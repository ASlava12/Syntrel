"""Versioned identifier and Unicode warning checks, independent of host XID."""
from __future__ import annotations
import hashlib
import json
import unicodedata
from lark.exceptions import LarkError
from validate import HERE, parse_source, SyntaxRuleError
from deterministic import DeterministicParser
from naming import naming_audit, source_trees
from source_coordinates import ENCODINGS, SourceMap, diagnostic_points
from tree_utils import tokens
from unicode_profile import (
    DATA_PATH, UNICODE_VERSION, NORMALIZATION_VERSION, PROPS,
    SCRIPTS, SCRIPT_EXTENSIONS, identifier_problem, identifier_spelling_error, mixed_scripts, skeleton,
)


def identifier_boundary_audit(reference,failures):
    """Check the complete name candidate before later grammar/layout errors."""
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    malformed=[
        ("⟦😀name","XID_Start"),("name⟦😀","XID_Continue"),
        ("⟦\u0301name","XID_Start"),("⟦\u0378","XID_Start"),
        ("name⟦\u200d","default-ignorable"),("name⟦\ufe0f","default-ignorable"),
        ("⟦\u200dname","default-ignorable"),("val⟦\u200d","default-ignorable"),
        ("⟦cafe\u0301","not NFC"),("⟦\u212a","not NFC"),
        ("⟦"+chr(0x10D40),"XID_Start"),
        ("a⟦\u00a0","XID_Continue"),("foo⟦\u2014bar","XID_Continue"),
        ("⟦\u00b7name","XID_Start"),("⟦\u200cname","default-ignorable"),
    ]
    contexts=[
        ("declaration","val NAME = 1",False),
        ("late_delimiter","val value = NAME ]",False),
        ("open_call","val value = call(NAME\n",False),
        ("member","val value = source.NAME ]",False),
        ("field",'val value = f"{NAME}"',True),
        ("field_late_delimiter",'val value = f"{NAME ]}"',True),
        ("field_late_literal",'val value = f"{NAME f"bad }"}"',True),
        ("nested_field",'val value = f"{f"{NAME ]}"}"',True),
        ("triple_crlf",'val value = f"""first\r\n😀 {NAME ]}\r\nend"""',True),
    ]
    rejects=editor_checks=valid_checks=direct_checks=0
    digest=hashlib.sha256()
    for marked,fragment in malformed:
        for context,template,formatted in contexts:
            annotated=template.replace("NAME",marked)
            before,after=annotated.split("⟦")
            source=before+after
            byte=len(before.encode("utf-8"))
            mapping=SourceMap(source)
            normalized=before.replace("\r\n","\n")
            line=normalized.count("\n")+1
            tail=normalized.rsplit("\n",1)[-1]
            column=len(tail)+1
            for engine,parser in engines:
                rejects+=1
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    digest.update(json.dumps([engine,context,exc.line,exc.column,exc.message],
                                             ensure_ascii=True).encode())
                    if ((exc.line,exc.column)!=(line,column) or fragment not in exc.message
                            or not exc.message.startswith(("invalid interpolation expression: " if formatted else "")+
                                "identifier must be an NFC Unicode XID identifier:")
                            or exc.related or exc.continuation is not None or exc.grammar is not None):
                        failures.append(dict(id="identifier_boundary",engine=engine,context=context,
                                             source=source,actual=str(exc),expected=[line,column,fragment]))
                        continue
                    for encoding in ENCODINGS:
                        editor_checks+=1
                        point=diagnostic_points(mapping,exc,encoding)["primary"]
                        character={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                                   "utf-32":len(tail)}[encoding]
                        if (point["original_byte_offset"]!=byte
                                or point["editor"]!={"line":line-1,"character":character}):
                            failures.append(dict(id="identifier_editor",engine=engine,source=source,
                                                 encoding=encoding,actual=point))
                except LarkError as exc:
                    failures.append(dict(id="identifier_boundary",engine=engine,source=source,actual=str(exc)))
                else:
                    failures.append(dict(id="identifier_boundary",engine=engine,source=source,reason="accepted invalid name"))

    # Valid profile spellings stay exact; words are classified by the
    # ordinary grammar, and the discard token is not an ordinary name.
    legal_names=("snake_case","_local","café","размер","名前かな",chr(0x11380),"value"+chr(0x10D40))
    valid_sources=[]
    for name in legal_names:
        for template in ("val NAME = 1",'val text = f"{NAME}"','val text = f"{f"{NAME}"}"'):
            valid_sources.append((template.replace("NAME",name),name))
    valid_sources.extend([
        ('val _ = 1\nval value = f"{true} {false} {lazy(item)} {comptime(1)}"',"value"),
        ('val text = f"data name\u200d cafe\u0301 😀 {item1}"',"item1"),
        ('val text = f"{show("name\u200d cafe\u0301 😀")}"',"show"),
        ('val text = f"{r"name\u200d cafe\u0301 😀"}"',"text"),
        ('# name\u200d cafe\u0301 😀\nval name = 1',"name"),
        ('val text = "👩‍💻 cafe\u0301"',"text"),
    ])
    for engine,parser in engines:
        for source,name in valid_sources:
            valid_checks+=1
            try:
                tree=parse_source(source,parser)
                names=[str(token) for view,_,_ in source_trees(tree) for token in tokens(view) if token.type=="NAME"]
                if name not in names:
                    failures.append(dict(id="legal_name_token",engine=engine,source=source,expected=name,actual=names))
                digest.update(json.dumps([engine,source,names],ensure_ascii=True).encode())
            except (SyntaxRuleError,LarkError) as exc:
                failures.append(dict(id="legal_name_context",engine=engine,source=source,reason=str(exc)))
        for source in ("val if = 1","val value = _"):
            valid_checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if "NFC Unicode XID" in exc.message:
                    failures.append(dict(id="keyword_or_discard",engine=engine,source=source,reason=str(exc)))
                digest.update(json.dumps([engine,source,exc.message],ensure_ascii=True).encode())
            else:
                failures.append(dict(id="keyword_or_discard",engine=engine,source=source,reason="accepted reserved binding/use"))

    # Fast ASCII candidate path and general pinned profile must agree,
    # including direct non-candidate strings (not only regex matches).
    for codepoint in range(128):
        for name in (chr(codepoint),"a"+chr(codepoint)):
            direct_checks+=1
            baseline=identifier_problem(name)
            actual=identifier_spelling_error(name)
            wanted=None if baseline is None else (baseline[0],"identifier must be an NFC Unicode XID identifier: "+baseline[1])
            if actual!=wanted:
                failures.append(dict(id="ascii_profile_parity",name=name,actual=actual,expected=wanted))
    return dict(identifier_boundary_rejections=rejects,identifier_boundary_editor_checks=editor_checks,
                identifier_boundary_valid_checks=valid_checks,identifier_ascii_parity_checks=direct_checks,
                identifier_boundary_sha256=digest.hexdigest())


def run(parser):
    failures=[]
    outcomes=[]
    # Unicode 16 additions are not recognized by older CPython's isidentifier.
    new_letter=chr(0x11380)
    new_digit=chr(0x10D40)
    cases=[
        ("ascii", "val snake_case = 1", True, None),
        ("underscore", "val _local = 1", True, None),
        ("cyrillic", "val размер = 1", True, None),
        ("east_asian", "val 名前かな = 1", True, None),
        ("unicode16_start", f"val {new_letter} = 1", True, None),
        ("unicode16_continue", f"val value{new_digit} = 1", True, None),
        ("unicode16_field", f'val text = f"{{{new_letter}}}"', True, None),
        ("unicode16_digit_start", f"val {new_digit} = 1", False, "XID_Start"),
        ("unassigned", "val "+chr(0x0378)+" = 1", False, "XID_Start"),
        ("nfc_precomposed", "val café = 1", True, None),
        ("nfc_decomposed", "val cafe"+chr(0x0301)+" = 1", False, "not NFC"),
        ("nfc_compat_single", "val "+chr(0x212A)+" = 1", False, "not NFC"),
        ("default_ignorable", "val name"+chr(0xFE0F)+" = 1", False, "default-ignorable"),
        ("join_control_name", "val name"+chr(0x200D)+" = 1", False, "default-ignorable"),
        ("ignorable_in_literal", 'val text = "👩‍💻"', True, None),
        ("combining_start", "val "+chr(0x0301)+"name = 1", False, "XID_Start"),
        ("normalization_in_literal_preserved", 'val text = "cafe'+chr(0x0301)+'"', True, None),
    ]
    for ident,source,wanted,diagnostic in cases:
        try:
            parse_source(source,parser)
            actual=True
            message=None
        except (LarkError,SyntaxRuleError) as exc:
            actual=False
            message=str(exc)
        outcomes.append({"id":ident,"accepted":actual})
        if actual!=wanted or diagnostic and diagnostic not in (message or ""):
            failures.append(dict(id=ident,expected=wanted,actual=actual,message=message))

    # Script warnings are advisory, and ordinary East Asian writing systems
    # with multiple conventional scripts do not generate false positives here.
    warning_cases=[
        ("japanese", "val 名前かなカナ = 1", []),
        ("korean", "val 한글漢字 = 1", []),
        ("chinese", "val 資料 = 1", []),
        ("single_script", "val размер = 1", []),
        ("word_mix", "val имя_value = 1", ["mixed_scripts"]),
        ("same_name_repeated", "val размер = 1\nprint(размер)", []),
        ("similar_names", "val a = 1\nval "+chr(0x0430)+" = 2", ["confusable_names"]),
        ("field_occurrences", 'val a = 1\nval text = f"{'+chr(0x0430)+'}"', ["confusable_names"]),
        ("nested_field_occurrences", 'val a = 1\nval text = f"""{f"{'+chr(0x0430)+'}"}"""', ["confusable_names"]),
    ]
    for ident,source,wanted in warning_cases:
        tree=parse_source(source,parser)
        result=naming_audit([(ident,tree)])
        actual=[warning["kind"] for warning in result["unicode_warnings"]]
        outcomes.append(dict(id=ident,warnings=actual))
        if actual!=wanted:
            failures.append(dict(id=ident,expected=wanted,actual=actual))
        if ident in {"field_occurrences","nested_field_occurrences"} and actual==wanted:
            warning=result["unicode_warnings"][0]
            expected_column=source.splitlines()[1].index(chr(0x0430))+1
            if (warning["line"],warning["column"])!=(2,expected_column):
                failures.append(dict(id=ident,expected=[2,expected_column],actual=[warning["line"],warning["column"]]))

    source='val text = f"{(someName) => someName}"'
    lint=naming_audit([("interpolation_style",parse_source(source,parser))])
    expected_column=source.index("someName")+1
    if (len(lint["exceptions"])!=1 or lint["exceptions"][0]["line"]!=1
            or lint["exceptions"][0]["column"]!=expected_column):
        failures.append(dict(id="interpolation_style",findings=lint["exceptions"]))
    outcomes.append(dict(id="interpolation_style",warnings=len(lint["exceptions"])))

    # Independently exercise every interval endpoint/gap. These tables are
    # resource data; this checks structure and binary-search behavior, not
    # a re-derivation of Unicode properties from Python.
    table_checks=0
    for name,table in list(PROPS.items())+[("Scripts",SCRIPTS),("Script_Extensions",SCRIPT_EXTENSIONS)]:
        previous=-1
        for row in table.rows:
            lo,hi=row[:2]
            table_checks+=2
            if not (0<=lo<=hi<=0x10FFFF and lo>previous
                    and table.row(lo)==row and table.row(hi)==row):
                failures.append(dict(id="table_interval",property=name,row=row))
            if lo>previous+1:
                table_checks+=1
                if table.contains(lo-1):
                    failures.append(dict(id="table_gap",property=name,codepoint=lo-1))
            previous=hi
    # Compare the complete code-point repertoire to the independent CPython
    # implementation only when its UCD is the exact profile version.
    host_comparison=None
    if unicodedata.unidata_version==UNICODE_VERSION:
        mismatches=[]
        comparisons=0
        for cp in range(0x110000):
            ch=chr(cp)
            if PROPS["Default_Ignorable_Code_Point"].contains(cp):
                continue  # deliberate stricter language profile
            for prop,host in (("XID_Start",ch.isidentifier()),("XID_Continue",("a"+ch).isidentifier())):
                pinned=ch=="_" or PROPS[prop].contains(cp)
                comparisons+=1
                if pinned!=host:
                    mismatches.append((cp,prop,pinned,host))
        host_comparison=dict(comparisons=comparisons,mismatches=mismatches[:20],
                             mismatch_count=len(mismatches))
        if mismatches:
            failures.append(dict(id="exact_host_xid",**host_comparison))

    # Hash the same acceptance/warning outcomes on every host. Version of
    # normalization backend and optional host comparisons are reported apart.
    boundaries=identifier_boundary_audit(parser,failures)
    outcomes.append(dict(id="identifier_boundary_matrix",**boundaries))
    fingerprint=hashlib.sha256(json.dumps(outcomes,sort_keys=True,separators=(",",":")).encode()).hexdigest()
    report=dict(profile=UNICODE_VERSION,host_unicode=unicodedata.unidata_version,
                normalization_backend=NORMALIZATION_VERSION,
                table_sha256=hashlib.sha256(DATA_PATH.read_bytes()).hexdigest(),
                result_sha256=fingerprint,identifier_cases=len(cases),warning_cases=len(warning_cases)+1,
                interval_checks=table_checks,host_comparison=host_comparison,
                outcomes=outcomes,failures=failures,**boundaries)
    (HERE/"unicode-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Unicode {UNICODE_VERSION}: {len(cases)} identifier checks, {len(warning_cases)+1} warning checks, "
          f"{table_checks} interval checks, {len(failures)} failures; result {fingerprint[:16]}")
    print(f"Identifier boundaries: {boundaries['identifier_boundary_rejections']} rejections, "
          f"{boundaries['identifier_boundary_editor_checks']} editor positions, "
          f"{boundaries['identifier_boundary_valid_checks']} legal/grammar context checks, "
          f"{boundaries['identifier_ascii_parity_checks']} ASCII parity checks")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("pinned Unicode profile validation failed")
