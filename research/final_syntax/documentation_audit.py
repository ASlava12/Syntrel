"""Doc-attachment cases independent of AST paths and formatter comparisons."""
import json

from deterministic import DeterministicParser
from documentation import equivalent as doc_equivalent, documentation_map
from format_identity import equivalent as syntax_equivalent, rewrite_boundaries, source_equivalent
from source_coordinates import ENCODINGS, SourceMap
from validate import HERE, SyntaxRuleError, parse_source
from lark.exceptions import LarkError


# Expected ordered (target kind or None, names, text lines), independently
# chosen from the source. No dependence on the extractor's structural paths.
CASES=[
    ("function","## Return the value.\nfunction f():\n    pass",
     [("function_definition",["f"],["Return the value."])]),
    ("decorated_interleaving","## A\n@tag\n## B\n@trace\n## C\npublic function f():\n    pass",
     [("function_definition",["f"],["A"]),("function_definition",["f"],["B"]),("function_definition",["f"],["C"])]),
    ("module","## Package.\n@tag\n## Module.\nmodule example.tools",
     [("module_statement",["example.tools"],["Package."]),("module_statement",["example.tools"],["Module."])]),
    ("field","struct Item:\n    ## Field.\n    @tag\n    ## Extra.\n    public var value: Int",
     [("field_decl",["value"],["Field."]),("field_decl",["value"],["Extra."])]),
    ("enum_variant","enum State:\n    ## Ready.\n    @tag\n    ## Variant.\n    Ready",
     [("enum_variant",["Ready"],["Ready."]),("enum_variant",["Ready"],["Variant."])]),
    ("parameter","function f(\n    ## The input.\n    @tag\n    ## Read only.\n    borrow input: Text,\n    ## The flag.\n    flag: Bool,\n):\n    pass",
     [("parameter",["input"],["The input."]),("parameter",["input"],["Read only."]),("parameter",["flag"],["The flag."])]),
    ("discard_parameter","function f(\n    ## Ignored by contract.\n    _: Int,\n):\n    pass",
     [("parameter",[],["Ignored by contract."])]),
    ("generic","function f[\n    ## Element.\n    T,\n    @tag\n    ## Length.\n    comptime N: Int,\n]():\n    pass",
     [("type_parameter",["T"],["Element."]),("constant_parameter",["N"],["Length."])]),
    ("generic_split_head_after_attr","function f[\n    @tag\n    ## Length.\n    comptime\n    N: Int,\n]():\n    pass",
     [("constant_parameter",["N"],["Length."])]),
    ("generic_split_name_continuation","function f[\n    comptime\n    ## Detached.\n    N: Int,\n]():\n    pass",
     [(None,[],["Detached."])]),
    ("generic_split_attrs_and_name","function f[\n    ## Attribute.\n    @tag\n    ## Length.\n    comptime\n    ## Detached.\n    N: Int,\n]():\n    pass",
     [("constant_parameter",["N"],["Attribute."]),("constant_parameter",["N"],["Length."]),(None,[],["Detached."])]),
    ("generic_split_inline_head","function f[comptime\n    ## Detached.\n    N: Int,\n]():\n    pass",
     [(None,[],["Detached."])]),
    ("generic_split_same_line_attr","function f[\n    ## Attribute.\n    @tag comptime\n    ## Detached.\n    N: Int,\n]():\n    pass",
     [("constant_parameter",["N"],["Attribute."]),(None,[],["Detached."])]),
    ("generic_multiline_attribute_head","function f[\n    @tag(\n        name = 1,\n    )\n    ## Length.\n    comptime\n    N: Int,\n]():\n    pass",
     [("constant_parameter",["N"],["Length."])]),
    ("parameter_split_mode_continuation","function f(\n    ## Input.\n    borrow\n    ## Detached.\n    n: Int,\n):\n    pass",
     [("parameter",["n"],["Input."]),(None,[],["Detached."])]),
    ("enum_payload","enum State:\n    Ready(\n        ## Payload.\n        value: Int,\n    )",
     [("variant_field",["value"],["Payload."])]),
    ("record_type_field","type Item = record(\n    ## Field.\n    value: Int,\n)",
     [("type_field",["value"],["Field."])]),
    ("ordinary_binding","## Example.\nval value = 1",
     [("binding",["value"],["Example."])]),
    ("tuple_binding","## Pair.\nval (left, right) = pair",
     [("binding",["left","right"],["Pair."])]),
    ("visible_binding","## Binding.\n@tag\n## Extra.\npublic val value = 1",
     [("binding",["value"],["Binding."]),("binding",["value"],["Extra."])]),
    ("visible_value_binding","## Binding.\npublic val value = do:\n    1",
     [("value_binding",["value"],["Binding."])]),
    ("local_binding","function f():\n    ## Local.\n    val value = 1",
     [("binding",["value"],["Local."])]),
    ("alias_and_distinct","## Alias.\ntype Size = Int\n## Distinct.\ndistinct type Count = Int",
     [("alias_definition",["Size"],["Alias."]),("distinct_definition",["Count"],["Distinct."])]),
    ("signature","interface Service:\n    ## Read.\n    @tag\n    ## Contract.\n    function read() -> Int",
     [("signature",["read"],["Read."]),("signature",["read"],["Contract."])]),
    ("method","extend Item:\n    ## Run.\n    @tag\n    ## Extra.\n    public function run():\n        pass",
     [("function_definition",["run"],["Run."]),("function_definition",["run"],["Extra."])]),
    ("impl","## Implementation.\nimpl Service for Item:\n    ## Run.\n    function run():\n        pass",
     [("impl_definition",[],["Implementation."]),("function_definition",["run"],["Run."])]),
    ("foreign","## Native.\n@extern(\"C\")\n## Contract.\nfunction c_abs(value: Int[32]) -> Int[32]",
     [("foreign_definition",["c_abs"],["Native."]),("foreign_definition",["c_abs"],["Contract."])]),
    ("entry","## Entry.\n@entry\n## Main.\nfunction start():\n    pass",
     [("function_definition",["start"],["Entry."]),("function_definition",["start"],["Main."])]),
    ("lifecycle","## Start.\n@tag\n## Init.\ninit:\n    pass\n## Stop.\ndeinit:\n    pass",
     [("init_block",[],["Start."]),("init_block",[],["Init."]),("deinit_block",[],["Stop."])]),
    ("blank_gap","## Detached.\n\nfunction f():\n    pass",[(None,[],["Detached."])]),
    ("ordinary_comment_gap","## Detached.\n# comment\nfunction f():\n    pass",[(None,[],["Detached."])]),
    ("wrong_indent","struct Item:\n    pass\n## Detached.\n    # ordinary",
     [(None,[],["Detached."])]),
    ("statement_not_target","## Description.\nprint(value)",[(None,[],["Description."])]),
    ("trailing_comment","val value = 1 ## Not a doc block.\n## Next.\nval next = 2",
     [("binding",["next"],["Next."])]),
    ("quoted_fake_docs",'val value = """first\n## Not documentation.\nend"""\n## Actual.\nval next = 2',
     [("binding",["next"],["Actual."])]),
    ("format_fake_docs",'val value = f"""first\n## Not documentation.\n{value}\nend"""\n## Actual.\nval next = 2',
     [("binding",["next"],["Actual."])]),
    ("markdown_payload","## Description\n##\n### Heading\n##     sample()\nfunction f():\n    pass",
     [("function_definition",["f"],["Description","","# Heading","    sample()"])]),
    ("eof_orphan","## Standalone",[(None,[],["Standalone"])]),
    ("crlf","## Документация\r\nfunction f():\r\n    pass",
     [("function_definition",["f"],["Документация"])]),
    ("same_line_params","## Function only.\nfunction f(a: Int, b: Int):\n    pass",
     [("function_definition",["f"],["Function only."])]),
    ("with_is_not_documented_declaration","## Detached.\nwith val item = acquire():\n    ## Local.\n    val value = item",
     [(None,[],["Detached."]),("binding",["value"],["Local."])]),
    ("raw_fake_docs",'val value = r"""first\n## Not documentation.\nend"""\n## Actual.\nval next = 2',
     [("binding",["next"],["Actual."])]),
    ("multiline_inline_attribute","function f(\n    @tag(\n        name = 1,\n    )\n    ## Argument.\n    value: Int,\n):\n    pass",
     [("parameter",["value"],["Argument."])]),
    ("different_indent_block","function f():\n    ## Local.\n    val value = 1\n  ## Detached.\n    print(value)",
     [("binding",["value"],["Local."]),(None,[],["Detached."])]),
]

PAIRS=[
    ("moved_to_different_entity","## Doc.\nfunction f():\n    pass\nfunction g():\n    pass",
     "function f():\n    pass\n## Doc.\nfunction g():\n    pass",False),
    ("same_name_overloads","## One.\nfunction f(x: Int):\n    pass\nfunction f(x: Text):\n    pass",
     "function f(x: Int):\n    pass\n## One.\nfunction f(x: Text):\n    pass",False),
    ("detached_by_blank","## Doc.\nfunction f():\n    pass",
     "## Doc.\n\nfunction f():\n    pass",False),
    ("detached_by_ordinary_comment","## Doc.\nfunction f():\n    pass",
     "## Doc.\n# comment\nfunction f():\n    pass",False),
    ("same_entity_attribute_site","## Doc.\n@tag\nfunction f():\n    pass",
     "@tag\n## Doc.\nfunction f():\n    pass",True),
    ("changed_payload","## Doc.\nfunction f():\n    pass",
     "## Different.\nfunction f():\n    pass",False),
    ("parameter_indent","function f(\n    ## Arg.\n    x: Int,\n):\n    pass",
     "function f(\n        ## Arg.\n        x: Int,\n):\n    pass",True),
    ("parameter_target","function f(\n    ## Arg.\n    x: Int,\n    y: Int,\n):\n    pass",
     "function f(\n    x: Int,\n    ## Arg.\n    y: Int,\n):\n    pass",False),
    ("field_formatting",'## Doc.\nval value = f"{a+b}"',
     '## Doc.\nval value = f"{a + b}"',True),
    ("orphan_preserved","## Detached.\n\nval value = 1",
     "## Detached.\n\n\nval value = 1",True),
    ("orphan_deleted","## Detached.\n\nval value = 1","val value = 1",False),
    ("generic_head_split_preserves_attachment",
     "function f[\n    @tag\n    ## Length.\n    comptime N: Int,\n]():\n    pass",
     "function f[\n    @tag\n    ## Length.\n    comptime\n    N: Int,\n]():\n    pass",True),
    ("generic_head_to_continuation_changes_attachment",
     "function f[\n    @tag\n    ## Length.\n    comptime N: Int,\n]():\n    pass",
     "function f[\n    @tag\n    comptime\n    ## Length.\n    N: Int,\n]():\n    pass",False),
    ("generic_continuation_remains_detached",
     "function f[\n    comptime\n    ## Detached.\n    N: Int,\n]():\n    pass",
     "function f[\n    comptime\n    ## Detached.\n        N: Int,\n]():\n    pass",True),
]


def summarize(blocks):
    return [(row["target"]["kind"] if row["target"] else None,
             row["target"]["names"] if row["target"] else [],row["text"]) for row in blocks]


def constant_generic_head_audit(engines,failures):
    """The keyword is the actual head, not the name on a continuation line."""
    owners=[
        ("function","function f[{}]():\n    pass"),
        ("struct","struct Buffer[{}]:\n    pass"),
        ("enum","enum State[{}]:\n    Ready"),
        ("alias","type Buffer[{}] = Int"),
        ("distinct","distinct type Buffer[{}] = Int where value > 0"),
        ("interface","interface Reader[{}]:\n    function read() -> Int"),
        ("impl","impl [{}] Reader for Buffer:\n    function read() -> Int:\n        return 0"),
        ("extend","extend [{}] Buffer:\n    function read() -> Int:\n        return 0"),
    ]
    forms=[
        ("plain_split","\n    ## Length.\n    ⟦comptime\n    ## Detached.\n    N: Int,\n",
         [("Length.","⟦"),("Detached.",None)]),
        ("attribute_split","\n    ## Attribute.\n    ⟪@tag\n    ## Length.\n    ⟦comptime\n    ## Detached.\n    N: Int,\n",
         [("Attribute.","⟪"),("Length.","⟦"),("Detached.",None)]),
        ("attribute_and_head_same_line","\n    ## Attribute.\n    ⟪@tag(\"😀\") ⟦comptime\n    ## Detached.\n    N: Int,\n",
         [("Attribute.","⟪"),("Detached.",None)]),
        ("multiline_attribute","\n    ⟪@tag(\n        name = \"😀\",\n    )\n    ## Length.\n    ⟦comptime\n    ## Detached.\n    N: Int,\n",
         [("Length.","⟦"),("Detached.",None)]),
    ]
    attachment_checks=marker_checks=editor_checks=0
    for owner,template in owners:
        for form,parameters,wanted in forms:
            marked=template.format(parameters)
            if form in {"attribute_split","multiline_attribute"}:
                marked=marked.replace("Length.","Размер 😀.").replace("Attribute.","Атрибут.").replace("\n","\r\n")
            physical=[]
            offsets={}
            byte=0
            for ch in marked:
                if ch in {"⟦","⟪"}:
                    offsets[ch]=byte
                else:
                    physical.append(ch)
                    byte+=len(ch.encode("utf-8"))
            source="".join(physical)
            raw=source.encode("utf-8")
            mapping=SourceMap(source)

            def expected(marker,encoding="utf-32"):
                prefix=raw[:offsets[marker]].decode("utf-8").replace("\r\n","\n")
                line=prefix.count("\n")
                tail=prefix.rsplit("\n",1)[-1]
                character={"utf-8":len(tail.encode("utf-8")),"utf-16":len(tail.encode("utf-16-le"))//2,
                           "utf-32":len(tail)}[encoding]
                return dict(line=line,character=character)

            locations={}
            for marker in offsets:
                point=expected(marker)
                locations[marker]=[point["line"]+1,point["character"]+1]
            for engine,parser in engines:
                marker_checks+=1
                try:
                    tree=parse_source(source,parser)
                    markers=list(tree.find_data("constant_parameter_marker"))
                    if (len(markers)!=1 or [markers[0].meta.line,markers[0].meta.column]!=locations["⟦"]
                            or mapping.normalized[markers[0].meta.start_pos:markers[0].meta.end_pos]!="comptime"):
                        failures.append(dict(owner=owner,form=form,engine=engine,reason="constant keyword marker"))
                        continue
                    position=mapping.parser_position(markers[0].meta.line,markers[0].meta.column)
                    for encoding in ENCODINGS:
                        editor_checks+=1
                        if position.original_byte_offset!=offsets["⟦"] or position.lsp(encoding)!=expected("⟦",encoding):
                            failures.append(dict(owner=owner,form=form,engine=engine,encoding=encoding,reason="keyword editor position"))
                    blocks=documentation_map(source,tree)
                    if len(blocks)!=len(wanted):
                        failures.append(dict(owner=owner,form=form,engine=engine,reason="constant doc block count",actual=blocks))
                        continue
                    for row,(payload,marker) in zip(blocks,wanted):
                        if form in {"attribute_split","multiline_attribute"}:
                            payload=payload.replace("Length.","Размер 😀.").replace("Attribute.","Атрибут.")
                        attachment_checks+=1
                        target=row["target"]
                        if (row["text"]!=[payload]
                                or row["target_site"]!=(locations[marker] if marker else None)
                                or (target is None)!=(marker is None)
                                or target is not None and (target["kind"]!="constant_parameter" or target["names"]!=["N"])):
                            failures.append(dict(owner=owner,form=form,engine=engine,reason="constant documentation head",actual=row,
                                                 expected_site=locations[marker] if marker else None))
                except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                    failures.append(dict(owner=owner,form=form,engine=engine,reason=str(exc)))
    return dict(constant_head_marker_checks=marker_checks,constant_head_attachment_checks=attachment_checks,
                constant_head_editor_checks=editor_checks)


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    attachment_checks=pair_checks=compose_checks=0
    for ident,source,expected in CASES:
        for engine,parser in engines:
            attachment_checks+=1
            try:
                tree=parse_source(source,parser)
                actual=summarize(documentation_map(source,tree))
                if actual!=expected:
                    failures.append(dict(id=ident,engine=engine,actual=actual,expected=expected))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))
    for ident,a,b,wanted in PAIRS:
        for engine,parser in engines:
            pair_checks+=1
            try:
                left,right=parse_source(a,parser),parse_source(b,parser)
                actual=doc_equivalent(a,left,b,right)
                if not syntax_equivalent(left,right) or actual!=wanted or source_equivalent(a,left,b,right)!=wanted:
                    failures.append(dict(id=ident,engine=engine,expected=wanted,actual=actual))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))

    # Formatting nested f-fields must preserve both syntactic structure and
    # documentation attachments on the surrounding declarations.
    source='## Value.\nval value = f"{  f"{  item  }"  }"\n## Function.\nfunction f():\n    pass'
    for engine,parser in engines:
        compose_checks+=1
        tree=parse_source(source,parser)
        normalized,_=rewrite_boundaries(source,tree)
        other=parse_source(normalized,parser)
        if not source_equivalent(source,tree,normalized,other):
            failures.append(dict(id="combined_formatting",engine=engine,reason="lost syntax or docs"))
    constant_heads=constant_generic_head_audit(engines,failures)
    report=dict(cases=len(CASES),attachment_checks=attachment_checks,pairs=len(PAIRS),pair_checks=pair_checks,
                combined_formatting_checks=compose_checks,failures=failures,**constant_heads,
                limitations=["source-level doc attachment only; no Markdown/HIR/API visibility or full trivia formatter"])
    (HERE/"documentation-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Documentation: {attachment_checks} attachment checks, {pair_checks} identity pairs, "
          f"{compose_checks} combined formatting checks, {len(failures)} failures")
    print(f"Constant generic head: {constant_heads['constant_head_marker_checks']} keyword markers, "
          f"{constant_heads['constant_head_attachment_checks']} exact doc attachments, "
          f"{constant_heads['constant_head_editor_checks']} editor positions")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("documentation attachment")
