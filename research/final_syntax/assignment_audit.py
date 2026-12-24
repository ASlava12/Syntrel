"""Syntax-to-plan experiment for deterministic assignment evaluation.

The plan is an abstract sequence of required phases, not an interpreter,
MIR implementation, or proof of ownership/exception safety. A prepared
place is a logical identity; it need not be a raw machine address.
"""
import json
from dataclasses import dataclass

from lark import Tree, Token
from lark.exceptions import LarkError

from deterministic import DeterministicParser, ASSIGNMENTS
from tree_utils import equal as trees_equal
from validate import HERE, SyntaxRuleError, children, parse_source


@dataclass
class Step:
    phase: str
    operand: object = None


def assignment_plan(node):
    if node.data not in {"assignment","value_assignment"}:
        raise ValueError("expected an assignment")
    place,op,rhs=children(node)
    assert place.data=="lvalue" and op.data=="assign_op"
    spelling=str(op.children[0])
    root=next(x for x in place.children if isinstance(x,Token))
    steps=[Step("prepare_root",root)]
    for projection in children(place):
        if projection.data=="field_target":
            steps.append(Step("prepare_field",projection.children[0]))
        elif projection.data=="index_target":
            index=children(projection)[0]
            steps.extend((Step("evaluate_index",index),Step("prepare_index")))
        else:
            raise AssertionError("unknown lvalue projection")
    steps.append(Step("check_place"))
    if spelling!="=":
        steps.append(Step("read_old"))
    steps.append(Step("evaluate_rhs",rhs))
    if spelling!="=":
        steps.append(Step("apply_operator",spelling[:-1]))
    steps.append(Step("commit"))
    return steps


def render(steps,source):
    result=[]
    for step in steps:
        value=step.operand
        if isinstance(value,Tree):
            value=(str(value.data),source[value.meta.start_pos:value.meta.end_pos].rstrip())
        elif isinstance(value,Token):
            value=str(value)
        result.append((step.phase,value))
    return result


# All assignment operators receive the same value blocks, and the operator
# is always retained in the tree, even the ordinary '=' block assignment.
OPERATORS=("=","+=","-=","*=","**=","/=","//=","%=","&=","^=","|=","<<=",">>=")
FORMS=[
    ("expression","load()","comparison"),
    ("if","if ready:\n    1\nelse:\n    0","if_block"),
    ("match","match input:\n    case Some(val item):\n        item\n    case None:\n        0","match_block"),
    ("do","do:\n    val item = load()\n    item","do_block"),
    ("typed_do","do -> Int:\n    return load()","typed_do_block"),
    ("with","with val resource = open():\n    resource.read()","with_block"),
    ("with_tuple","with val (reader, writer) = open_pair():\n    transfer(reader, writer)","with_block"),
    ("unsafe","unsafe:\n    read_ptr()","unsafe_block"),
    ("comptime","comptime:\n    2 + 3","comptime_block"),
]


def cases():
    prefix="data.rows[next_row()][next_column()].amount"
    for op in OPERATORS:
        for name,rhs,kind in FORMS:
            yield op,name,prefix+" "+op+" "+rhs,kind,rhs


def expected_plan(op,rhs,kind):
    # Manually fixed from the language's evaluation contract, not the AST.
    steps=[
        ("prepare_root","data"),
        ("prepare_field","rows"),
        ("evaluate_index",("comparison","next_row()")),
        ("prepare_index",None),
        ("evaluate_index",("comparison","next_column()")),
        ("prepare_index",None),
        ("prepare_field","amount"),
        ("check_place",None),
    ]
    if op!="=":
        steps.append(("read_old",None))
    steps.append(("evaluate_rhs",(kind,rhs)))
    if op!="=":
        steps.append(("apply_operator",op[:-1]))
    steps.append(("commit",None))
    return steps


def run(reference):
    assert set(OPERATORS)==ASSIGNMENTS
    deterministic=DeterministicParser()
    engines=[("earley",reference),("deterministic",deterministic)]
    failures=[]
    plan_checks=tree_checks=0
    for op,name,source,kind,rhs in cases():
        parsed=[]
        for engine,parser in engines:
            plan_checks+=1
            try:
                tree=parse_source(source,parser)
                node=next(tree.find_data("assignment" if name=="expression" else "value_assignment"))
                actual=render(assignment_plan(node),source)
                wanted=expected_plan(op,rhs,kind)
                if actual!=wanted:
                    failures.append(dict(operator=op,form=name,engine=engine,
                                         actual=actual,expected=wanted))
                parsed.append(tree)
            except (LarkError,SyntaxRuleError,AssertionError,StopIteration) as exc:
                failures.append(dict(operator=op,form=name,engine=engine,reason=str(exc)))
        if len(parsed)==2:
            tree_checks+=1
            if not trees_equal(*parsed,positions=True):
                failures.append(dict(operator=op,form=name,reason="trees or token spans differ"))
    # No implicit read of the destination on ordinary scalar assignment.
    for engine,parser in engines:
        for source,expected in [
            ("count = load()",[("prepare_root","count"),("check_place",None),("evaluate_rhs",("comparison","load()")),("commit",None)]),
            ("count += load()",[("prepare_root","count"),("check_place",None),("read_old",None),
                               ("evaluate_rhs",("comparison","load()")),("apply_operator","+"),("commit",None)]),
        ]:
            plan_checks+=1
            node=next(parse_source(source,parser).find_data("assignment"))
            if render(assignment_plan(node),source)!=expected:
                failures.append(dict(engine=engine,source=source,reason="scalar assignment plan differs"))
    report=dict(operators=len(OPERATORS),rhs_forms=len(FORMS),plan_checks=plan_checks,
                differential_tree_checks=tree_checks,failures=failures,
                limitations=["abstract ordered phases and retained operands, not executed programs",
                             "place stability, access, cleanup and abrupt edges require HIR/MIR"])
    (HERE/"assignment-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Assignment: {plan_checks} exact plans, {tree_checks} equivalent trees, {len(failures)} failures")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("assignment phase/operand contract")
