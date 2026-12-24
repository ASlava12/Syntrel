"""Cross-context type/generic grammar audit.

A type must have the same syntactic tree when used in a signature, field,
alias, generic argument, explicit specialization or conversion. This is not
a type checker; structurally legal examples may need HIR rejection.
"""
import json
import gc
import time
import tracemalloc
from lark import Tree
from lark.exceptions import LarkError
from validate import HERE, children, parse_source, SyntaxRuleError, coordinate, normalize_source, check_unique_type_refs, check_declaration_shape
from deterministic import DeterministicParser
from tree_utils import equal as trees_equal, identity_equal, identity_fingerprint, first_identity_duplicate
from format_identity import parts, rewrite_boundaries, source_equivalent

TYPES=[
    ("primitive","Int"),
    ("fixed_bits","UInt[24]"),
    ("qualified","geometry.Point"),
    ("nested_generic","Map[Text, List[Option[UInt[8]]]]"),
    ("constant_arg","Array[Int, comptime(N + 1)]"),
    ("literal_constant","Array[Int, 16]"),
    ("negative_constant","Array[Int, comptime(-1)]"),
    ("singleton_tuple","(Int,)"),
    ("tuple","(Text, Int, List[Int])"),
    ("grouped","(List[Int])"),
    ("record","record(name: Text, values: List[Int])"),
    ("record_attr","record(@wire_name(\"display_name\") name: Text)"),
    ("dyn_interface","dyn Iterator[Int]"),
    ("callable_zero","() -> Unit effects []"),
    ("callable_modes","(borrow Buffer, inout State) -> Unit effects [io]"),
    ("callable_result","(Text) -> Result[Output, Error]"),
    ("higher_order","((borrow Buffer) -> Int effects [], (take Value) -> Unit) -> ((Int) -> Text effects [io]) effects []"),
    ("callable_tuple_param","(borrow (Text, Int)) -> Unit"),
    ("callable_generic","List[(Int) -> Int effects []]"),
    ("tuple_of_callables","((Int) -> Int, (Text) -> Text)"),
    ("dynamic_callable_arg","(dyn Printable) -> Text"),
    ("computed_nested_specialization","Array[Int, comptime(meta.width::[T]())]"),
    ("computed_nested_conversion","Array[Int, comptime(size as UInt[64])]"),
    ("pointer_type","Ptr[UInt[8]]"),
    ("shared_record","Shared[record(name: Text, payload: Bytes)]"),
    ("numeric_matrix_storage","Array[Float[32], comptime(rows * cols)]"),
]

CONTEXTS=[
    ("binding","val value: <TYPE> = input"),
    ("parameter","function f(value: <TYPE>):\n    pass"),
    ("return","function f() -> <TYPE>:\n    pass"),
    ("field","struct Holder:\n    value: <TYPE>"),
    ("alias","type Alias = <TYPE>"),
    ("type_argument","val value: Container[<TYPE>] = input"),
    ("specialization","val value = convert::[<TYPE>](input)"),
    ("conversion","val value = input as <TYPE>"),
]


def first(tree,kind):
    return next(tree.find_data(kind))


def outermost(tree,kind):
    # Source order distinguishes an outer specialization/conversion from a
    # nested comptime argument using the same construct.
    return min(tree.find_data(kind),key=lambda node:node.meta.start_pos)


def extract(tree,context):
    if context=="binding":
        return children(first(tree,"binding_head"))[-1]
    if context=="parameter":
        return first(tree,"parameter").children[-2]
    if context=="return":
        return first(tree,"function_head").children[-1]
    if context=="field":
        return first(tree,"field_decl").children[-2]
    if context=="alias":
        return children(first(tree,"alias_definition"))[-1]
    if context=="type_argument":
        outer=children(first(tree,"binding_head"))[-1]
        return children(children(outer,"type_arguments")[0])[0]
    if context=="specialization":
        return children(outermost(tree,"specialization"))[0]
    if context=="conversion":
        return children(outermost(tree,"explicit_conversion"))[-1]
    raise AssertionError(context)


def conversion_precedence_audit(reference,failures):
    # The desired conversion operand is taken from explicitly enumerated
    # source spans, not derived from the grammar's own precedence.
    cases=[]
    for target in ("Int[8]","UInt[128]","Float[64]","Array[Int, comptime(N)]"):
        for sign in ("+","-","~","- -"):
            for operand in ("128","value","source()?", "2 ** 3","2 ** -3","2 ** 3 ** 4"):
                expression=sign+operand
                cases.append((expression+" as "+target,expression,"unary_expression"))
        for expression in ("2 ** 3","base ** exponent","2 ** -3","2 ** 3 ** 4"):
            cases.append((expression+" as "+target,expression,"power"))
        for op in ("*","/","//","%","+","-","<<",">>","&","^","|","==","<","in","and","or"):
            cases.extend([
                (f"x {op} y as {target}","y","power"),
                (f"x as {target} {op} y","x","power"),
            ])
        cases.extend([
            (f"not value as {target}","value","power"),
            (f"(-value) as {target}","(-value)","power"),
            (f"-(value as {target})","value","power"),
            (f"(base as {target}) ** exponent","base","power"),
            (f"base ** (exponent as {target})","exponent","power"),
            (f"(base ** exponent) as {target}","(base ** exponent)","power"),
            (f"mask & (base ** exponent as {target})","base ** exponent","power"),
            (f"mask & ((base ** exponent) as {target})","(base ** exponent)","power"),
            (f"mask & (-(base ** exponent) as {target})","-(base ** exponent)","unary_expression"),
            (f"value? as {target}","value?","power"),
            (f"-value? as {target}","-value?","unary_expression"),
        ])
    huge="-"+"9"*6000
    cases.append((huge+" as Int[comptime(N)]",huge,"unary_expression"))
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    checks=invalid_checks=distinctions=0
    for engine,parser in engines:
        for expr,operand,kind in cases:
            for template in ("val result = {}", "function run():\n    return {}"):
                # The huge literal is also checked in a function; no host
                # integer conversion or width checking is performed here.
                source=template.format(expr)
                checks+=1
                try:
                    tree=parse_source(source,parser)
                    cast=outermost(tree,"explicit_conversion")
                    actual=children(cast)[0]
                    span=source[actual.meta.start_pos:actual.meta.end_pos]
                    if span!=operand or actual.data!=kind:
                        failures.append(dict(engine=engine,source=source,reason="incorrect conversion operand",
                                             expected=[operand,kind],actual=[span,str(actual.data)]))
                except (LarkError,SyntaxRuleError,StopIteration) as exc:
                    failures.append(dict(engine=engine,source=source,reason=str(exc)))
        for target in ("Int[8]","Float[64]","List[Int]","(Int) -> Int"):
            for expression,fragment in [
                (f"base as {target} ** exponent","parenthesize the conversion"),
                (f"base as {target} as U","unexpected"),
                (f"mask & base ** exponent as {target}","parenthesize mixed arithmetic"),
                (f"base ** exponent as {target} << shift","parenthesize mixed arithmetic"),
                (f"mask | -base ** exponent as {target}","parenthesize mixed arithmetic"),
            ]:
                invalid_checks+=1
                source="val result = "+expression
                try:
                    parse_source(source,parser)
                except SyntaxRuleError as exc:
                    if fragment not in exc.message:
                        failures.append(dict(engine=engine,source=source,reason="incorrect conversion boundary diagnostic",actual=str(exc)))
                else:
                    failures.append(dict(engine=engine,source=source,reason="accepted ungrouped conversion boundary"))
        for left,right in [
            ("-128 as Int[8]","-(128 as Int[8])"),
            ("~mask as UInt[8]","~(mask as UInt[8])"),
            ("base ** exponent as Float[64]","(base as Float[64]) ** exponent"),
            ("base ** exponent as Float[64]","base ** (exponent as Float[64])"),
            ("-base ** exponent as Int","(-base) ** exponent as Int"),
            ("base ** exponent ** extra as Int","(base ** exponent) ** extra as Int"),
            ("base * exponent as Float[64]","(base * exponent) as Float[64]"),
        ]:
            a=parse_source("val result = "+left,parser)
            b=parse_source("val result = "+right,parser)
            distinctions+=1
            if trees_equal(a,b):
                failures.append(dict(engine=engine,left=left,right=right,reason="conversion precedence tree collision"))
    return checks,invalid_checks,distinctions


def constraint_identity_audit(reference,failures):
    # Expected identity is independent of the implementation's digest.
    f_pairs=[
        ('f"{name}"','f"{ name }"',True),
        ('f"{a+b}"','f"{ a + b }"',True),
        ('f"{f"{name}"}"','f"{ f"{ name }" }"',True),
        ('f"{ {key: value} }"','f"{  { key : value }  }"',True),
        ('f"""😀\r\n{name}"""','f"""😀\r\n{ name }"""',True),
        ('f" {name}"','f"{ name }"',False),
        ('f"{name}"','f"""{name}"""',False),
        ('f"{a}{b}"','f"{b}{a}"',False),
        ('f"{a+b}"','f"{(a+b)}"',False),
        (r'f"\x41 {name}"','f"A {name}"',False),
        ('f"{f" {name}"}"','f"{f"{name}"}"',False),
    ]
    pairs=[('Trait[Int]','Trait[ Int ]',True),
           ('Trait[Int]','Trait[(Int)]',False),
           ('Trait[16]','Trait[0x10]',False)]
    pairs.extend((f'Trait[comptime({a})]',f'Trait[comptime({b})]',wanted) for a,b,wanted in f_pairs)
    templates=[
        'interface Combined extends <A>, <B>:\n    function run()',
        'interface Combined extends (\n    <A>,\n    <B>,\n):\n    function run()',
        'function f[T: <A> & <B>]():\n    pass',
        'type Alias[T: <A> & <B>] = T',
    ]
    checks=identity_checks=format_checks=collision_checks=0
    for engine,parser in [('earley',reference),('deterministic',DeterministicParser())]:
        for a,b,wanted in pairs:
            try:
                roots=[parse_source('type Alias = '+ref,parser) for ref in (a,b)]
                refs=[extract(root,'alias') for root in roots]
                providers=[lambda token,root=root:parts(token,root.meta.interpolations) for root in roots]
                identical=identity_equal(*refs,*providers)
                digest_equal=identity_fingerprint(refs[0],providers[0])==identity_fingerprint(refs[1],providers[1])
                identity_checks+=1
                if identical!=wanted or (wanted and not digest_equal):
                    raise AssertionError('identity or digest consistency')
            except (LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,a=a,b=b,reason=str(exc)))
            for template in templates:
                checks+=1
                source=normalize_source(template.replace('<A>',a).replace('<B>',b))
                primary=coordinate(source,source.index(normalize_source(b),source.index(normalize_source(a))+len(normalize_source(a))))
                previous=coordinate(source,source.index(normalize_source(a)))
                try:
                    tree=parse_source(source,parser)
                    if wanted:
                        raise AssertionError('duplicate accepted')
                    if 'f"' in source:
                        for padding in (True,False):
                            changed,_=rewrite_boundaries(source,tree,padding=padding)
                            parsed=parse_source(changed,parser)
                            format_checks+=1
                            if not source_equivalent(source,tree,changed,parsed):
                                raise AssertionError('distinct references changed during formatting')
                except SyntaxRuleError as exc:
                    if not (wanted and exc.message=='duplicate interface constraint or parent'
                            and (exc.line,exc.column)==primary
                            and exc.related==(('previous constraint or parent',*previous),)):
                        failures.append(dict(engine=engine,source=source,reason=str(exc),
                                             expected_primary=primary,expected_related=previous))
                except (LarkError,ValueError,AssertionError) as exc:
                    failures.append(dict(engine=engine,source=source,reason=str(exc)))
        # Intentional collision: distinct literal text stays distinct; a third
        # node with the first node's field structure reports the first origin.
        roots=[parse_source('type Alias = Trait[comptime('+f+')]',parser)
               for f in ('f"{x}"','f" {x}"','f"{ x }"')]
        refs=[extract(root,'alias') for root in roots]
        fields={key:value for root in roots for key,value in root.meta.interpolations.items()}
        provider=lambda token:parts(token,fields)
        metrics={}
        pair=first_identity_duplicate(refs,format_parts=provider,fingerprint=lambda node:b'forced',metrics=metrics)
        collision_checks+=1
        if (pair is None or pair[0] is not refs[2] or pair[1] is not refs[0]
                or metrics!={'fingerprints':3,'exact_comparisons':2,'distinct_collisions':1}):
            failures.append(dict(engine=engine,reason='collision incorrectly resolved',metrics=metrics))
    parser=DeterministicParser()
    scaling=[]
    for n in (128,256,512,1024):
        source='interface Combined extends '+', '.join(f'Parent[Container[Type{i}]]' for i in range(n))+':\n    function run()\n'
        owner=first(parser.parse(source),'interface_definition')
        refs=children(owner,'type_ref')
        metrics={}
        check_unique_type_refs(refs,{},metrics=metrics)
        duplicate_metrics={}
        duplicate=first_identity_duplicate([*refs,refs[0]],metrics=duplicate_metrics)
        if (metrics!={'fingerprints':n,'exact_comparisons':0,'distinct_collisions':0}
                or duplicate_metrics!={'fingerprints':n+1,'exact_comparisons':1,'distinct_collisions':0}
                or duplicate is None or duplicate[0] is not refs[0] or duplicate[1] is not refs[0]):
            failures.append(dict(reason='unexpected constraint index work',n=n,metrics=metrics,duplicate_metrics=duplicate_metrics))
        gc.collect()
        tracemalloc.start()
        start=time.perf_counter()
        check_declaration_shape(owner)
        elapsed=(time.perf_counter()-start)*1000
        _,peak=tracemalloc.get_traced_memory()
        tracemalloc.stop()
        scaling.append(dict(n=n,metrics=metrics,duplicate_metrics=duplicate_metrics,ms=round(elapsed,3),peak_traced_bytes=peak))
    depth=1024
    a=extract(parse_source('type Alias = '+'Layer['*depth+'Int'+']'*depth,parser),'alias')
    b=extract(parse_source('type Alias = '+'Layer[ '*depth+'Int'+']'*depth,parser),'alias')
    if not identity_equal(a,b) or identity_fingerprint(a)!=identity_fingerprint(b):
        failures.append(dict(reason='deep constraint structural identity differs',depth=depth))
    return dict(list_checks=checks,identity_checks=identity_checks,format_checks=format_checks,
                forced_collision_checks=collision_checks,deep_identity_depth=depth,scaling=scaling)


def run(parser):
    failures=[]
    checks=0
    for name,type_source in TYPES:
        reference=extract(parse_source(f"val value: {type_source} = input",parser),"binding")
        for context,template in CONTEXTS:
            source=template.replace("<TYPE>",type_source)
            checks+=1
            try:
                tree=parse_source(source,parser)
                actual=extract(tree,context)
                if not isinstance(actual,Tree) or actual!=reference:
                    failures.append(dict(id=name,context=context,reason="type tree differs",source=source,
                                         expected=reference.pretty(),
                                         actual=actual.pretty() if isinstance(actual,Tree) else repr(actual)))
            except (LarkError,SyntaxRuleError) as exc:
                failures.append(dict(id=name,context=context,reason=str(exc),source=source))
    distinct_pairs=[
        ("effect_scope","() -> ((Int) -> Int effects [])", "() -> ((Int) -> Int) effects []"),
        ("effect_bound","(Int) -> Int effects []","(Int) -> Int effects [io]"),
        ("effect_inference","(Int) -> Int","(Int) -> Int effects []"),
        ("mode","(borrow Buffer) -> Int","(take Buffer) -> Int"),
        ("tuple_vs_args","((Int, Int)) -> Unit","(Int, Int) -> Unit"),
        ("type_vs_constant","Array[Int, N]","Array[Int, comptime(N)]"),
        ("numeric_width","Int[8]","Int[16]"),
        ("dynamic_static","dyn Printable","Printable"),
        ("nested_arrow","() -> ((Int) -> Int)","(Int) -> (() -> Int)"),
    ]
    for name,a,b in distinct_pairs:
        left=extract(parse_source(f"val value: {a} = input",parser),"binding")
        right=extract(parse_source(f"val value: {b} = input",parser),"binding")
        if left==right:
            failures.append(dict(id=name,reason="type tree collision",left=a,right=b))
    precedence_checks,precedence_rejects,precedence_distinctions=conversion_precedence_audit(parser,failures)
    constraint_identity=constraint_identity_audit(parser,failures)
    report=dict(constraint_identity=constraint_identity,types=len(TYPES),contexts=len(CONTEXTS),context_checks=checks,
                distinct_pairs=len(distinct_pairs),failures=failures,
                conversion_precedence_checks=precedence_checks,
                conversion_boundary_rejections=precedence_rejects,
                conversion_tree_distinctions=precedence_distinctions,
                limitations=["syntax only; not type identity, constraints, effect inference or overload resolution"])
    (HERE/"type-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Types: {checks} cross-context checks, {len(distinct_pairs)} distinctions, "
          f"{precedence_checks} conversion precedence checks, {precedence_rejects} boundary rejections, "
          f"{precedence_distinctions} conversion tree distinctions, {constraint_identity['list_checks']} constraint lists, "
          f"{constraint_identity['identity_checks']} identity pairs, {len(failures)} failures")
    for failure in failures[:12]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("type syntax composition checks failed")
