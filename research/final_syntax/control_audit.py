"""Verify actual syntactic jump destinations, not merely accepted contexts.

Each expected destination is manually specified from the source's explicit
boundary/loop opening. This is a reference control-flow contract, not HIR or
a runtime execution test.
"""
import json
from validate import HERE, ROOT, parse_source, read_source, children, SyntaxRuleError
from tree_utils import equal as trees_equal
from deterministic import DeterministicParser

# operation kind, occurrence line, marker, target kind, target line, marker
CASES=[
    ("specialization_local_lambda_and_call", """function run() -> Result[Int, Error]:
    return convert::[comptime(apply(() => Ok(check()?), 1))](load()? + 1)""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?),","lambda_expr",2,"() =>"),
        ("propagate_error",2,"? +","function_definition",1,"function"),
    ]),
    ("specialization_pipe_local_lambda_and_stage", """function run() -> Result[Int, Error]:
    return input |> convert::[comptime(apply(() => Ok(check()?), 1))]? # end""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?),","lambda_expr",2,"() =>"),
        ("propagate_error",2,"? #","function_definition",1,"function"),
    ]),
    ("contract_local_lambda_targets", """function run(input: Int):
    requires valid(() => Ok(check(input)?))
    ensures valid(() => Ok(check(result)?))
    return input""", [
        ("propagate_error",2,"?","lambda_expr",2,"() =>"),
        ("propagate_error",3,"?","lambda_expr",3,"() =>"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("where_local_lambda_target", "distinct type Positive = Int where valid(() => Ok(check(value)?))", [
        ("propagate_error",1,"?","lambda_expr",1,"() =>"),
    ]),
    ("match_alternative_guard_single_target", """function run() -> Result[Text, Error]:
    return match input:
        case A(val item) | B(val item) if allowed(item)?:
            Ok(render(item))
        case _:
            Ok("fallback")""", [
        ("value_return",2,"return","function_definition",1,"function"),
        ("propagate_error",3,"?","function_definition",1,"function"),
    ]),
    ("signed_conversion_propagation", """function run() -> Result[Int, Error]:
    return Ok(-load()? as Int[8])""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?","function_definition",1,"function"),
    ]),
    ("power_conversion_propagation", """function run() -> Result[Int, Error]:
    return Ok(load_base()? ** -load_exponent()? as Float[64])""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"? **","function_definition",1,"function"),
        ("propagate_error",2,"? as","function_definition",1,"function"),
    ]),
    ("pipe_predicate_result_inside", """function run() -> Result[Bool, Error]:
    return Ok(ready and (flag |> check?))""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?","function_definition",1,"function"),
    ]),
    ("pipe_predicate_result_outside", """function run() -> Result[Bool, Error]:
    return Ok((ready and flag) |> check?)""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?","function_definition",1,"function"),
    ]),
    ("pipe_predicate_result_local_lambda", """function run() -> Result[Bool, Error]:
    return Ok(flag |> ((item) => Ok(ready and (item |> check?)))? )""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?)))","lambda_expr",2,"(item) =>"),
        ("propagate_error",2,"? )","function_definition",1,"function"),
    ]),
    ("assert_condition", """function run() -> Result[Unit, Error]:
    assert ready()?
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("return_simple",3,"return","function_definition",1,"function"),
    ]),
    ("assert_condition_with_message", """function run() -> Result[Unit, Error]:
    assert ready()?, f"state: {state}"
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("return_simple",3,"return","function_definition",1,"function"),
    ]),
    ("assert_message_local_lambda", """function run() -> Result[Unit, Error]:
    assert ready()?, explain(() => Ok(load()?))
    return Ok(())""", [
        ("propagate_error",2,"?,","function_definition",1,"function"),
        ("propagate_error",2,"?)","lambda_expr",2,"() =>"),
        ("return_simple",3,"return","function_definition",1,"function"),
    ]),
    ("assert_message_nested_field_lambda", '''function run():
    assert valid, f"{explain(() => Ok(load()?))}"''', [
        ("propagate_error",2,"?","lambda_expr",2,"() =>"),
    ]),
    ("assert_typed_do_condition", """val outcome = do -> Result[Unit, Error]:
    assert ready()?, explain(state)
    Ok(())""", [
        ("propagate_error",2,"?","typed_do_block",1,"do"),
    ]),
    ("assert_script_condition", 'assert ready()?, "not ready"', [
        ("propagate_error",1,"?","implicit_script",1,"assert"),
    ]),
    ("assert_deferred_message_lambda", """function run():
    defer:
        assert valid, explain(() => Ok(load()?))""", [
        ("propagate_error",3,"?","lambda_expr",3,"() =>"),
    ]),
    ("map_key_value_propagation", """function build() -> Result[Map[Text, Int], Error]:
    val data = {
        load_key()?:
            load_value()?,
    }
    return Ok(data)""", [
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("propagate_error",4,"?","function_definition",1,"function"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("ignored_typed_local", """function refresh():
    ignore do -> Result[Unit, Error]:
        if failed:
            return Err(error)
        update()?
        Ok(())
    return ()""", [
        ("return_simple",4,"return","typed_do_block",2,"do"),
        ("propagate_error",5,"?","typed_do_block",2,"do"),
        ("return_simple",7,"return","function_definition",1,"function"),
    ]),
    ("ignored_plain_outer", """function refresh() -> Result[Unit, Error]:
    ignore do:
        update()?
        Ok(())
    return Ok(())""", [
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("return_simple",5,"return","function_definition",1,"function"),
    ]),
    ("ignored_if_outer", """function refresh() -> Result[Unit, Error]:
    ignore if ready:
        load()?
    else:
        fallback()?
    return Ok(())""", [
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("propagate_error",5,"?","function_definition",1,"function"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("ignored_with_outer", """function refresh() -> Result[Unit, Error]:
    ignore with val resource = acquire()?:
        resource.read()?
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("ignored_loop_exit", """function refresh():
    while ready:
        ignore do:
            if skip():
                continue
            if abort():
                break
            load()""", [
        ("continue_statement",5,"continue","while_block",2,"while"),
        ("break_statement",7,"break","while_block",2,"while"),
    ]),
    ("ignored_local_in_defer", """function refresh():
    defer:
        ignore do -> Result[Unit, Error]:
            update()?
            Ok(())
    return ()""", [
        ("propagate_error",4,"?","typed_do_block",3,"do"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("ignored_local_in_comptime", """ignore comptime:
    do -> Result[Int, Error]:
        Ok(load()?)""", [
        ("propagate_error",3,"?","typed_do_block",2,"do"),
    ]),
    ("ignored_script", """# script
ignore do:
    load()?""", [
        ("propagate_error",3,"?","implicit_script",1,"#"),
    ]),
    ("ignored_interpolation", '''function refresh():
    ignore do -> Result[Text, Error]:
        Ok(f"{load()?}")''', [
        ("propagate_error",3,"?","typed_do_block",2,"do"),
    ]),
    ("resource_tuple_propagation", """function run() -> Result[Unit, Error]:
    with val (reader, writer) = acquire()?:
        transfer(reader, writer)?
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("resource_tuple_local_return", """function run() -> Result[Unit, Error]:
    val outcome = do -> Result[Unit, Error]:
        with val (reader, writer) = acquire()?:
            return transfer(reader, writer)
    return outcome""", [
        ("propagate_error",3,"?","typed_do_block",2,"do"),
        ("return_simple",4,"return","typed_do_block",2,"do"),
        ("return_simple",5,"return","function_definition",1,"function"),
    ]),
    ("resource_tuple_loop_exit", """while running:
    with val (reader, writer) = acquire():
        if skip(reader):
            continue
        if done(writer):
            break""", [
        ("continue_statement",4,"continue","while_block",1,"while"),
        ("break_statement",6,"break","while_block",1,"while"),
    ]),
    ("pipe_lambda_inner_outer_propagation", """function run() -> Result[Output, Error]:
    return Ok((
        source
        |> (
            (x) => Ok(convert(x)?)
        )?
    ))""", [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",5,"?","lambda_expr",5,"(x) =>"),
        ("propagate_error",6,"?","function_definition",1,"function"),
    ]),
    ("pipe_lambda_local_result_boundary", """val outcome = do -> Result[Output, Error]:
    Ok(data |> ((x) => convert(x))?)""", [
        ("propagate_error",2,"?","typed_do_block",1,"do"),
    ]),
    ("pipe_lambda_in_defer", """function f():
    defer:
        val outcome = data |> ((x) => Ok(convert(x)?))
        ignore outcome""", [
        ("propagate_error",3,"?","lambda_expr",3,"(x) =>"),
    ]),
    ("pipe_lambda_returned_lambda", """val callback = data |> ((x) => (y) => Ok(load(x, y)?))""", [
        ("propagate_error",1,"?","lambda_expr",1,"(y) =>"),
    ]),
    ("pipe_lambda_interpolation", '''function f() -> Result[Text, Error]:
    return Ok(f"{data |> ((x) => convert(x))?}")''', [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?","function_definition",1,"function"),
    ]),
    ("pipeline_modes_and_boundaries", """function run() -> Result[Unit, Error]:
    val outcome = do -> Result[Output, Error]:
        Ok(source |> take transform?)
    ignore outcome
    val converted = source |> borrow inspect?
    return Ok(())""", [
        ("propagate_error",3,"?","typed_do_block",2,"do"),
        ("propagate_error",5,"?","function_definition",1,"function"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("pipeline_mode_interpolation", '''function run() -> Result[Text, Error]:
    return Ok(f"{source |> take convert?}")''', [
        ("return_simple",2,"return","function_definition",1,"function"),
        ("propagate_error",2,"?","function_definition",1,"function"),
    ]),
    ("assignment_propagation", """function f() -> Result[Unit, Error]:
    values[index()?] += do:
        load()?
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("assignment_local_result", """function f() -> Result[Unit, Error]:
    values[index()?] = do -> Result[Int, Error]:
        return Ok(load()?)
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("return_simple",3,"return","typed_do_block",2,"do"),
        ("propagate_error",3,"?","typed_do_block",2,"do"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("assignment_loop_exit", """function f() -> Result[Unit, Error]:
    while ready:
        values[index()] += do:
            if skip():
                continue
            if abort():
                break
            load()?
    return Ok(())""", [
        ("continue_statement",5,"continue","while_block",2,"while"),
        ("break_statement",7,"break","while_block",2,"while"),
        ("propagate_error",8,"?","function_definition",1,"function"),
        ("return_simple",9,"return","function_definition",1,"function"),
    ]),
    ("assignment_return_outer", """function f() -> Result[Unit, Error]:
    data[i()] += do:
        if failed:
            return Err(error)
        1
    return Ok(())""", [
        ("return_simple",4,"return","function_definition",1,"function"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("task_scope_value_early_result", """function load_pair() -> Result[(Text, Text), Error]:
    val (a, b) = with val group = tasks.scope():
        val left = group.spawn(() => load_first())
        val right = group.spawn(() => load_second())
        (group.join(left)?, group.join(right)?)
    return Ok((a, b))""", [
        ("propagate_error",5,"?,","function_definition",1,"function"),
        ("propagate_error",5,"?)","function_definition",1,"function"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("assignment_with_cleanup", """function f() -> Result[Unit, Error]:
    data[i()] = with val file = open()?:
        file.read()?
    return Ok(())""", [
        ("propagate_error",2,"?","function_definition",1,"function"),
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("return_simple",4,"return","function_definition",1,"function"),
    ]),
    ("plain_vs_typed", """function process():
    val ordinary = do:
        load()?
    val outcome = do -> Result[Int, Error]:
        val input = load()?
        return Ok(input)
    val after = load()?
    return ()""", [
        ("propagate_error",3,"?","function_definition",1,"function"),
        ("propagate_error",5,"?","typed_do_block",4,"do"),
        ("return_simple",6,"return","typed_do_block",4,"do"),
        ("propagate_error",7,"?","function_definition",1,"function"),
        ("return_simple",8,"return","function_definition",1,"function"),
    ]),
    ("nested_typed", """val outer = do -> Result[Int, OuterError]:
    val first = load()?
    val inner = do -> Result[Int, InnerError]:
        Ok(load()?)
    val second = load()?
    Ok(first + second)""", [
        ("propagate_error",2,"?","typed_do_block",1,"do"),
        ("propagate_error",4,"?","typed_do_block",3,"do"),
        ("propagate_error",5,"?","typed_do_block",1,"do"),
    ]),
    ("function_and_lambda", """val outcome = do -> Result[Int, Error]:
    function inner() -> Result[Int, Error]:
        return Ok(load()?)
    val callback = () => load()?
    Ok(inner()?)""", [
        ("return_simple",3,"return","function_definition",2,"function"),
        ("propagate_error",3,"?","function_definition",2,"function"),
        ("propagate_error",4,"?","lambda_expr",4,"() =>"),
        ("propagate_error",5,"?","typed_do_block",1,"do"),
    ]),
    ("loop_boundaries", """for item in values:
    do:
        continue
    val local = do -> Unit:
        while ready:
            break
        ()
    break""", [
        ("continue_statement",3,"continue","for_block",1,"for"),
        ("break_statement",6,"break","while_block",5,"while"),
        ("break_statement",8,"break","for_block",1,"for"),
    ]),
    ("local_return_in_defer", """function f():
    defer:
        val local = do -> Result[Int, Error]:
            return Ok(load()?)
        ignore local
    return ()""", [
        ("return_simple",4,"return","typed_do_block",3,"do"),
        ("propagate_error",4,"?","typed_do_block",3,"do"),
        ("return_simple",6,"return","function_definition",1,"function"),
    ]),
    ("local_comptime", """function f():
    comptime:
        val local = do -> Result[Int, Error]:
            return Ok(load()?)
    return ()""", [
        ("return_simple",4,"return","typed_do_block",3,"do"),
        ("propagate_error",4,"?","typed_do_block",3,"do"),
        ("return_simple",5,"return","function_definition",1,"function"),
    ]),
    ("entry_initializer", """val outcome = do -> Result[Int, Error]:
    Ok(load()?)
@entry
function start():
    return ()""", [
        ("propagate_error",2,"?","typed_do_block",1,"do"),
        ("return_simple",5,"return","function_definition",4,"function"),
    ]),
    ("interpolation_boundary", '''function f():
    val local = do -> Result[Text, Error]:
        Ok(f"{load()?}")
    val text = f"{() => load()?}"
    return ()''', [
        ("propagate_error",3,"?","typed_do_block",2,"do"),
        ("propagate_error",4,"?","lambda_expr",4,"() =>"),
        ("return_simple",5,"return","function_definition",1,"function"),
    ]),
    ("nested_interpolation", '''val local = do -> Result[Text, Error]:
    Ok(f"""{f"{load()?}"}""")''', [
        ("propagate_error",2,"?","typed_do_block",1,"do"),
    ]),
    ("return_typed_do", """function f() -> Result[Int, Error]:
    return do -> Result[Int, Error]:
        return Ok(load()?)""", [
        ("value_return",2,"return","function_definition",1,"function"),
        ("return_simple",3,"return","typed_do_block",2,"do"),
        ("propagate_error",3,"?","typed_do_block",2,"do"),
    ]),
    ("implicit_script", """# comment
val value = do:
    load()?""", [
        ("propagate_error",3,"?","implicit_script",1,"#"),
    ]),
    ("with_and_unsafe", """val outcome = do -> Result[Int, Error]:
    with resource:
        unsafe:
            return Ok(load()?)""", [
        ("return_simple",4,"return","typed_do_block",1,"do"),
        ("propagate_error",4,"?","typed_do_block",1,"do"),
    ]),
]


def expected_targets(source,expectations):
    lines=source.splitlines()
    return [dict(operation=kind,line=line,column=lines[line-1].index(marker)+1,
                 target_kind=target,target_line=target_line,
                 target_column=lines[target_line-1].index(target_marker)+1)
            for kind,line,marker,target,target_line,target_marker in expectations]


# A failure message cannot choose an enclosing Result exit, even through
# an interpolation or pipeline. Annotate the actual forbidden '?' rather
# than relying on acceptance or an arbitrary diagnostic.
ASSERT_REJECTIONS=[
    "assert false, load_message()⟦?",
    "assert ready()?, load_message()⟦?",
    'assert false, f"{load_message()⟦?}"',
    'assert false, f"😀 {f"{load_message()⟦?}"}"',
    "assert false, (load_message()⟦?)",
    "assert false, format(load_message()⟦?)",
    "assert false, source |> build_message⟦?",
    "assert false, source |> ((input) => build_message(input))⟦?",
    "assert false, explain(() => Ok(load()?))⟦?",
    "function run() -> Result[Unit, Error]:\n    assert false, load_message()⟦?\n    return Ok(())",
    "val outcome = do -> Result[Unit, Error]:\n    assert false, load_message()⟦?\n    Ok(())",
    "while ready:\n    assert false, load_message()⟦?",
    "function run():\n    defer:\n        assert false, load_message()⟦?",
    "@entry\nfunction run() -> Result[Unit, Error]:\n    assert false, load_message()⟦?\n    return Ok(())",
]


def assert_rejections(engines,failures):
    checks=0
    for marked in ASSERT_REJECTIONS:
        before,after=marked.split("⟦")
        line=before.count("\n")+1
        column=len(before.rsplit("\n",1)[-1])+1
        source=before+after
        for engine,parser in engines:
            checks+=1
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if (exc.line,exc.column)!=(line,column) or "assert diagnostic message cannot propagate Result" not in exc.message:
                    failures.append(dict(source=source,engine=engine,reason="incorrect assertion diagnostic",
                                         actual=str(exc),expected=[line,column]))
                if exc.continuation is not None:
                    failures.append(dict(source=source,engine=engine,reason="assertion marked as continuable"))
            else:
                failures.append(dict(source=source,engine=engine,reason="assert message exposed an outer propagation target"))
    return checks


def ignore_forms(engines,failures):
    from assignment_audit import FORMS
    checks=0
    for ident,rhs,kind in FORMS[1:]:
        suffix=rhs.replace("\n","\n    ")
        for engine,parser in engines:
            ignored=parse_source("function run():\n    ignore "+suffix,parser)
            assigned=parse_source("function run():\n    val outcome = "+suffix,parser)
            returned=parse_source("function run():\n    return "+suffix,parser)
            nodes=[next(tree.find_data(node)) for tree,node in
                   ((ignored,"value_ignore"),(assigned,"value_binding"),(returned,"value_return"))]
            bodies=[children(node)[-1] for node in nodes]
            checks+=1
            if (any(body.data!=kind for body in bodies) or not trees_equal(bodies[0],bodies[1])
                    or not trees_equal(bodies[0],bodies[2])):
                failures.append(dict(id=ident,engine=engine,reason="value block differs by consumer"))
            if any(entry["name"]=="outcome" for entry in ignored.meta.binding_scope["declarations"]):
                failures.append(dict(id=ident,engine=engine,reason="ignore introduced a hidden binding"))
    return checks

def run(reference):
    deterministic=DeterministicParser()
    failures=[]
    destinations=0
    cases=CASES+[
        ("batch_sum_program",read_source(ROOT/"examples/batch_sum.lang"),[
            ("return_simple",19,"return","function_definition",16,"function"),
            ("return_simple",29,"return","typed_do_block",27,"do"),
            ("propagate_error",36,"?","typed_do_block",27,"do"),
            ("return_simple",49,"return","function_definition",16,"function"),
        ]),
    ]
    for ident,source,expectations in cases:
        expected=expected_targets(source,expectations)
        destinations+=len(expected)
        for name,parser in [("earley",reference),("deterministic",deterministic)]:
            actual=parse_source(source,parser).meta.control_targets
            if expected!=actual:
                failures.append(dict(id=ident,engine=name,expected=expected,actual=actual))
    form_checks=ignore_forms([("earley",reference),("deterministic",deterministic)],failures)
    assertion_checks=assert_rejections([("earley",reference),("deterministic",deterministic)],failures)
    report=dict(cases=len(cases),destination_checks=destinations*2,ignore_value_block_checks=form_checks,failures=failures,
                assert_message_rejection_checks=assertion_checks,
                limitations=["syntactic return/propagation/loop targets; not result type, effects, cleanup or runtime"])
    (HERE/"control-results.json").write_text(json.dumps(report,ensure_ascii=True,indent=2)+"\n")
    print(f"Control: {len(cases)} cases, {destinations*2} exact destinations, {form_checks} ignored-block shape checks, "
          f"{assertion_checks} assertion message rejection checks, {len(failures)} failures")
    for failure in failures[:8]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("syntactic control target mismatch")
