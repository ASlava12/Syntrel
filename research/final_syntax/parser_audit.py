"""Conflict inventory and independent differential parser experiment.

LALR is a mechanically derived implementation grammar with virtual token
classification. The unchanged Earley grammar remains the independent
surface reference. Comparisons are finite, not a proof of language equality.
"""
from __future__ import annotations
import json
import re
import statistics
import time
import platform
from lark import Token, Tree
from tree_utils import tokens as tree_tokens, equal as trees_equal
from lark.common import ParserConf
from lark.exceptions import LarkError
from lark.parsers.lalr_analysis import LALR_Analyzer

from validate import HERE, ROOT, DOC, documentation_examples, parse_source, read_source, SyntaxRuleError
from deterministic import DeterministicParser
from stress import CONTEXTS as STRESS_CONTEXTS, EXPRESSIONS, LAYOUTS
from type_audit import TYPES, CONTEXTS as TYPE_CONTEXTS
from attribute_audit import TARGETS, ATTRIBUTES
from layout_audit import with_interline_layout, diagnostic_cases, normalize_for_coordinates
from validate import coordinate


def conflicts(rules):
    analyzer=LALR_Analyzer(ParserConf(rules,{},["start","expr"]),debug=False,strict=False)
    analyzer.compute_lr0_states()
    analyzer.compute_reads_relations()
    analyzer.compute_includes_lookback()
    analyzer.compute_lookaheads()
    result=[]
    for state in analyzer.lr0_itemsets:
        for lookahead,reduction in state.lookaheads.items():
            shift=lookahead in state.transitions
            if len(reduction)>1 or shift:
                result.append(dict(lookahead=str(lookahead.name),
                                   kind="reduce/reduce" if len(reduction)>1 else "shift/reduce",
                                   reductions=sorted(map(str,reduction)),
                                   shift_candidates=sorted(str(pointer) for pointer in state.closure
                                        if not pointer.is_satisfied and pointer.next==lookahead)))
    return len(analyzer.lr0_itemsets),sorted(result,key=lambda r:(r["lookahead"],r["kind"],r["reductions"]))


class DifferentialParser:
    def __init__(self,reference,deterministic):
        self.reference=reference
        self.deterministic=deterministic
        self.raw_comparisons=0
        self.accepted=0
        self.rejected=0
        self.token_position_checks=0

    @property
    def terminals(self):
        return self.reference.terminals

    @property
    def ignore_tokens(self):
        return self.reference.ignore_tokens

    def parse(self,text,start="start"):
        self.raw_comparisons+=1
        left=right=None
        left_error=right_error=None
        try:
            left=self.reference.parse(text,start=start)
        except (LarkError,SyntaxRuleError) as exc:
            left_error=exc
        try:
            right=self.deterministic.parse(text,start=start)
        except (LarkError,SyntaxRuleError) as exc:
            right_error=exc
        if (left_error is None)!=(right_error is None):
            raise AssertionError(f"parser acceptance mismatch: Earley={left_error!s}, LALR={right_error!s}")
        if left_error is not None:
            self.rejected+=1
            raise left_error
        if not trees_equal(left,right):
            raise AssertionError(f"tree mismatch\nEarley:\n{left.pretty()[:1200]}\nLALR:\n{right.pretty()[:1200]}")
        # Positions of retained semantic tokens must also agree.
        left_tokens=list(tree_tokens(left))
        right_tokens=list(tree_tokens(right))
        if len(left_tokens)!=len(right_tokens):
            raise AssertionError("semantic token count differs")
        for a,b in zip(left_tokens,right_tokens):
            self.token_position_checks+=1
            if (a.type,str(a),a.start_pos,a.end_pos,a.line,a.column,a.end_line,a.end_column)!=(
                    b.type,str(b),b.start_pos,b.end_pos,b.line,b.column,b.end_line,b.end_column):
                raise AssertionError(f"semantic token position mismatch: {a!r}/{b!r}")
        self.accepted+=1
        return left


def prefix_cases():
    """Generate targeted shared-prefix scenarios, not random valid-looking text."""
    cases=[]
    for params in ["","a","a,","a, b","a, b,","a, b, c","_","_, value","value, _","_, _"]:
        bound=[x.strip() for x in params.split(",") if x.strip() and x.strip()!="_"]
        body=bound[0] if bound else "1"
        for capture in ["","captures [parent] "]:
            form=f"{capture}({params}) => {body}"
            for template in ["val f = <EXPR>","val f = apply(<EXPR>)","val f = (<EXPR>)(1)"]:
                cases.append(("lambda_prefix",template.replace("<EXPR>",form),True))
    for expr in ["()","(a)","(a,)","(a,b)","((a,b),c)","(a + b)","(a[b])",
                 "(f(a,b))","(a, f(b))"]:
        cases.append(("ordinary_parenthesized",f"val value = {expr}",True))
    for lhs in ["value","value.field","value[0]","value.rows[i][j]","value[\n    i + 1\n]"]:
        for op in ["=","+=","**=","<<="]:
            cases.append(("lvalue_prefix",f"{lhs} {op} 1",True))
        cases.append(("expression_prefix",f"{lhs}",True))
        cases.append(("comptime_expression_assignment",f"{lhs} = comptime(1)",True))
        cases.append(("comptime_block_assignment",f"{lhs} = comptime:\n    1",True))
        cases.append(("value_if_assignment",f"{lhs} = if flag:\n    1\nelse:\n    2",True))
    for return_type in [""," -> Int"," -> ((Int) -> Int)"," -> ((borrow Buffer) -> Unit effects [io])"]:
        cases.append(("function_arrow",f"function f(value: Int){return_type}:\n    pass",True))
    for extra in ["(a+b) => a","(f(a)) => a","(a, 1) => a","(a, a) => a",
                  "(1) => 1","((a)) => a","(a) =>","f(a) -> Int"]:
        cases.append(("invalid_lambda_prefix","val value = "+extra,False))
    for bad in ["f() = 1","(value) = 1","value? = 1","value as Int = 1",
                "value[1:2] = 1","value = comptime","val f = a, b => a + b"]:
        cases.append(("invalid_assignment_or_arrow",bad,False))
    return cases


def operator_cases():
    operators=[
        ("power","**"),("multiplicative","*"),("additive","+"),
        ("shift","<<"),("shift",">>"),("bit_and","&"),("bit_xor","^"),("bit_or","|"),
        ("compare","<"),("compare","not in"),("logic_and","and"),("logic_or","or"),
    ]
    bit={"shift","bit_and","bit_xor","bit_or"}
    arithmetic={"power","multiplicative","additive"}
    cases=[]
    for a,op_a in operators:
        for b,op_b in operators:
            mixed=(a=="compare" and b=="compare"
                   or a in bit and b in bit and a!=b
                   or a in bit and b in arithmetic|{"compare"}
                   or b in bit and a in arithmetic|{"compare"})
            cases.append(("operator_pair",f"val value = x {op_a} y {op_b} z",not mixed))
            cases.append(("operator_group_left",f"val value = (x {op_a} y) {op_b} z",True))
            cases.append(("operator_group_right",f"val value = x {op_a} (y {op_b} z)",True))
    return cases


def depth_cases():
    n=768
    groups="("*n
    ends=")"*n
    return [
        ("deep_parentheses","val value = "+groups+"1"+ends,True),
        ("deep_unary","val value = "+"not "*n+"true",True),
        ("deep_type","val value: "+"List["*512+"Int"+"]"*512+" = source",True),
        ("deep_pattern","match value:\n    case "+"("*1024+"A"+")"*1024+":\n        pass",True),
        ("deep_duplicate_pattern","match value:\n    case "+groups+"(val x, val x)"+ends+":\n        pass",False),
        ("deep_defer_propagation","function f():\n    defer:\n        print("+groups+"load()?"+ends+")",False),
    ]


def benchmark(reference,deterministic):
    # Modest generated modules with the actual common prefixes. Parser
    # construction and package installation are excluded; no new-language
    # program is run. Record wall-clock observations, not CI speed gates.
    template="""function measure_{index}(value: Int) -> Int:
    var current = value
    current = comptime(1)
    current = comptime:
        2
    current += 1
    val transform = (item) => item + current
    return current |> transform
"""
    measurements=[]
    for n in (5,20,80):
        source="\n".join(template.format(index=i) for i in range(n))
        a=parse_source(source,reference)
        b=parse_source(source,deterministic)
        if not trees_equal(a,b):
            raise AssertionError("benchmark source differs between parsers")
        timers={}
        for name,parser in (("earley",reference),("deterministic",deterministic)):
            repetitions=[]
            for _ in range(3):
                start=time.perf_counter()
                parse_source(source,parser)
                repetitions.append(time.perf_counter()-start)
            timers[name]=round(statistics.median(repetitions)*1000,3)
        measurements.append(dict(functions=n,bytes=len(source.encode("utf-8")),lines=len(source.splitlines()),
                                 median_ms=timers,ratio=round(timers["earley"]/max(timers["deterministic"],0.001),2)))
    return measurements


def run(reference):
    deterministic=DeterministicParser()
    old_states,old_conflicts=conflicts(reference.rules)
    new_states,new_conflicts=conflicts(deterministic.parser.rules)
    if new_conflicts:
        raise AssertionError("derived deterministic grammar still has LR conflicts")
    differential=DifferentialParser(reference,deterministic)
    samples=[]
    docs=documentation_examples()
    samples.extend(("documentation",source,True) for source in docs)
    samples.extend(("example",read_source(f),True) for f in sorted((ROOT/"examples").glob("*.lang")))
    fixtures=json.loads((HERE/"cases.json").read_text())
    for valid,key in ((True,"valid"),(False,"invalid")):
        samples.extend((f"fixture:{case['id']}",case["source"],valid) for case in fixtures[key])
    for context,template,can_propagate in STRESS_CONTEXTS:
        for expression,expr,rule in EXPRESSIONS:
            expected=can_propagate if rule=="context" else True
            for layout,prefix in LAYOUTS:
                samples.append((f"scope:{context}:{expression}:{layout}",prefix+template.replace("<EXPR>",expr),expected))
    for name,type_source in TYPES:
        for context,template in TYPE_CONTEXTS:
            samples.append((f"type:{name}:{context}",template.replace("<TYPE>",type_source),True))
    for target,template,allowed in TARGETS:
        for kind,attr in ATTRIBUTES:
            samples.append((f"attribute:{target}:{kind}",template.replace("<ATTR>",attr),kind in allowed))
    ergonomic_pairs=json.loads((HERE/"ergonomics-cases.json").read_text())["cases"]
    for pair in ergonomic_pairs:
        samples.append((f"ergonomics:{pair['id']}:before",pair["before"],True))
        samples.append((f"ergonomics:{pair['id']}:after",pair["after"],True))
    generated=prefix_cases()
    samples.extend(generated)
    operators=operator_cases()
    depth=depth_cases()
    samples.extend(operators)
    samples.extend(depth)
    # Neutral layout variation on all standalone positive sources exercises
    # the classifier after logical layout, including multiline literals.
    for source in docs+[c["source"] for c in fixtures["valid"]]:
        tree=parse_source(source,reference)
        samples.append(("layout:crlf",source.replace("\n","\r\n") if "\r" not in source else source,True))
        samples.append(("layout:comments",with_interline_layout(source,tree,"comments"),True))
    failures=[]
    positive=negative=0
    for ident,source,wanted in samples:
        try:
            parse_source(source,differential)
            actual=True
            diagnostic=None
        except (LarkError,SyntaxRuleError) as exc:
            actual=False
            diagnostic=str(exc)
        except (AssertionError,RecursionError) as exc:
            failures.append(dict(id=ident,source=source,reason=str(exc)))
            continue
        if actual!=wanted or diagnostic and "ambiguous grammar" in diagnostic:
            failures.append(dict(id=ident,source=source,expected=wanted,actual=actual,diagnostic=diagnostic))
        elif wanted:
            positive+=1
        else:
            negative+=1
    diagnostic_checks=0
    for ident,source,marker,description in diagnostic_cases():
        normalized=normalize_for_coordinates(source)
        wanted=coordinate(normalized,normalized.index(marker))
        diagnostic_checks+=1
        try:
            parse_source(source,deterministic)
            failures.append(dict(id="deterministic_diagnostic:"+ident,reason="accepted invalid source"))
        except (LarkError,SyntaxRuleError) as exc:
            actual=(getattr(exc,"line",None),getattr(exc,"column",None))
            if actual!=wanted or description not in str(exc):
                failures.append(dict(id="deterministic_diagnostic:"+ident,expected=wanted,
                                     actual=actual,reason=str(exc)))
    measurements=benchmark(reference,deterministic) if not failures else []
    report=dict(reference_states=old_states,reference_conflicts=old_conflicts,
                deterministic_states=new_states,deterministic_conflicts=new_conflicts,
                samples=len(samples),positive=positive,negative=negative,
                targeted_prefix_cases=len(generated),operator_pair_cases=len(operators),deep_cases=len(depth),
                ergonomic_sources=2*len(ergonomic_pairs),
                diagnostic_checks=diagnostic_checks,
                raw_comparisons=differential.raw_comparisons,raw_accepted=differential.accepted,
                raw_rejected=differential.rejected,token_position_checks=differential.token_position_checks,
                failures=failures,benchmark=measurements,
                platform={"python":platform.python_version(),"machine":platform.machine(),"system":platform.system()},
                limitations=["finite differential corpus; not a proof of all-source equivalence",
                             "LALR conflict freedom is for the mechanically derived token grammar",
                             "wall-clock parse+validation of Python prototypes, not compiler or LLVM performance"])
    (HERE/"parser-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Parser: {len(old_conflicts)} original conflicts, {len(new_conflicts)} derived conflicts; "
          f"{len(samples)} differential cases, {len(failures)} failures")
    for row in measurements:
        print(f"  {row['functions']:3} functions, {row['bytes']:6} bytes: "
              f"Earley {row['median_ms']['earley']:.3f} ms, "
              f"deterministic {row['median_ms']['deterministic']:.3f} ms")
    for failure in failures[:8]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("differential parser checks failed")
