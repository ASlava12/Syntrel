"""Check stage ownership roles and syntax-level call preparation.

Plans preserve the injected argument, its mode, the source order of explicit
arguments, and optional propagation. They are not HIR ownership checks or
runtime execution (inout's writable-place obligation remains semantic).
"""
import json

from lark import Token
from lark.exceptions import LarkError

from deterministic import DeterministicParser
from tree_utils import equal as trees_equal
from validate import HERE, SyntaxRuleError, children, names, parse_source


MODES=("", "borrow", "inout", "take", "share")
INPUTS=("source", "create()", "values[index()]")
# source, qualified callable path, specialization, explicit arguments, postfix ?
STAGES=[
    ("{mode}convert","convert",None,[],False,0,None),
    ("{mode}lib.convert","lib.convert",None,[],False,0,None),
    ("{mode}lib.convert::[Output, 16]","lib.convert","::[Output, 16]",[],False,0,None),
    ("convert(extra, {mode}it, flag = true)","convert",None,
     [(None,None,"extra"),("flag",None,"true")],False,1,None),
    ("receiver.convert(take extra, state = inout state, input = {mode}it, config = borrow config)",
     "receiver.convert",None,[(None,"take","extra"),("state","inout","state"),
                              ("config","borrow","config")],False,2,"input"),
    ("{mode}convert?","convert",None,[],True,0,None),
]


def mode_of(node):
    modes=children(node,"mode")
    return str(modes[0].children[0]) if modes else None


def source_of(node,source):
    return source[node.meta.start_pos:node.meta.end_pos]


def explicit_arguments(call,source):
    groups=children(call,"arguments")
    if not groups:
        return []
    result=[]
    for arg in children(groups[0],"argument"):
        label=arg.children[0]
        label=str(label) if isinstance(label,Token) and label.type=="NAME" else None
        result.append((label,mode_of(arg),source_of(children(arg)[-1],source)))
    return result


def describe(stage,source):
    lambdas=children(stage,"lambda_expr")
    if lambdas:
        adapter=lambdas[0]
        params=children(adapter,"lambda_params")[0]
        binders=names(params)
        return dict(injected_mode=mode_of(stage),lambda_source=source_of(adapter,source),
                    parameter=binders[0] if binders else None,explicit_arguments=[],input_position=0,input_label=None,
                    propagate=bool(children(stage,"propagate_error")))
    callee=children(stage,"qualified_name")[0]
    specialized=children(stage,"specialization")
    calls=children(stage,"call_args")
    args=explicit_arguments(calls[0],source) if calls else []
    mode=mode_of(stage)
    index=0
    label=None
    if calls:
        positions=[i for i,(_,_,expr) in enumerate(args) if expr=="it"]
        assert len(positions)==1
        index=positions[0]
        label,mode,_=args.pop(index)
    return dict(injected_mode=mode,callee=".".join(names(callee)),
                specialization=source_of(specialized[0],source) if specialized else None,
                explicit_arguments=args,input_position=index,input_label=label,
                propagate=bool(children(stage,"propagate_error")))


def prepare_plan(pipeline,source):
    nodes=children(pipeline)
    steps=[("evaluate_input",source_of(nodes[0],source))]
    for stage in nodes[1:]:
        info=describe(stage,source)
        steps.append(("prepare_injected",info["injected_mode"],info["input_position"],info["input_label"]))
        if "lambda_source" in info:
            # Closure construction/capture preparation follows input
            # preparation; the body is executed only by invoke.
            steps.append(("prepare_lambda",info["lambda_source"],info["parameter"]))
        else:
            steps.append(("resolve_callable",info["callee"],info["specialization"]))
        steps.extend(("evaluate_argument",label,mode,expression)
                     for label,mode,expression in info["explicit_arguments"])
        steps.append(("invoke",))
        if info["propagate"]:
            steps.append(("propagate_result",))
    return steps


def outer_pipeline(tree):
    return min(tree.find_data("pipeline"),key=lambda node:node.meta.start_pos)


# Full grouped lambda text is separate from the stage-level postfix ?.
# Parameter None denotes an explicit discard, never a placeholder.
LAMBDA_FORMS=[
    ("x => process(config, x)","x",False),
    ("(x) => process(config, x)","x",False),
    ("(pair) => process(pair[1], pair[0])","pair",False),
    ("(x) => process(first = config, second = x)","x",False),
    ("captures [borrow config] (x) => process(config, x)","x",False),
    ("(_) => constant()",None,False),
    ("(x,) => convert(x)","x",True),
    ("(x) => Ok(convert(x)?)","x",False),
    ("(x) => x |> transform","x",False),
]


def predicate_boundary_audit(engines,failures):
    # All logical/comparison operators that can produce the left input of
    # a pipeline. The two explicit groupings must describe different
    # control/data relationships, not merely parse successfully.
    predicates=[("ready "+op+" flag",kind,"ready "+op+" ({})")
                for op,kind in [("and","logical_and"),("or","logical_or"),
                                *((op,"comparison") for op in ("==","!=","<","<=",">",">=","in","not in"))]]
    predicates.append(("not flag","logical_not","not ({})"))
    contexts=["val result = {}","val result = ({})",
              "function run():\n    return {}","if {}:\n    pass"]
    stages=["audit","audit?","audit(config, take it)",
            "lib.audit::[Bool](it, config)","(value => value)"]
    checks=distinctions=0
    for engine,parser in engines:
        for predicate,kind,right in predicates:
            for stage in stages:
                for context in contexts:
                    raw=context.format(predicate+" |> "+stage)
                    checks+=1
                    try:
                        parse_source(raw,parser)
                    except SyntaxRuleError as exc:
                        if "parenthesize logical or comparison expression at the pipeline boundary" not in exc.message:
                            failures.append(dict(engine=engine,source=raw,reason="wrong boundary rejection",actual=str(exc)))
                    else:
                        failures.append(dict(engine=engine,source=raw,reason="ungrouped predicate input accepted"))
                    sources=[context.format("("+predicate+") |> "+stage),
                             context.format(right.format("flag |> "+stage))]
                    parsed=[]
                    for predicate_inside,source in zip((True,False),sources):
                        checks+=1
                        try:
                            tree=parse_source(source,parser)
                            pipe=next(tree.find_data("pipeline"))
                            input_node=children(pipe)[0]
                            op=next(n for n in tree.find_data(kind)
                                    if kind!="comparison" or children(n,"comparison_op"))
                            if predicate_inside:
                                same=any(n is op for n in input_node.iter_subtrees())
                                expected_input="("+predicate+")"
                            else:
                                same=any(n is pipe for n in op.iter_subtrees())
                                expected_input="flag"
                            if not same or source_of(input_node,source)!=expected_input:
                                failures.append(dict(engine=engine,source=source,reason="grouping assigned to wrong operator boundary",
                                                     input=source_of(input_node,source),expected_input=expected_input))
                            parsed.append(tree)
                        except (LarkError,SyntaxRuleError,StopIteration) as exc:
                            failures.append(dict(engine=engine,source=source,reason="explicit grouping rejected",actual=str(exc)))
                    if len(parsed)==2:
                        distinctions+=1
                        if trees_equal(*parsed):
                            failures.append(dict(engine=engine,sources=sources,reason="operator groupings collapsed"))
        # The grammar already prohibits a bare operator immediately after
        # a stage. Check its source-language guidance on every such operator.
        for op in ("and","or","==","!=","<","<=",">",">=","in","not in"):
            source=f"val result = flag |> audit {op} ready"
            checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if (exc.column!=source.index(op,len("val result = flag |> audit"))+1
                        or "parenthesize the pipeline" not in exc.message):
                    failures.append(dict(engine=engine,source=source,reason="right boundary diagnostic",actual=str(exc)))
            else:
                failures.append(dict(engine=engine,source=source,reason="ungrouped pipeline operand accepted"))
            parse_source(f"val result = (flag |> audit) {op} ready",parser)
            checks+=1
        # Preserve ordinary composition that cannot move a Boolean operation
        # across a stage boundary.
        for expression in ("amount + extra |> format","mask & flags |> audit",
                           "call(ready and flag) |> audit","call(value > limit) |> audit",
                           "value |> ((x) => ready and x)",
                           "value |> ((x) => ready and (x |> check))",
                           "value |> audit(it, flag = ready and flag)",
                           "value |> audit(it, flag = value > limit)",
                           "ready and (flag |> audit)",
                           "(ready and flag) |> audit |> finish"):
            parse_source("val result = "+expression,parser)
            checks+=1
    return checks,distinctions


def run(reference):
    engines=[("earley",reference),("deterministic",DeterministicParser())]
    failures=[]
    matrix=tree_checks=call_checks=chain_checks=default_checks=0
    for input_source in INPUTS:
        for mode in MODES:
            prefix=(mode+" ") if mode else ""
            for stage_source,callee,specialization,args,propagate,input_pos,input_label in STAGES:
                source=f"val result = {input_source} |> {stage_source.format(mode=prefix)}"
                wanted=[("evaluate_input",input_source),("prepare_injected",mode or None,input_pos,input_label),
                        ("resolve_callable",callee,specialization)]
                wanted.extend(("evaluate_argument",label,arg_mode,expr) for label,arg_mode,expr in args)
                wanted.append(("invoke",))
                if propagate:
                    wanted.append(("propagate_result",))
                parsed=[]
                for engine,parser in engines:
                    matrix+=1
                    try:
                        tree=parse_source(source,parser)
                        pipeline=next(tree.find_data("pipeline"))
                        actual=prepare_plan(pipeline,source)
                        if actual!=wanted:
                            failures.append(dict(source=source,engine=engine,actual=actual,expected=wanted))
                        parsed.append(tree)
                    except (LarkError,SyntaxRuleError,AssertionError,StopIteration) as exc:
                        failures.append(dict(source=source,engine=engine,reason=str(exc)))
                if len(parsed)==2:
                    tree_checks+=1
                    if not trees_equal(*parsed,positions=True):
                        failures.append(dict(source=source,reason="trees or spans differ"))

    # Check the first parameter mode is identical to an ordinary call's
    # corresponding mode, not a mode on the receiver or on its result.
    for mode in MODES:
        prefix=(mode+" ") if mode else ""
        piped=f"val result = source |> convert(take extra, {prefix}it, flag = true)"
        direct=f"val result = convert(take extra, {prefix}source, flag = true)"
        for engine,parser in engines:
            call_checks+=1
            stage=next(parse_source(piped,parser).find_data("pipe_stage"))
            ordinary=next(parse_source(direct,parser).find_data("call_args"))
            actual=explicit_arguments(ordinary,direct)
            info=describe(stage,piped)
            wanted=info["explicit_arguments"].copy()
            wanted.insert(info["input_position"],(info["input_label"],info["injected_mode"],"source"))
            if actual!=wanted:
                failures.append(dict(engine=engine,source=piped,direct=direct,actual=actual,expected=wanted))

    source="""val outcome = (
    create()
    |> take convert?
    |> inspect(borrow it, flag = true)
    |> share publish
)"""
    wanted=[("evaluate_input","create()"),
            ("prepare_injected","take",0,None),("resolve_callable","convert",None),("invoke",),("propagate_result",),
            ("prepare_injected","borrow",0,None),("resolve_callable","inspect",None),
            ("evaluate_argument","flag",None,"true"),("invoke",),
            ("prepare_injected","share",0,None),("resolve_callable","publish",None),("invoke",)]
    for engine,parser in engines:
        chain_checks+=1
        pipeline=next(parse_source(source,parser).find_data("pipeline"))
        actual=prepare_plan(pipeline,source)
        if actual!=wanted:
            failures.append(dict(engine=engine,source=source,actual=actual,expected=wanted))

    defaults=[
        ("function f(inout item: Int = 0):\n    pass",1,12),
        ("interface Service:\n    function f(inout item: Int = 0)",2,16),
        ("extend Item:\n    function f(inout item: Int = 0):\n        pass",2,16),
        ("function f(inout _: Int = 0):\n    pass",1,12),
    ]
    for source,line,column in defaults:
        for engine,parser in engines:
            default_checks+=1
            try:
                parse_source(source,parser)
                failures.append(dict(engine=engine,source=source,reason="accepted default inout parameter"))
            except SyntaxRuleError as exc:
                if (exc.line,exc.column)!=(line,column) or "inout parameter requires" not in str(exc):
                    failures.append(dict(engine=engine,source=source,actual=str(exc),
                                         expected=[line,column]))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source,reason=str(exc)))

    lambda_checks=lambda_tree_checks=arity_checks=boundary_checks=0
    for input_source in ("source","create()","divide(17, 5)"):
        for mode in MODES:
            prefix=(mode+" ") if mode else ""
            for adapter,parameter,outer_error in LAMBDA_FORMS:
                stage=f"({adapter})"+("?" if outer_error else "")
                source=f"val outcome = {input_source} |> {prefix}{stage}"
                expected=[("evaluate_input",input_source),("prepare_injected",mode or None,0,None),
                          ("prepare_lambda",adapter,parameter),("invoke",)]
                if outer_error:
                    expected.append(("propagate_result",))
                parsed=[]
                for engine,parser in engines:
                    lambda_checks+=1
                    try:
                        tree=parse_source(source,parser)
                        actual=prepare_plan(outer_pipeline(tree),source)
                        if actual!=expected:
                            failures.append(dict(engine=engine,source=source,actual=actual,expected=expected))
                        parsed.append(tree)
                    except (LarkError,SyntaxRuleError,AssertionError,StopIteration,ValueError) as exc:
                        failures.append(dict(engine=engine,source=source,reason=str(exc)))
                if len(parsed)==2:
                    lambda_tree_checks+=1
                    if not trees_equal(*parsed,positions=True):
                        failures.append(dict(source=source,reason="lambda-stage trees or spans differ"))

    # A pipeline contributes exactly one value. No implicit tuple spreading,
    # automatic invocation of an arbitrary parenthesized value, or hidden slot.
    for adapter,marker in [("() => constant()","() =>"),("(x, y) => process(y, x)","x, y"),
                           ("(_, _) => constant()","_, _")]:
        source=f"val outcome = divide(17, 5) |> ({adapter})"
        wanted=source.index(marker)+1
        for engine,parser in engines:
            arity_checks+=1
            try:
                parse_source(source,parser)
                failures.append(dict(engine=engine,source=source,reason="accepted non-unary adapter"))
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=(1,wanted)
                        or "pipeline lambda must accept exactly one argument" not in str(exc)):
                    failures.append(dict(engine=engine,source=source,actual=str(exc),expected=[1,wanted]))
            except LarkError as exc:
                failures.append(dict(engine=engine,source=source,reason=str(exc)))

    source="val outcome = data |> ((x) => x |> convert) |> finish"
    expected=[("evaluate_input","data"),("prepare_injected",None,0,None),
              ("prepare_lambda","(x) => x |> convert","x"),("invoke",),
              ("prepare_injected",None,0,None),("resolve_callable","finish",None),("invoke",)]
    for engine,parser in engines:
        boundary_checks+=1
        tree=parse_source(source,parser)
        outer=outer_pipeline(tree)
        stages=children(outer,"pipe_stage")
        nested=next(children(stages[0],"lambda_expr")[0].find_data("pipeline"))
        if (prepare_plan(outer,source)!=expected or len(stages)!=2
                or len(children(nested,"pipe_stage"))!=1):
            failures.append(dict(engine=engine,source=source,reason="lambda swallowed an outside pipeline stage"))

    predicate_checks,predicate_distinctions=predicate_boundary_audit(engines,failures)
    report=dict(modes=len(MODES),stage_forms=len(STAGES),input_forms=len(INPUTS),
                matrix_checks=matrix,differential_tree_checks=tree_checks,
                ordinary_call_role_checks=call_checks,chain_checks=chain_checks,
                inout_default_checks=default_checks,lambda_forms=len(LAMBDA_FORMS),
                lambda_stage_checks=lambda_checks,lambda_tree_checks=lambda_tree_checks,
                lambda_arity_checks=arity_checks,lambda_boundary_checks=boundary_checks,
                predicate_boundary_checks=predicate_checks,predicate_tree_distinctions=predicate_distinctions,
                failures=failures,
                limitations=["syntax-level roles and call preparation, not type resolution, moves, writable places or runtime effects"])
    (HERE/"pipeline-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Pipeline: {matrix} mode/shape checks, {tree_checks} equivalent trees, "
          f"{call_checks} call-role checks, {chain_checks} chains, {default_checks} default checks")
    print(f"Pipeline lambda: {lambda_checks} stage checks, {lambda_tree_checks} equivalent trees, "
          f"{arity_checks} arity checks, {boundary_checks} boundaries, {len(failures)} total failures")
    print(f"Pipeline predicates: {predicate_checks} boundary checks, {predicate_distinctions} tree distinctions")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("pipeline argument role/ownership syntax")
