"""Differential sequence/record/constructor pattern shapes and projection audit."""
import json
import gc
import re
import time
import tracemalloc
from dataclasses import asdict
from itertools import product, permutations

from lark.exceptions import LarkError
from deterministic import DeterministicParser
from sequence_pattern import sequence_plan, SequencePatternPlan, Projection
from record_pattern import record_plan, RecordPatternPlan
from constructor_pattern import constructor_plan, ConstructorPatternPlan, ProjectionError
from tree_utils import equal as trees_equal
from validate import HERE, ROOT, SyntaxRuleError, parse_source, read_source, children, pattern_bindings

def program(pattern):
    return "match input:\n    case "+pattern+":\n        pass\n"

def oracle(prefix,suffix,kind,length):
    # Independently specify sequence partition using actual index slices.
    items=list(range(length))
    if kind is None:
        return Projection(tuple(items),(),None) if len(items)==prefix else None
    if len(items)<prefix+suffix:
        return None
    front=items[:prefix]
    back=items[-suffix:] if suffix else []
    middle=items[prefix:len(items)-suffix]
    assert front+middle+back==items
    span=(len(front),len(front)+len(middle)) if kind=="capture" else None
    return Projection(tuple(front),tuple(back),span)


def reachability_audit(engines,failures):
    # Total patterns are intentionally limited to what the spelling alone
    # proves. A tuple/list/record/constructor may be total after type
    # resolution, but this audit must not enforce a guessed type.
    totals=("_","val item","(_)","((val item))","0 | _",
            "(0 | (_))","Some(_) | _","(1 | 2) | _",
            "Box(val item) | val item")
    partials=("0","A","Some(_)","()","(val item, _)","[*_]",
              "record(*_)","Payload(*_)","true | false","(_,)")
    # Mark the exact nodes in original source, independent of AST positions.
    conflicts=[]
    for total in totals:
        for later in ("0","_","val other","Next"):
            for prefix,body in (("match input:", "pass"),("val result = match input:", "1")):
                conflicts.append((f"{prefix}\n    ⟪case {total}:\n        {body}\n"
                                  f"    ⟦case {later}:\n        {body}",
                                  "unreachable case after an unguarded irrefutable case",
                                  "irrefutable case"))
    bad_alternatives=(
        "⟪_ | ⟦A","⟪val item | ⟦val item","⟪(_) | ⟦A",
        "A | ⟪_ | ⟦B","⟪(A | _) | ⟦B",
        "A | ⟪(B | _) | ⟦C","⟪val item | ⟦Box(val item)",
    )
    for pattern in bad_alternatives:
        for template in ("{}","({})","Some({})","[{}, *_]",
                         "record(value = {}, *_)","({},)","Outer(value = {})"):
            for guard in (""," if check()"):
                conflicts.append((program(template.format(pattern)+guard),
                                  "unreachable pattern alternative after an irrefutable alternative",
                                  "irrefutable alternative"))
    deep="("*768+"_"+")"*768
    conflicts.append((f"match input:\n    ⟪case {deep}:\n        pass\n    ⟦case Next:\n        pass",
                      "unreachable case after an unguarded irrefutable case","irrefutable case"))
    accepted=[]
    for pattern in totals:
        for guard in ("check()","true"):
            for later in ("0","_","val other"):
                source=f"match input:\n    case {pattern} if {guard}:\n        pass\n    case {later}:\n        pass"
                accepted.append((source,guard))
        accepted.append((f"match input:\n    case First:\n        pass\n    case {pattern}:\n        pass",None))
    for pattern in partials:
        accepted.append((f"match input:\n    case {pattern}:\n        pass\n    case _:\n        pass",None))
    # A nested unconditional alternative closes only its own subpattern.
    for pattern in ("Some(A | _)","[A | _, *_]","record(value = A | _, *_)",
                    "(A | _, val item)","Payload(value = A | _)"):
        accepted.append((f"match input:\n    case {pattern}:\n        pass\n    case _:\n        pass",None))
    # A nested match has a separate reachability boundary.
    accepted.append(("match input:\n    case Some(_):\n        match other:\n            case _:\n"
                     "                pass\n    case _:\n        pass",None))
    rejections=acceptances=guard_checks=0
    for engine,parser in engines:
        for marked,message,label in conflicts:
            positions={}
            line=column=1
            for ch in marked:
                if ch in {"⟪","⟦"}:
                    positions[ch]=(line,column)
                elif ch=="\n":
                    line+=1
                    column=1
                else:
                    column+=1
            source=marked.replace("⟪","").replace("⟦","")
            rejections+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=positions["⟦"] or message not in exc.message
                        or exc.related!=((label,*positions["⟪"]),)):
                    failures.append(dict(engine=engine,source=source,reason="reachability diagnostic",
                                         actual=str(exc),expected=positions))
            else:
                failures.append(dict(engine=engine,source=source,reason="syntactically unreachable pattern accepted"))
        for source,guard in accepted:
            acceptances+=1
            try:
                tree=parse_source(source,parser)
                if guard is not None:
                    # A guard is one expression on the case, not copied into
                    # alternative nodes. This is structure, not execution.
                    guard_checks+=1
                    arms=children(next(tree.find_data("match_block")),"case_arm")
                    parts=children(arms[0])
                    actual=(source[parts[1].meta.start_pos:parts[1].meta.end_pos]
                            if len(parts)==3 else None)
                    if len(arms)!=2 or actual!=guard:
                        failures.append(dict(engine=engine,source=source,reason="guard is not a single case expression",actual=actual))
            except (SyntaxRuleError,LarkError) as exc:
                failures.append(dict(engine=engine,source=source,reason="type-dependent or guarded pattern rejected",actual=str(exc)))
    return dict(reachability_rejections=rejections,reachability_acceptances=acceptances,guard_shape_checks=guard_checks)


def record_audit(engines,failures):
    names=("first","second","third")
    available_names=names+("other",)
    requests=[(fields,open_shape)
              for size in range(1,len(names)+1)
              for fields in permutations(names,size)
              for open_shape in (False,True)]
    requests.append(((),True))
    available_shapes=[fields for size in range(len(available_names)+1)
                      for fields in permutations(available_names,size)]
    shape_checks=projection_checks=layout_checks=nested_checks=0
    for fields,open_shape in requests:
        parts=[name+" = _" for name in fields]+(["*_"] if open_shape else [])
        pattern="record("+", ".join(parts)+")"
        variant="record(\n        "+",\n        ".join(parts)+",\n    )"
        expected=RecordPatternPlan(fields,open_shape)
        parsed=[]
        for engine,parser in engines:
            try:
                tree=parse_source(program(pattern),parser)
                multiline=parse_source(program(variant),parser)
                parsed.append(tree)
                plan=record_plan(next(tree.find_data("record_pattern")))
                shape_checks+=1
                layout_checks+=1
                if plan!=expected or not trees_equal(tree,multiline):
                    failures.append(dict(engine=engine,record_pattern=pattern,expected=asdict(expected),
                                         actual=asdict(plan),layout_equal=trees_equal(tree,multiline)))
                for available in available_shapes:
                    projection_checks+=1
                    # Independent predicate on sets and linear index lookup,
                    # rather than constructing the plan's name-index map.
                    matches=(set(fields)<=set(available) if open_shape else set(fields)==set(available))
                    wanted=tuple(available.index(name) for name in fields) if matches else None
                    actual=plan.project(available)
                    if actual!=wanted:
                        failures.append(dict(engine=engine,record_pattern=pattern,available=available,
                                             expected=wanted,actual=actual))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,record_pattern=pattern,error=repr(exc)))
        if len(parsed)==2 and not trees_equal(*parsed,positions=True):
            failures.append(dict(record_pattern=pattern,reason="parser tree mismatch"))
    for pattern,expected_records,expected_lists in [
        ("record(first = record(inner = val item, *_), second = [val head, *val tail], *_)",
         [RecordPatternPlan(("inner",),True),RecordPatternPlan(("first","second"),True)],
         [SequencePatternPlan(1,0,"capture","tail")]),
        ("[record(item = val x, *_), *_]",
         [RecordPatternPlan(("item",),True)],[SequencePatternPlan(1,0,"discard",None)]),
        ("record(first = Some(val value)) | record(second = Some(val value), *_)",
         [RecordPatternPlan(("first",),False),RecordPatternPlan(("second",),True)],[]),
        ("Ok(record(value = val item, flag = true))",
         [RecordPatternPlan(("value","flag"),False)],[]),
        ("record(item = A | B, *_)",[RecordPatternPlan(("item",),True)],[]),
    ]:
        for engine,parser in engines:
            nested_checks+=1
            try:
                tree=parse_source(program(pattern),parser)
                records=[record_plan(node) for node in tree.find_data("record_pattern")]
                lists=[sequence_plan(node) for node in tree.find_data("list_pattern")]
                if records!=expected_records or lists!=expected_lists:
                    failures.append(dict(engine=engine,record_pattern=pattern,
                                         records=[asdict(p) for p in records],lists=[asdict(p) for p in lists]))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,record_pattern=pattern,error=repr(exc)))
    duplicate_shape_checks=0
    for open_shape in (False,True):
        duplicate_shape_checks+=1
        try:
            RecordPatternPlan(("first",),open_shape).project(("first","first"))
        except ValueError:
            pass
        else:
            failures.append(dict(reason="accepted invalid duplicate-field shape",open_shape=open_shape))
    return dict(record_shapes=len(requests),record_shape_checks=shape_checks,
                record_projection_checks=projection_checks,record_layout_checks=layout_checks,
                record_nested_checks=nested_checks,record_duplicate_shape_checks=duplicate_shape_checks)

def constructor_audit(engines,failures):
    names=("first","second","third")
    declared_names=names+("other",)
    requests=[(positional,fields,open_shape)
              for positional in range(4)
              for size in range(len(names)+1)
              for fields in permutations(names,size)
              for open_shape in (False,True)
              if positional or fields or open_shape]
    declarations=[fields for size in range(len(declared_names)+1)
                  for fields in permutations(declared_names,size)]
    shape_checks=projection_checks=layout_checks=0
    outcomes={}
    for positional,fields,open_shape in requests:
        parts=["_"]*positional+[name+" = _" for name in fields]+(["*_"] if open_shape else [])
        pattern="Example.Payload("+", ".join(parts)+")"
        variant="Example.Payload(\n        "+",\n        ".join(parts)+",\n    )"
        expected=ConstructorPatternPlan(positional,fields,open_shape)
        parsed=[]
        for engine,parser in engines:
            try:
                tree=parse_source(program(pattern),parser)
                multiline=parse_source(program(variant),parser)
                parsed.append(tree)
                plan=constructor_plan(next(tree.find_data("value_or_constructor_pattern")))
                shape_checks+=1
                layout_checks+=1
                if plan!=expected or not trees_equal(tree,multiline):
                    failures.append(dict(engine=engine,constructor_pattern=pattern,expected=asdict(expected),
                                         actual=asdict(plan),layout_equal=trees_equal(tree,multiline)))
                for declaration in declarations:
                    projection_checks+=1
                    # Independent oracle: select prefix names, then append
                    # explicit selectors. Check each name at most once and
                    # closed coverage before projecting to layout indices.
                    if not declaration:
                        wanted="no_payload"
                    elif positional>len(declaration):
                        wanted="too_many_positionals"
                    elif not set(fields)<=set(declaration):
                        wanted="unknown_field"
                    elif set(fields)&set(declaration[:positional]):
                        wanted="overlap"
                    elif not open_shape and set(declaration[:positional]+fields)!=set(declaration):
                        wanted="incomplete"
                    else:
                        wanted=tuple(declaration.index(name) for name in declaration[:positional]+fields)
                    try:
                        actual=plan.project(declaration)
                    except ProjectionError as exc:
                        actual=exc.code
                    outcome=actual if isinstance(actual,str) else "valid"
                    outcomes[outcome]=outcomes.get(outcome,0)+1
                    if actual!=wanted:
                        failures.append(dict(engine=engine,constructor_pattern=pattern,declaration=declaration,
                                             expected=wanted,actual=actual))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,constructor_pattern=pattern,error=repr(exc)))
        if len(parsed)==2 and not trees_equal(*parsed,positions=True):
            failures.append(dict(constructor_pattern=pattern,reason="parser tree mismatch"))
    nested_checks=0
    for pattern,expected_constructors in [
        ("Some(record(item = Result.Ok(val item, *_), *_), *_)",
         [ConstructorPatternPlan(1,(),True),ConstructorPatternPlan(1,(),True)]),
        ("[Example.Entry(first = val x, *_), *_]",[ConstructorPatternPlan(0,("first",),True)]),
        ("A(val item, *_) | B(value = val item, *_)",
         [ConstructorPatternPlan(1,(),True),ConstructorPatternPlan(0,("value",),True)]),
        ("Payload(record(field = val x), items = [*val tail], *_)",
         [ConstructorPatternPlan(1,("items",),True)]),
    ]:
        for engine,parser in engines:
            nested_checks+=1
            try:
                tree=parse_source(program(pattern),parser)
                actual=[constructor_plan(node) for node in tree.find_data("value_or_constructor_pattern")]
                if actual!=expected_constructors:
                    failures.append(dict(engine=engine,constructor_pattern=pattern,
                                         actual=[asdict(p) for p in actual]))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,constructor_pattern=pattern,error=repr(exc)))
    invalid_shape_checks=0
    for open_shape in (False,True):
        invalid_shape_checks+=1
        try:
            ConstructorPatternPlan(1,(),open_shape).project(("first","first"))
        except ProjectionError as exc:
            if exc.code!="invalid_shape":
                failures.append(dict(reason="wrong constructor duplicate-shape diagnostic",actual=exc.code))
        else:
            failures.append(dict(reason="accepted duplicate constructor field shape"))
    return dict(constructor_shapes=len(requests),constructor_shape_checks=shape_checks,
                constructor_projection_checks=projection_checks,constructor_layout_checks=layout_checks,
                constructor_nested_checks=nested_checks,constructor_invalid_shape_checks=invalid_shape_checks,
                constructor_projection_outcomes=outcomes)

def binding_summary_scaling(engines,failures):
    """Structural scaling guard for pattern name-set validation, not parsing."""
    cases=[]
    for depth in (128,256,512,1024):
        right="val leaf"
        left="val leaf"
        for i in range(depth):
            right=f"(val n{i}, {right})"
            left=f"({left}, val n{i})"
        for shape,pattern in (("right",right),("left",left)):
            cases.append((f"{shape}_{depth}",pattern,depth,0,depth<=256))
    for level in (6,8):
        names=[f"val n{i}" for i in range(2**level)]
        while len(names)>1:
            names=[f"({a}, {b})" for a,b in zip(names[::2],names[1::2])]
        cases.append((f"balanced_{level}",names[0],(2**level)//2*level,0,True))
    for count in (16,64,128):
        independent="("+", ".join(f"A(val n{i}) | B(val n{i})" for i in range(count))+")"
        cases.append((f"independent_{count}",independent,count-1,2*count,True))
    for count in (32,128):
        forward=", ".join(f"val n{i}" for i in range(count))
        reverse=", ".join(f"val n{i}" for i in reversed(range(count)))
        cases.append((f"reversed_branches_{count}",f"A({forward}) | B({reverse})",2*(count-1),2*count,True))
    cases.append(("group_wrappers","("*512+"val leaf"+")"*512,0,0,False))
    metrics_checks=representative_checks=scope_checks=0
    measurements=[]
    for ident,pattern,probes,alternative_slots,reference_ok in cases:
        source=program(pattern)
        sites={}
        for match in re.finditer(r"\bval ([A-Za-z_][A-Za-z0-9_]*)",source):
            sites.setdefault(match.group(1),[]).append(match.start(1))
        physical=sum(len(values) for values in sites.values())
        for engine,parser in engines:
            if engine=="earley" and not reference_ok:
                continue
            metrics_checks+=1
            try:
                tree=parser.parse(source,start="start")
                target=children(next(tree.find_data("case_arm")))[0]
                metrics={}
                summary=pattern_bindings(target,metrics=metrics)
                if (set(summary)!=set(sites)
                        or metrics["merge_probes"]!=probes or metrics["merge_moves"]!=probes
                        or metrics["alternative_name_slots"]!=alternative_slots
                        or metrics["peak_pending_entries"]>physical
                        or metrics["final_pending_entries"]!=len(sites) or metrics["final_pending_maps"]!=1):
                    failures.append(dict(id=ident,engine=engine,reason="binding summary scaling",actual=metrics,
                                         expected_probes=probes,expected_alternatives=alternative_slots,physical_sites=physical))
                for name,offsets in sites.items():
                    representative_checks+=1
                    token=summary.get(name)
                    if token is None or token.start_pos!=offsets[0] or str(token)!=name:
                        failures.append(dict(id=ident,engine=engine,reason="wrong first representative",name=name))
                # Full validated scope-map still owns all physical sites;
                # small-to-large insertion order must not leak into it.
                validated=parse_source(source,parser)
                groups=[row for row in validated.meta.binding_scope["declarations"] if row["kind"]=="pattern"]
                scope_checks+=1
                if [row["name"] for row in groups]!=list(sites):
                    failures.append(dict(id=ident,engine=engine,reason="scope-map order changed"))
                else:
                    for row in groups:
                        expected=[dict(line=2,column=offset-source.index("\n")) for offset in sites[row["name"]]]
                        if row["sites"]!=expected:
                            failures.append(dict(id=ident,engine=engine,reason="scope-map physical sites changed",name=row["name"]))
                # Measure only name-set validation of an already parsed
                # tree, on the same skew shapes as the original repro.
                # Timing is informative, not a host-dependent test gate.
                if engine=="deterministic" and ident.startswith("right_"):
                    gc.collect()
                    tracemalloc.start()
                    begin=time.perf_counter()
                    try:
                        measured=pattern_bindings(target)
                        elapsed=time.perf_counter()-begin
                        _,peak=tracemalloc.get_traced_memory()
                    finally:
                        tracemalloc.stop()
                    if set(measured)!=set(sites):
                        failures.append(dict(id=ident,engine=engine,reason="measured binding summary differed"))
                    measurements.append(dict(depth=int(ident.split("_")[1]),names=len(sites),peak_bytes=peak,
                                             elapsed_ms=round(elapsed*1000,3),**metrics))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError,StopIteration) as exc:
                failures.append(dict(id=ident,engine=engine,reason=str(exc)))
    return dict(binding_summary_cases=len(cases),binding_summary_metric_checks=metrics_checks,
                binding_summary_representatives=representative_checks,binding_summary_scope_checks=scope_checks,
                binding_summary_measurements=measurements)


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    shape_checks=projection_checks=layout_checks=0
    cases=[]
    for count in range(5):
        parts=["_"]*count
        cases.append((parts,count,0,None,None))
    for prefix,suffix,kind in product(range(4),range(4),("capture","discard")):
        marker="*val remaining" if kind=="capture" else "*_"
        parts=["_"]*prefix+[marker]+["_"]*suffix
        cases.append((parts,prefix,suffix,kind,"remaining" if kind=="capture" else None))
    for parts,prefix,suffix,kind,name in cases:
        compact="["+", ".join(parts)+"]"
        multiline="[\n        "+",\n        ".join(parts)+",\n    ]" if parts else "[\n    ]"
        expected=SequencePatternPlan(prefix,suffix,kind,name)
        trees=[]
        for engine,parser in engines:
            try:
                tree=parse_source(program(compact),parser)
                variant=parse_source(program(multiline),parser)
                trees.append(tree)
                actual=sequence_plan(next(tree.find_data("list_pattern")))
                shape_checks+=1
                layout_checks+=1
                if actual!=expected or not trees_equal(tree,variant):
                    failures.append(dict(engine=engine,pattern=compact,expected=asdict(expected),actual=asdict(actual),
                                         layout_equal=trees_equal(tree,variant)))
                for length in range(10):
                    projection_checks+=1
                    actual_projection=actual.project(length)
                    wanted=oracle(prefix,suffix,kind,length)
                    if actual_projection!=wanted:
                        failures.append(dict(engine=engine,pattern=compact,length=length,
                                             expected=None if wanted is None else asdict(wanted),
                                             actual=None if actual_projection is None else asdict(actual_projection)))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,pattern=compact,error=repr(exc)))
        if len(trees)==2 and not trees_equal(*trees,positions=True):
            failures.append(dict(pattern=compact,reason="parser tree mismatch"))
    nested_checks=0
    for pattern,expected in [
        ("[[val first, *val row], *val rows]",
         [(1,0,"capture","row"),(1,0,"capture","rows")]),
        ("[*_, [*val row, val last]]",
         [(0,1,"capture","row"),(0,1,"discard",None)]),
        ("[val item, *val rest] | [*val rest, val item]",
         [(1,0,"capture","rest"),(0,1,"capture","rest")]),
        ("Some([val first, *val rest])",[(1,0,"capture","rest")]),
        ("[A | B, *_, (val item,)]",[(1,1,"discard",None)]),
    ]:
        for engine,parser in engines:
            nested_checks+=1
            try:
                tree=parse_source(program(pattern),parser)
                plans=[sequence_plan(node) for node in tree.find_data("list_pattern")]
                actual=[(p.prefix_count,p.suffix_count,p.rest_kind,p.rest_name) for p in plans]
                if actual!=expected:
                    failures.append(dict(engine=engine,pattern=pattern,expected=expected,actual=actual))
            except (SyntaxRuleError,LarkError,ValueError,AssertionError) as exc:
                failures.append(dict(engine=engine,pattern=pattern,error=repr(exc)))
    # A variable-length middle is represented as a half-open interval,
    # never enumerated or materialized by the abstract plan.
    large_checks=0
    for kind in ("capture","discard"):
        plan=SequencePatternPlan(2,2,kind,"rest" if kind=="capture" else None)
        length=2**128
        wanted=Projection((0,1),(length-2,length-1),(2,length-2) if kind=="capture" else None)
        large_checks+=1
        if plan.project(length)!=wanted:
            failures.append(dict(reason="large logical subsequence",kind=kind))
    cli_checks=0
    example=ROOT/"examples/number_stats.lang"
    inputs=json.loads((ROOT/"examples/number_stats.cases.json").read_text())["cases"]
    for engine,parser in engines:
        tree=parse_source(read_source(example),parser)
        plans=[sequence_plan(node) for node in tree.find_data("list_pattern")]
        if plans!=[SequencePatternPlan(0,0,None,None),SequencePatternPlan(1,0,"capture","tail")]:
            failures.append(dict(engine=engine,reason="number_stats list patterns",actual=[asdict(p) for p in plans]))
            continue
        for row in inputs:
            args=row["args"]
            projections=[plan.project(len(args)) for plan in plans]
            cli_checks+=1
            if not args:
                correct=(projections[0]==Projection((),(),None) and projections[1] is None)
            else:
                nonempty=projections[1]
                correct=(projections[0] is None and nonempty is not None and
                         nonempty.prefix_indices==(0,) and nonempty.suffix_indices==() and
                         nonempty.rest_span==(1,len(args)) and
                         [args[i] for i in nonempty.prefix_indices]+args[slice(*nonempty.rest_span)]==args)
            if not correct:
                failures.append(dict(engine=engine,reason="CLI argument partition",args=args))
    record_report=record_audit(engines,failures)
    constructor_report=constructor_audit(engines,failures)
    reachability_report=reachability_audit(engines,failures)
    summary_report=binding_summary_scaling(engines,failures)
    report=dict(shapes=len(cases),shape_checks=shape_checks,projection_checks=projection_checks,
                layout_checks=layout_checks,nested_checks=nested_checks,large_interval_checks=large_checks,
                cli_partition_checks=cli_checks,failures=failures,**record_report,**constructor_report,**reachability_report,**summary_report,
                limitations=["abstract length, field shape and projection plans; not runtime matching, borrow checking or exhaustive analysis"])
    (HERE/"pattern-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Patterns: {shape_checks} shapes, {projection_checks} length/projection checks, "
          f"{layout_checks} layout pairs, {nested_checks} nested/alternative checks, "
          f"{cli_checks} CLI partitions, {large_checks} large intervals; "
          f"{record_report['record_shape_checks']} record shapes, "
          f"{record_report['record_projection_checks']} record projections; "
          f"{constructor_report['constructor_shape_checks']} constructor shapes, "
          f"{constructor_report['constructor_projection_checks']} constructor projections, {len(failures)} failures")
    print(f"Pattern reachability: {reachability_report['reachability_rejections']} rejected, "
          f"{reachability_report['reachability_acceptances']} accepted, "
          f"{reachability_report['guard_shape_checks']} guard shapes")
    print(f"Pattern binding summaries: {summary_report['binding_summary_metric_checks']} scaling checks, "
          f"{summary_report['binding_summary_representatives']} representatives, "
          f"{summary_report['binding_summary_scope_checks']} scope maps")
    for failure in failures[:15]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("sequence pattern plans")
