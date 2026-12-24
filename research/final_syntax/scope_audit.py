"""Lexical binding checks, separate from semantic name resolution and types."""
import json
from lark.exceptions import LarkError
from validate import HERE, parse_source, SyntaxRuleError
from deterministic import DeterministicParser
from naming import naming_audit

# (name, occurrence line, occurrence index, target line, target index,
#  target category, reference kind)
REFERENCE_CASES=[
    ("contract_header_result", """function clamp(input: Int, low: Int) -> Int:
    requires input >= low
    ensures result >= low
    return input""", [
        ("input",2,1,1,1,"parameter","read"),
        ("low",2,1,1,1,"parameter","read"),
        ("result",3,1,3,1,"contract_result","read","ensures"),
        ("low",3,1,1,1,"parameter","read"),
        ("input",4,1,1,1,"parameter","read"),
    ],0),
    ("contract_result_scope", """val result = outside
function run(input: Int):
    requires valid(result)
    ensures result > input
    val result = input
    return result
print(result)""", [
        ("result",4,1,4,1,"contract_result","read","ensures"),
        ("input",4,1,2,1,"parameter","read"),
        ("input",5,1,2,1,"parameter","read"),
        ("result",6,1,5,1,"val","read"),
        ("result",7,1,1,1,"val","read"),
    ],1),
    ("contract_result_multiple", """function run(input: Int):
    ensures result >= input
    ensures result > 0
    return input""", [
        ("result",2,1,2,1,"contract_result","read","ensures"),
        ("input",2,1,1,1,"parameter","read"),
        ("result",3,1,2,1,"contract_result","read","ensures"),
        ("input",4,1,1,1,"parameter","read"),
    ],0),
    ("contract_result_does_not_leak", """function run():
    ensures valid(result)
    return result""", [
        ("result",2,1,2,1,"contract_result","read","ensures"),
    ],0),
    ("contract_ordinary_result_parameter", """function run(result: Int):
    requires result > 0
    return result""", [
        ("result",2,1,1,1,"parameter","read"),
        ("result",3,1,1,1,"parameter","read"),
    ],0),
    ("contract_capture_header", """val limit = source
function run(input: Int):
    requires input <= limit
    ensures result <= limit
    captures [borrow limit]
    return input""", [
        ("limit",5,1,1,1,"val","capture_source"),
        ("input",3,1,2,1,"parameter","read"),
        ("limit",3,1,5,1,"capture","read"),
        ("result",4,1,4,1,"contract_result","read","ensures"),
        ("limit",4,1,5,1,"capture","read"),
        ("input",6,1,2,1,"parameter","read"),
    ],0),
    ("contract_result_lambda_shadow", """function run():
    ensures valid((result) => result)
    return value""", [
        ("result",2,2,2,1,"parameter","read"),
    ],1),
    ("contract_result_lambda_capture", """function run():
    ensures valid(captures [result] () => result)
    return value""", [
        ("result",2,1,2,1,"contract_result","capture_source","ensures"),
        ("result",2,2,2,1,"capture","read"),
    ],0),
    ("contract_interface_result", """interface Check:
    function test(first: Int) -> Bool:
        requires first > 0
        ensures result""", [
        ("first",3,1,2,1,"parameter","read"),
        ("result",4,1,4,1,"contract_result","read","ensures"),
    ],0),
    ("contract_foreign_result", """@extern("C")
function test(first: Int) -> Int:
    requires first > 0
    ensures result > first""", [
        ("first",3,1,2,1,"parameter","read"),
        ("result",4,1,4,1,"contract_result","read","ensures"),
        ("first",4,1,2,1,"parameter","read"),
    ],0),
    ("contract_method_receiver", """extend Item:
    function test(borrow self: Self):
        requires valid(self)
        ensures valid(result)
        return self""", [
        ("self",3,1,2,1,"parameter","read"),
        ("result",4,1,4,1,"contract_result","read","ensures"),
        ("self",5,1,2,1,"parameter","read"),
    ],0),
    ("contract_unicode_interpolation", 'function run(имя: Text):\r\n    ensures valid(f"😀 {имя} {result}")\r\n    return имя', [
        ("имя",2,1,1,1,"parameter","read"),
        ("result",2,1,2,1,"contract_result","read","ensures"),
        ("имя",3,1,1,1,"parameter","read"),
    ],0),
    ("contract_invariant_full_fields", """struct Item:
    low: Int
    invariant low <= high
    high: Int
    invariant valid((item) => item + low)""", [
        ("low",3,1,2,1,"field","read"),
        ("high",3,1,4,1,"field","read"),
        ("item",5,2,5,1,"parameter","read"),
        ("low",5,1,2,1,"field","read"),
    ],0),
    ("contract_where_contextual_value", """val value = source
distinct type Positive = Int where value > 0
print(value)""", [
        ("value",2,1,2,1,"constraint_value","read","where"),
        ("value",3,1,1,1,"val","read"),
    ],0),
    ("contract_where_lambda_shadow", """distinct type Positive = Int where valid((value) => value)""", [
        ("value",1,2,1,1,"parameter","read"),
    ],1),
    ("contract_type_metadata_deferred", """function run(input: Int):
    ensures valid(result as Array[Int, comptime(size(input))])
    return input""", [
        ("result",2,1,2,1,"contract_result","read","ensures"),
        ("input",3,1,1,1,"parameter","read"),
    ],0),
    ("contract_nested_result_isolation", """function outer(input: Int):
    ensures result >= input
    function inner(value: Int):
        ensures result > value
        return value
    return input""", [
        ("result",2,1,2,1,"contract_result","read","ensures"),
        ("input",2,1,1,1,"parameter","read"),
        ("result",4,1,4,1,"contract_result","read","ensures"),
        ("value",4,1,3,1,"parameter","read"),
        ("value",5,1,3,1,"parameter","read"),
        ("input",6,1,1,1,"parameter","read"),
    ],0),
    ("default_previous_parameters", """function run(first: Int, second: Int = first + 1, third: Int = second + first):
    return third""", [
        ("first",1,2,1,1,"parameter","read"),
        ("second",1,2,1,1,"parameter","read"),
        ("first",1,3,1,1,"parameter","read"),
        ("third",2,1,1,1,"parameter","read"),
    ],0),
    ("default_previous_lambda", """function run(first: Int, callback = (item) => item + first):
    return callback""", [
        ("item",1,2,1,1,"parameter","read"),
        ("first",1,2,1,1,"parameter","read"),
        ("callback",2,1,1,1,"parameter","read"),
    ],0),
    ("default_previous_capture", """function run(first: Int, callback = captures [borrow first] () => first):
    return callback""", [
        ("first",1,2,1,1,"parameter","capture_source"),
        ("first",1,3,1,2,"capture","read"),
        ("callback",2,1,1,1,"parameter","read"),
    ],0),
    ("default_previous_pipe", """function run(callback, value = input |> callback):
    return value""", [
        ("callback",1,2,1,1,"parameter","read"),
        ("value",2,1,1,1,"parameter","read"),
    ],0),
    ("default_previous_shadow", """function run(first: Int, callback = (first) => first):
    pass""", [
        ("first",1,3,1,2,"parameter","read"),
    ],1),
    ("default_later_shadow", """function run(callback = (later) => later, later = 1):
    pass""", [
        ("later",1,2,1,1,"parameter","read"),
    ],0),
    ("default_shadow_nested_capture", """function run(callback = (later) => captures [later] () => later, later = 1):
    pass""", [
        ("later",1,2,1,1,"parameter","capture_source"),
        ("later",1,3,1,2,"capture","read"),
    ],0),
    ("default_previous_field", """struct Holder:
    first: Int
    second: Int = first + 1
    third: Int = second + first""", [
        ("first",3,1,2,1,"field","read"),
        ("second",4,1,3,1,"field","read"),
        ("first",4,1,2,1,"field","read"),
    ],0),
    ("default_field_lambda", """struct Holder:
    first: Int
    callback: (Int) -> Int = (item) => item + first""", [
        ("item",3,2,3,1,"parameter","read"),
        ("first",3,1,2,1,"field","read"),
    ],0),
    ("default_interface_previous", """interface Check:
    function test(first: Int, second: Int = first)""", [
        ("first",2,2,2,1,"parameter","read"),
    ],0),
    ("default_method_receiver", """extend Holder:
    function test(borrow self: Self, value: Int = self.value):
        return value""", [
        ("self",2,2,2,1,"parameter","read"),
        ("value",3,1,2,1,"parameter","read"),
    ],0),
    ("default_unicode_interpolation", 'function run(имя: Text, text = f"😀 {имя}"):\r\n    return text', [
        ("имя",1,2,1,1,"parameter","read"),
        ("text",2,1,1,1,"parameter","read"),
    ],0),
    ("default_labels_not_value_references", """function run(item = record(later = 1), other = input.later, later = 2):
    pass""", [],0),
    ("default_outer_deferred", """val config = source
function run(value = config):
    pass""", [],0),
    ("import_dotted_tail", """import toolkit.geometry
val area = geometry.area()
toolkit.geometry.area()""", [
        ("geometry",2,1,1,1,"import_module","read"),
    ],0),
    ("import_explicit_alias", """import toolkit.geometry as geo
geo.area()
geometry.area()
toolkit.geometry.area()""", [
        ("geo",2,1,1,2,"import_module","read"),
    ],0),
    ("import_entity_alias", """from math import sin as calc, cos
val one = calc(1)
val two = 1 |> cos
sin(1)
math.cos(1)""", [
        ("calc",2,1,1,1,"import_entity","read"),
        ("cos",3,1,1,1,"import_entity","read"),
    ],0),
    ("import_visible_throughout_file", """function area():
    return geometry.area()
val n = geometry.area()
import toolkit.geometry""", [
        ("geometry",2,1,4,1,"import_module","read"),
        ("geometry",3,1,4,1,"import_module","read"),
    ],0),
    ("import_child_shadow", """import toolkit.geometry
do:
    val geometry = geometry
    use(geometry)
use(geometry)""", [
        ("geometry",3,2,1,1,"import_module","read"),
        ("geometry",4,1,3,1,"val","read"),
        ("geometry",5,1,1,1,"import_module","read"),
    ],1),
    ("import_lambda_shadow", """from math import sin
val f = (sin) => sin
sin(1)""", [
        ("sin",2,2,2,1,"parameter","read"),
        ("sin",3,1,1,1,"import_entity","read"),
    ],1),
    ("import_capture_source", """from math import sin
val f = captures [sin] (x) => sin(x)""", [
        ("sin",2,1,1,1,"import_entity","capture_source"),
        ("sin",2,2,2,1,"capture","read"),
        ("x",2,2,2,1,"parameter","read"),
    ],0),
    ("import_pattern_root", """from constants import Status
match input:
    case Status.ready:
        use(Status)""", [
        ("Status",3,1,1,1,"import_entity","pattern_path"),
        ("Status",4,1,1,1,"import_entity","read"),
    ],0),
    ("import_unicode_format", 'from math import sin as синус\r\nval text = f"😀 {синус(1)}"', [
        ("синус",2,1,1,1,"import_entity","read"),
    ],0),
    ("initializer_outer", """val value = 1
do:
    val value = value + 1
    print(value)
print(value)""", [
        ("value",3,2,1,1,"val","read"),
        ("value",4,1,3,1,"val","read"),
        ("value",5,1,1,1,"val","read"),
    ],1),
    ("loop_iterable_outer", """val item = source
for item in items(item):
    print(item)
print(item)""", [
        ("item",2,3,1,1,"val","read"),
        ("item",3,1,2,1,"loop","read"),
        ("item",4,1,1,1,"val","read"),
    ],1),
    ("resource_acquisition_outer", """val resource = source
with val resource = acquire(resource):
    use(resource)
use(resource)""", [
        ("resource",2,2,1,1,"val","read"),
        ("resource",3,1,2,1,"resource","read"),
        ("resource",4,1,1,1,"val","read"),
    ],1),
    ("pattern_guard_and_sibling", """val item = source
match value:
    case Some(val item) if valid(item):
        print(item)
    case None:
        print(item)
print(item)""", [
        ("item",3,2,3,1,"pattern","read"),
        ("item",4,1,3,1,"pattern","read"),
        ("item",6,1,1,1,"val","read"),
        ("item",7,1,1,1,"val","read"),
    ],1),
    ("typed_local_scope", """val value = 1
val outcome = do -> Int:
    val value = value + 1
    value
print(value)""", [
        ("value",3,2,1,1,"val","read"),
        ("value",4,1,3,1,"val","read"),
        ("value",5,1,1,1,"val","read"),
    ],1),
    ("assignment_not_redeclaration", """var count = 0
if ready:
    count += 1
print(count)""", [
        ("count",3,1,1,1,"var","target"),
        ("count",4,1,1,1,"var","read"),
    ],0),
    ("capture_not_accidental_shadow", """val parent = source
function f():
    captures [parent]
    return parent""", [
        ("parent",3,1,1,1,"val","capture_source"),
        ("parent",4,1,3,1,"capture","read"),
    ],0),
    ("lambda_shadow", """val value = 1
val callback = (value) => value""", [
        ("value",2,2,2,1,"parameter","read"),
    ],1),
    ("interpolation_lambda", '''val value = 1
val text = f"{(value) => value}"''', [
        ("value",2,2,2,1,"parameter","read"),
    ],1),
    ("nested_format_read", '''val value = 1
val text = f"""{f"{value}"}"""''', [
        ("value",2,1,1,1,"val","read"),
    ],0),
    ("branch_does_not_leak", """if ready:
    val local = 1
else:
    val local = 2
print(local)""", [],0),
    ("assignment_does_not_create_name", """missing = 1
print(missing)""", [],0),
    ("value_block_rhs_before_bind", """val value = 1
do:
    val value = do:
        value
    print(value)""", [
        ("value",4,1,1,1,"val","read"),
        ("value",5,1,3,1,"val","read"),
    ],1),
    ("resource_tuple_outer_acquisition", """val reader = outer_reader
val writer = outer_writer
with val (reader, writer) = acquire(reader, writer):
    use(reader, writer)
use(reader, writer)""", [
        ("reader",3,2,1,1,"val","read"),
        ("writer",3,2,2,1,"val","read"),
        ("reader",4,1,3,1,"resource","read"),
        ("writer",4,1,3,1,"resource","read"),
        ("reader",5,1,1,1,"val","read"),
        ("writer",5,1,2,1,"val","read"),
    ],2),
    ("resource_nested_tuple_discard", """val item = outer
with val ((left, _), item) = acquire(item):
    use(left, item)
use(item)""", [
        ("item",2,2,1,1,"val","read"),
        ("left",3,1,2,1,"resource","read"),
        ("item",3,1,2,1,"resource","read"),
        ("item",4,1,1,1,"val","read"),
    ],1),
    ("resource_tuple_no_leak", """with val (left, right) = acquire():
    use(left, right)
use(left, right)""", [
        ("left",2,1,1,1,"resource","read"),
        ("right",2,1,1,1,"resource","read"),
    ],0),
    ("pipe_lambda_parameter_shadow", """val pair = source
val result = pair |> ((pair) => process(pair[1], pair[0]))
print(pair)""", [
        ("pair",2,1,1,1,"val","read"),
        ("pair",2,3,2,2,"parameter","read"),
        ("pair",2,4,2,2,"parameter","read"),
        ("pair",3,1,1,1,"val","read"),
    ],1),
    ("ordinary_and_pipe_callback", """val callback = make_callback()
val input = 1
val direct = callback(input)
val chained = input |> callback""", [
        ("callback",3,1,1,1,"val","read"),
        ("input",3,1,2,1,"val","read"),
        ("input",4,1,2,1,"val","read"),
        ("callback",4,1,1,1,"val","read"),
    ],0),
    ("contextual_pipeline_hole", """val it = source
val input = 1
val callback = make_callback()
val result = input |> callback(it, (it))
use(it)""", [
        ("input",4,1,2,1,"val","read"),
        ("callback",4,1,3,1,"val","read"),
        ("it",4,2,1,1,"val","read"),
        ("it",5,1,1,1,"val","read"),
    ],0),
    ("qualified_pipe_root_not_member", """val processor = make_processor()
val transform = other
val input = source
val settings = config
val result = input |> processor.transform(take it, config = borrow settings)""", [
        ("input",5,1,3,1,"val","read"),
        ("processor",5,1,1,1,"val","read"),
        ("settings",5,1,4,1,"val","read"),
    ],0),
    ("lambda_pipe_receiver_shadow", """val processor = outer
val result = source |> ((processor) => item |> processor.convert)
use(processor)""", [
        ("processor",2,2,2,1,"parameter","read"),
        ("processor",3,1,1,1,"val","read"),
    ],1),
    ("named_capture_from_parameter", """val item = outer
function run(item):
    val callback = captures [borrow item] () => item
    return callback()""", [
        ("item",3,1,2,1,"parameter","capture_source"),
        ("item",3,2,3,1,"capture","read"),
        ("callback",4,1,3,1,"val","read"),
    ],1),
    ("nested_capture_links", """val resource = outer
function run():
    captures [share resource]
    val callback = captures [borrow resource] () => resource
    return callback()""", [
        ("resource",3,1,1,1,"val","capture_source"),
        ("resource",4,1,3,1,"capture","capture_source"),
        ("resource",4,2,4,1,"capture","read"),
        ("callback",5,1,4,1,"val","read"),
    ],0),
    ("pipe_and_capture_in_format", '''val handler = make_handler()
val input = source
val text = f"😀 {f"{input |> handler}"} {captures [handler] () => handler(input)}"''', [
        ("input",3,1,2,1,"val","read"),
        ("handler",3,1,1,1,"val","read"),
        ("handler",3,2,1,1,"val","capture_source"),
        ("handler",3,3,3,2,"capture","read"),
        ("input",3,2,2,1,"val","read"),
    ],0),
    ("pipe_specialized_chain", """val processor = factory()
val input = source
val result = (
    input
    |> processor.convert::[UInt[8]]
    |> processor.finish
)""", [
        ("input",4,1,2,1,"val","read"),
        ("processor",5,1,1,1,"val","read"),
        ("processor",6,1,1,1,"val","read"),
    ],0),
    ("pipe_lambda_capture", """val input = source
val processor = factory()
val result = input |> take (captures [borrow processor] (item) => processor.convert(item))""", [
        ("input",3,1,1,1,"val","read"),
        ("processor",3,1,2,1,"val","capture_source"),
        ("processor",3,2,3,1,"capture","read"),
        ("item",3,2,3,1,"parameter","read"),
    ],0),
    ("named_multiple_capture", """val left = source
val right = source
function run():
    captures [borrow left, share right]
    return left + right""", [
        ("left",4,1,1,1,"val","capture_source"),
        ("right",4,1,2,1,"val","capture_source"),
        ("left",5,1,4,1,"capture","read"),
        ("right",5,1,4,1,"capture","read"),
    ],0),
    ("unresolved_roots_and_nonvalue_names", """val operation = callback
function run():
    captures [unknown]
    val receiver: operation = source
    return argument |> pkg.operation
""", [],0),
    ("capture_initializer_outer", """var item = source
do:
    val item = captures [take item] () => item
    print(item)""", [
        ("item",3,2,1,1,"var","capture_source"),
        ("item",3,3,3,2,"capture","read"),
        ("item",4,1,3,1,"val","read"),
    ],1),
    ("rest_pattern_guard_and_scope", """val tail = outer
match input:
    case [val first, *val tail] if valid(tail):
        use(first, tail)
    case []:
        use(tail)
use(tail)""", [
        ("tail",3,2,3,1,"pattern","read"),
        ("first",4,1,3,1,"pattern","read"),
        ("tail",4,1,3,1,"pattern","read"),
        ("tail",6,1,1,1,"val","read"),
        ("tail",7,1,1,1,"val","read"),
    ],1),
    ("rest_alternative_single_binding", """match input:
    case [val item, *val tail] | [*val tail, val item]:
        use(item, tail)""", [
        ("item",3,1,2,1,"pattern","read"),
        ("tail",3,1,2,1,"pattern","read"),
    ],0),
    ("rest_nested_scope", """match input:
    case [[*val row], *val rows]:
        use(row, rows)
use(row, rows)""", [
        ("row",3,1,2,1,"pattern","read"),
        ("rows",3,1,2,1,"pattern","read"),
    ],0),
    ("record_pattern_fields_and_guard", """val field = source
val captured = outer
match input:
    case record(field = val captured, *_) if valid(captured):
        use(captured, field)
    case _:
        use(captured, field)
use(captured, field)""", [
        ("captured",4,2,4,1,"pattern","read"),
        ("captured",5,1,4,1,"pattern","read"),
        ("field",5,1,1,1,"val","read"),
        ("captured",7,1,2,1,"val","read"),
        ("field",7,1,1,1,"val","read"),
        ("captured",8,1,2,1,"val","read"),
        ("field",8,1,1,1,"val","read"),
    ],1),
    ("record_pattern_alternative_capture", """match input:
    case record(first = Some(val item), *_) | record(second = Some(val item), *_):
        use(item)""", [
        ("item",3,1,2,1,"pattern","read"),
    ],0),
    ("record_pattern_nested_scope", """match input:
    case record(inner = record(name = val name, *_), items = [*val remaining], *_):
        use(name, remaining)
use(name, remaining)""", [
        ("name",3,1,2,2,"pattern","read"),
        ("remaining",3,1,2,1,"pattern","read"),
    ],0),
    ("constructor_rest_guard_and_scope", """val field = source
val item = outer
match input:
    case Payload(field = val item, *_) if valid(item):
        use(item, field)
    case _:
        use(item, field)
use(item, field)""", [
        ("item",4,2,4,1,"pattern","read"),
        ("item",5,1,4,1,"pattern","read"),
        ("field",5,1,1,1,"val","read"),
        ("item",7,1,2,1,"val","read"),
        ("field",7,1,1,1,"val","read"),
        ("item",8,1,2,1,"val","read"),
        ("field",8,1,1,1,"val","read"),
    ],1),
    ("constructor_rest_alternative_capture", """match input:
    case A(val item, *_) | B(value = val item, *_):
        use(item)""", [
        ("item",3,1,2,1,"pattern","read"),
    ],0),
    ("default_lambda_local", """val outer = 10
function run(callback = (item) => item + outer, later = 3):
    return callback(2)""", [
        ("item",2,2,2,1,"parameter","read"),
        ("callback",3,1,2,1,"parameter","read"),
    ],0),
    ("default_nested_lambda", """function run(callback = (left) => (right) => left + right):
    return callback""", [
        ("left",1,2,1,1,"parameter","read"),
        ("right",1,2,1,1,"parameter","read"),
        ("callback",2,1,1,1,"parameter","read"),
    ],0),
    ("attribute_lambda_local", """val config = source
@tag((item) => item + config)
function run():
    pass""", [
        ("item",2,2,2,1,"parameter","read"),
    ],0),
    ("field_default_lambda_local", """struct Holder:
    callback: (Int) -> Int = (item) => item""", [
        ("item",2,2,2,1,"parameter","read"),
    ],0),
    ("distinct_constraint_lambda_local", """distinct type Positive = Int where valid((item) => item + value)""", [
        ("item",1,2,1,1,"parameter","read"),
        ("value",1,1,1,1,"constraint_value","read","where"),
    ],0),
    ("computed_type_lambda_local", """val sizes: Array[Int, comptime(apply((item) => item, 2))] = source""", [
        ("item",1,2,1,1,"parameter","read"),
    ],0),
    ("specialization_direct_metadata", """val convert = source
val count = 3
val output = convert::[comptime(count)](count)""", [
        ("convert",3,1,1,1,"val","read"),
        ("count",3,2,2,1,"val","read"),
    ],0),
    ("specialization_nested_metadata", """val convert = source
val count = 3
val output = convert::[Array[Int, comptime(count)]](count)""", [
        ("convert",3,1,1,1,"val","read"),
        ("count",3,2,2,1,"val","read"),
    ],0),
    ("specialization_pipe_metadata", """val convert = source
val count = 3
val input = source
val output = input |> convert::[comptime(count)](it, count)""", [
        ("input",4,1,3,1,"val","read"),
        ("convert",4,1,1,1,"val","read"),
        ("count",4,2,2,1,"val","read"),
    ],0),
    ("specialization_direct_lambda", """val count = 3
val output = convert::[comptime(apply((item) => item + count, 1))](count)""", [
        ("item",2,2,2,1,"parameter","read"),
        ("count",2,2,1,1,"val","read"),
    ],0),
    ("specialization_nested_lambda", """val count = 3
val output = convert::[Array[Int, comptime(apply((item) => item + count, 1))]](count)""", [
        ("item",2,2,2,1,"parameter","read"),
        ("count",2,2,1,1,"val","read"),
    ],0),
    ("specialization_local_capture", """val count = 3
val answer = convert::[comptime(apply((item) => captures [item, count] () => item + count, 1))](count)""", [
        ("item",2,2,2,1,"parameter","capture_source"),
        ("item",2,3,2,2,"capture","read"),
        ("count",2,2,2,1,"capture","read"),
        ("count",2,3,1,1,"val","read"),
    ],0),
    ("specialization_default_direct", """function run(first: Int, second: Int = convert::[comptime(second + third)](first), third: Int = 3):
    return second""", [
        ("first",1,2,1,1,"parameter","read"),
        ("second",2,1,1,1,"parameter","read"),
    ],0),
    ("specialization_default_nested", """function run(first: Int, second: Int = convert::[Array[Int, comptime(second + third)]](first), third: Int = 3):
    return second""", [
        ("first",1,2,1,1,"parameter","read"),
        ("second",2,1,1,1,"parameter","read"),
    ],0),
    ("specialization_field_default", """struct Holder:
    first: Int
    second: Int = convert::[comptime(second + third)](first)
    third: Int""", [
        ("first",3,1,2,1,"field","read"),
    ],0),
    ("specialization_contract_metadata", """function run(input: Int):
    ensures verify::[comptime(size(result + input))](result, input)
    return input""", [
        ("result",2,2,2,1,"contract_result","read","ensures"),
        ("input",2,2,1,1,"parameter","read"),
        ("input",3,1,1,1,"parameter","read"),
    ],0),
    ("specialization_where_metadata", """distinct type Positive = Int where verify::[comptime(value)](value)""", [
        ("value",1,2,1,1,"constraint_value","read","where"),
    ],0),
    ("specialization_metadata_interpolation", 'val размер = 3\r\nval answer = f"😀 {convert::[comptime(apply((имя) => имя + размер, 1))](размер)}"', [
        ("имя",2,2,2,1,"parameter","read"),
        ("размер",2,2,1,1,"val","read"),
    ],0),
    ("specialization_lambda_sibling_arguments", """val count = 3
val answer = convert::[comptime(apply((item) => item + count, 1))]((item) => item + count)""", [
        ("item",2,2,2,1,"parameter","read"),
        ("item",2,4,2,3,"parameter","read"),
        ("count",2,2,1,1,"val","read"),
    ],0),
    ("interface_contract_lambda_local", """interface Check:
    function test(value: Int) -> Bool:
        requires valid((item) => item + value)""", [
        ("item",3,2,3,1,"parameter","read"),
        ("value",3,1,2,1,"parameter","read"),
    ],0),
    ("function_contract_lambda_local", """function test(value: Int):
    requires valid((item) => item + value)
    pass""", [
        ("item",2,2,2,1,"parameter","read"),
        ("value",2,1,1,1,"parameter","read"),
    ],0),
    ("attribute_capture_local_only", """val external = source
@tag(captures [borrow external] () => external)
function run():
    pass""", [
        ("external",2,2,2,1,"capture","read"),
    ],0),
    ("attribute_nested_capture_local", """@tag((outer) => captures [borrow outer] () => outer)
function run():
    pass""", [
        ("outer",1,2,1,1,"parameter","capture_source"),
        ("outer",1,3,1,2,"capture","read"),
    ],0),
    ("metadata_nested_fence", """@tag((outer) => outer as Array[Int, comptime(apply((inner) => inner + outer, 1))])
function run():
    pass""", [
        ("outer",1,2,1,1,"parameter","read"),
        ("inner",1,2,1,1,"parameter","read"),
    ],0),
    ("attribute_lambda_interpolation", '''@tag((name) => f"😀{name}")
function run():
    pass''', [
        ("name",1,2,1,1,"parameter","read"),
    ],0),
    ("metadata_local_pipe_root", """@tag((callback) => input |> callback)
function run():
    pass""", [
        ("callback",1,2,1,1,"parameter","read"),
    ],0),
    ("metadata_shadow_is_local", """val item = source
@tag((item) => (item) => item)
function run():
    pass""", [
        ("item",2,3,2,2,"parameter","read"),
    ],1),
    ("metadata_outer_only_deferred", """val config = source
@tag(config)
function run():
    pass""", [],0),
    ("bare_pattern_outer_value", """val expected = 1
match input:
    case =expected:
        pass
    case val expected:
        use(expected)""", [
        ("expected",3,1,1,1,"val","pattern_path"),
        ("expected",6,1,5,1,"pattern","read"),
    ],1),
    ("pattern_path_before_capture", """val expected = 1
match input:
    case (=expected, val expected) if valid(expected):
        use(expected)
use(expected)""", [
        ("expected",3,1,1,1,"val","pattern_path"),
        ("expected",3,3,3,2,"pattern","read"),
        ("expected",4,1,3,2,"pattern","read"),
        ("expected",5,1,1,1,"val","read"),
    ],1),
    ("pattern_capture_before_bare_path", """val expected = 1
match input:
    case (val expected, =expected):
        use(expected)""", [
        ("expected",3,2,1,1,"val","pattern_path"),
        ("expected",4,1,3,1,"pattern","read"),
    ],1),
    ("pattern_new_binding_not_visible_to_pattern", """match input:
    case (val fresh, =fresh):
        use(fresh)""", [
        ("fresh",3,1,2,1,"pattern","read"),
    ],0),
    ("pattern_path_and_alternative_group", """val expected = 1
match input:
    case A(=expected, val expected) | B(=expected, val expected):
        use(expected)""", [
        ("expected",3,1,1,1,"val","pattern_path"),
        ("expected",3,3,1,1,"val","pattern_path"),
        ("expected",4,1,3,2,"pattern","read"),
    ],1),
    ("pattern_qualified_root_only", """val constants = lookup()
val active = 1
match input:
    case =constants.active:
        use(active)""", [
        ("constants",4,1,1,1,"val","pattern_path"),
        ("active",5,1,2,1,"val","read"),
    ],0),
    ("pattern_constructor_deferred", """val constructor = source
val expected = 1
match input:
    case constructor(value = =expected, *_):
        pass""", [
        ("expected",4,1,2,1,"val","pattern_path"),
    ],0),
    ("pattern_nested_record_list", """val expected = 1
val constants = source
match input:
    case record(items = [=expected, =constants.last, *val tail], *_):
        use(tail)""", [
        ("expected",4,1,1,1,"val","pattern_path"),
        ("constants",4,1,2,1,"val","pattern_path"),
        ("tail",5,1,4,1,"pattern","read"),
    ],0),
    ("pattern_path_alternatives", """val first = 1
val second = 2
match input:
    case (=first | =second, val first):
        use(first)""", [
        ("first",4,1,1,1,"val","pattern_path"),
        ("second",4,1,2,1,"val","pattern_path"),
        ("first",5,1,4,2,"pattern","read"),
    ],1),
    ("pattern_outer_case_binding", """match input:
    case val item:
        match item:
            case =item:
                use(item)""", [
        ("item",3,1,2,1,"pattern","read"),
        ("item",4,1,2,1,"pattern","pattern_path"),
        ("item",5,1,2,1,"pattern","read"),
    ],0),
    ("pattern_unresolved_path_and_label", """val field = 1
match input:
    case Unresolved(field = Unknown, *_):
        pass""", [],0),
    ("pattern_unicode_crlf", 'val имя = 1\r\nmatch input:\r\n    case ("😀", =имя, val имя):\r\n        use(имя)', [
        ("имя",3,1,1,1,"val","pattern_path"),
        ("имя",4,1,3,2,"pattern","read"),
    ],1),
    ("alternative_pattern_single_capture", """match value:
    case A(val item) | B(val item):
        print(item)""", [
        ("item",3,1,2,1,"pattern","read"),
    ],0),
]

DUPLICATES=[
    ("same_block","val value = 1\nvar value = 2",2,5,1,5),
    ("tuple_overlap","val (left, right) = pair\nval right = 0",2,5,1,12),
    ("parameter_redeclare","function f(value: Int):\n    val value = 2",2,9,1,12),
    ("loop_redeclare","for item in values:\n    val item = 2",2,9,1,5),
    ("resource_redeclare","with val file = open():\n    val file = 2",2,9,1,10),
    ("resource_tuple_redeclare","with val (left, right) = acquire():\n    val right = 0",2,9,1,17),
    ("rest_pattern_redeclare","match value:\n    case [*val remaining]:\n        val remaining = 2",3,13,2,16),
    ("pattern_redeclare","match value:\n    case Some(val item):\n        val item = 2",3,13,2,19),
    ("function_value","function f():\n    pass\nval f = 1",3,5,1,10),
]


IMPORT_CONFLICTS=[
    ("import a.⟪geometry\nimport b.⟦geometry", "duplicate file import binding", "previous import binding"),
    ("import a.geometry as ⟪geo\nimport b.geometry as ⟦geo", "duplicate file import binding", "previous import binding"),
    ("import a.⟪geometry\nfrom b import x as ⟦geometry", "duplicate file import binding", "previous import binding"),
    ("from a import ⟪geometry\nimport b.⟦geometry", "duplicate file import binding", "previous import binding"),
    ("from a import x as ⟪geo\nfrom b import (\n    y as ⟦geo,\n)", "duplicate file import binding", "previous import binding"),
    ("import a.⟪geometry\nimport a.⟦geometry", "duplicate file import binding", "previous import binding"),
    ("import a as ⟪value\nval ⟦value = 1", "import binding conflicts with file declaration", "previous import binding"),
    ("val ⟪value = 1\nimport a as ⟦value", "import binding conflicts with file declaration", "previous file declaration"),
    ("from a import ⟪item\nvar (other, ⟦item) = data", "import binding conflicts with file declaration", "previous import binding"),
    ("public val ⟪item = do:\n    data\nfrom a import ⟦item", "import binding conflicts with file declaration", "previous file declaration"),
    ("import a as ⟪calculate\nfunction ⟦calculate():\n    pass", "import binding conflicts with file declaration", "previous import binding"),
    ("function ⟪calculate():\n    pass\nfrom a import ⟦calculate", "import binding conflicts with file declaration", "previous file declaration"),
    ('@extern("C")\nfunction ⟪calculate() -> Unit\nfrom a import ⟦calculate', "import binding conflicts with file declaration", "previous file declaration"),
    ("import a as ⟪Item\nstruct ⟦Item:\n    pass", "import binding conflicts with file declaration", "previous import binding"),
    ("enum ⟪Item:\n    Variant\nimport a as ⟦Item", "import binding conflicts with file declaration", "previous file declaration"),
    ("from a import ⟪Item\npublic type ⟦Item = Int", "import binding conflicts with file declaration", "previous import binding"),
    ("distinct type ⟪Item = Int\nfrom a import ⟦Item", "import binding conflicts with file declaration", "previous file declaration"),
    ("import a as ⟪Item\ninterface ⟦Item:\n    function f()", "import binding conflicts with file declaration", "previous import binding"),
    ('val text = "😀"\r\nfrom a import x as ⟪имя\r\nfrom b import y as ⟦имя', "duplicate file import binding", "previous import binding"),
]


DEFAULT_CONFLICTS=[
    ("function run(⟪item: Int = ⟦item):\n    pass","parameter"),
    ("function run(first: Int = ⟦second, ⟪second: Int = 1):\n    pass","parameter"),
    ("val second = 2\nfunction run(first = ⟦second, ⟪second = 1):\n    pass","parameter"),
    ("function run(⟪callback = () => ⟦callback):\n    pass","parameter"),
    ("function run(callback = () => ⟦later, ⟪later = 1):\n    pass","parameter"),
    ("function run(callback = captures [borrow ⟦later] () => later, ⟪later = 1):\n    pass","parameter"),
    ("function run(first = ⟦later(), ⟪later = default_callback):\n    pass","parameter"),
    ("function run(first = input |> ⟦later, ⟪later = default_callback):\n    pass","parameter"),
    ('function run(first = f"😀 {f"{⟦later}"}", ⟪later = 1):\n    pass',"parameter"),
    ("function run(first = lazy(⟦later), ⟪later = 1):\n    pass","parameter"),
    ("function run(first = comptime(⟦later), ⟪later = 1):\n    pass","parameter"),
    ("interface Check:\n    function test(first = ⟦later, ⟪later = 1)","parameter"),
    ("extend Item:\n    function test(borrow self: Self, first = ⟦later, ⟪later = 1):\n        pass","parameter"),
    ("function outer():\n    function inner(first = ⟦later, ⟪later = 1):\n        pass","parameter"),
    ("struct Item:\n    ⟪count: Int = ⟦count","field"),
    ("struct Item:\n    first: Int = ⟦second\n    ⟪second: Int = 1","field"),
    ("struct Item:\n    first: Int = ⟦second.value\n    ⟪second: Holder","field"),
    ("struct Item:\n    callback: (Int) -> Int = (value) => value + ⟦later\n    ⟪later: Int = 1","field"),
    ("struct Item:\n    callback: () -> Int = captures [⟦later] () => later\n    ⟪later: Int = 1","field"),
    ('struct Item:\r\n    first: Text = f"😀 {⟦имя}"\r\n    ⟪имя: Text = "later"',"field"),
]


def default_header_audit(engines,failures):
    # Prefix metadata should refer to the declaration positions even with
    # discards, explicit defaults, and a bodyless interface or structure.
    cases=[
        ("function run(first: Int, _: Int, second = first, third = second):\n    pass",
         "parameter_default",[2,3]),
        ("function run(_: Int = 1, first = 2, second = first):\n    pass",
         "parameter_default",[0,1,2]),
        ("interface Check:\n    function run(first: Int, second = first)",
         "parameter_default",[1]),
        ("struct Item:\n    first: Int\n    invariant valid(first)\n    second: Int = first",
         "field_default",[1]),
        ("struct Item:\n    first: Int = 1\n    second: Int\n    third: Int = second",
         "field_default",[0,2]),
        ("function run(callback = (later) => later, later = 1):\n    pass",
         "parameter_default",[0,1]),
    ]
    # One shared table rather than copies per prefix; check a larger
    # header's linear number of scopes and exact chain of previous refs.
    count=180
    large="function run(item_0: Int, "+", ".join(f"item_{i}: Int = item_{i-1}" for i in range(1,count))+"):\n    pass"
    cases.append((large,"parameter_default",list(range(1,count))))
    prefix_checks=conflict_checks=0
    for engine,parser in engines:
        for source,kind,limits in cases:
            prefix_checks+=len(limits)+1
            try:
                report=parse_source(source,parser).meta.binding_scope
                views=[entry for entry in report["scopes"] if entry["kind"]==kind]
                actual=[entry.get("header_limit") for entry in views]
                if actual!=limits or any(entry["parent_lookup"] for entry in views):
                    failures.append(dict(engine=engine,source=source[:300],reason="default header prefix boundaries",
                                         actual=actual,expected=limits))
                if source==large:
                    refs=report["known_references"]
                    names=[ref["name"] for ref in refs]
                    if names!=[f"item_{i}" for i in range(count-1)] or len(report["scopes"])!=count+1:
                        failures.append(dict(engine=engine,reason="large default header references or scope count",
                                             references=len(refs),scopes=len(report["scopes"])))
            except (SyntaxRuleError,LarkError) as exc:
                failures.append(dict(engine=engine,source=source[:300],reason="prefix test rejected",actual=str(exc)))
        for marked,kind in DEFAULT_CONFLICTS:
            conflict_checks+=1
            positions={}
            line=column=1
            for ch in marked.replace("\r\n","\n"):
                if ch in {"⟦","⟪"}: positions[ch]=(line,column)
                elif ch=="\n": line+=1;column=1
                else: column+=1
            source=marked.replace("⟦","").replace("⟪","")
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=positions["⟦"] or
                        f"default expression references its own or a later {kind}" not in exc.message
                        or exc.related!=((f"unavailable {kind}",*positions["⟪"]),)):
                    failures.append(dict(engine=engine,source=source,reason="default dependency diagnostic",
                                         actual=str(exc),expected=positions))
            else:
                failures.append(dict(engine=engine,source=source,reason="unavailable default dependency accepted"))
    return prefix_checks,conflict_checks


def contract_origin_audit(engines,failures):
    # Each marker is an actual clause keyword, not an invented name
    # declaration. Multiple ensures clauses share one logical result slot.
    cases=[
        ("function run(input: Int):\n    requires valid(input)\n    ⟦1ensures result > input\n"
         "    ⟦2ensures result > 0\n    return input",
         [("contract_result","ensures","12")],["requires","ensures"]),
        ("function outer(input: Int):\n    ⟦1ensures result >= input\n"
         "    function inner(value: Int):\n        ⟦2ensures result > value\n        return value\n    return input",
         [("contract_result","ensures","1"),("contract_result","ensures","2")],["ensures","ensures"]),
        ("interface Check:\n    function first(input: Int) -> Bool:\n        requires valid(input)\n"
         "        ⟦1ensures result\n    function second() -> Bool:\n        ⟦2ensures result",
         [("contract_result","ensures","1"),("contract_result","ensures","2")],
         ["requires","ensures","ensures"]),
        ('@extern("C")\nfunction test(input: Int) -> Int:\n    requires valid(input)\n    ⟦1ensures result > 0',
         [("contract_result","ensures","1")],["requires","ensures"]),
        ("struct Item:\n    first: Int\n    invariant first <= second\n    second: Int\n    invariant valid(second)",
         [],["invariant"]),
        ('val text = "😀"\r\ndistinct type Positive = Int ⟦1where value > 0\r\n'
         'distinct type Small = Int ⟦2where value < 100',
         [("constraint_value","where","1"),("constraint_value","where","2")],[]),
        ("function run(result: Int):\n    requires result > 0\n    return result",[],["requires"]),
        ("function run():\n    ⟦1ensures valid((result) => result)\n    return value",
         [("contract_result","ensures","1")],["ensures"]),
        ("distinct type Positive = Int ⟦1where valid(captures [value] () => value)",
         [("constraint_value","where","1")],[]),
    ]
    anchor_checks=view_checks=reference_checks=0
    for engine,parser in engines:
        for marked,groups,expected_views in cases:
            positions={}
            line=column=1
            normalized=marked.replace("\r\n","\n")
            i=0
            while i<len(normalized):
                ch=normalized[i]
                if ch=="⟦":
                    positions[normalized[i+1]]=dict(line=line,column=column)
                    i+=2
                    continue
                if ch=="\n": line+=1;column=1
                else: column+=1
                i+=1
            actual_source=marked
            for digit in positions:
                actual_source=actual_source.replace("⟦"+digit,"")
            report=parse_source(actual_source,parser).meta.binding_scope
            synthetic=[entry for entry in report["declarations"] if entry.get("synthetic")]
            expected=[dict(name="result" if kind=="contract_result" else "value",
                           kind=kind,origin=origin,sites=[positions[digit] for digit in digits])
                      for kind,origin,digits in groups]
            actual=[{key:entry[key] for key in ("name","kind","origin","sites")} for entry in synthetic]
            anchor_checks+=1+sum(len(group["sites"]) for group in expected)
            scopes={scope["id"]:scope for scope in report["scopes"]}
            if actual!=expected or any(
                    entry["sites"][0]!=dict(line=entry["line"],column=entry["column"])
                    or scopes[entry["scope"]]["kind"]!=entry["origin"]
                    or scopes[entry["scope"]]["parent_lookup"] for entry in synthetic):
                failures.append(dict(engine=engine,source=actual_source,reason="contextual binding origins",
                                     actual=actual,expected=expected))
            by_scope={entry["scope"]:entry for entry in synthetic}
            for ref in report["known_references"]:
                if ref["target_kind"] not in {"contract_result","constraint_value"}:
                    continue
                reference_checks+=1
                entry=by_scope.get(ref["target_scope"])
                if (entry is None or entry["name"]!=ref["name"] or entry["kind"]!=ref["target_kind"]
                        or (entry["line"],entry["column"])!=(ref["target_line"],ref["target_column"])):
                    failures.append(dict(engine=engine,source=actual_source,reason="contextual origin reference",actual=ref))
            views=[scope for scope in report["scopes"] if scope["kind"] in {"requires","ensures","invariant"}]
            view_checks+=1+len(views)
            if ([scope["kind"] for scope in views]!=expected_views or any(
                    scope.get("header_source")!=scope["parent"] or scope["parent_lookup"]
                    or scopes[scope["parent"]]["kind"] not in {"function","signature","foreign_signature","struct_fields"}
                    for scope in views)):
                failures.append(dict(engine=engine,source=actual_source,reason="contract header views",actual=views,expected=expected_views))
    return anchor_checks,view_checks,reference_checks


def import_audit(engines,failures):
    inventory_cases=[
        ("import a.geometry",[("geometry","import_module",["a","geometry"],1,10)]),
        ("import a.geometry as geo",[("geo","import_module",["a","geometry"],1,22)]),
        ("from a.geometry import area as calc, shape",[("calc","import_entity",["a","geometry","area"],1,32),
                                                       ("shape","import_entity",["a","geometry","shape"],1,38)]),
        ("from a import (\n    sin as s,\n    sin as sine,\n)",[("s","import_entity",["a","sin"],2,12),
                                                                  ("sine","import_entity",["a","sin"],3,12)]),
        ("import a.geometry as first\nimport b.geometry as second",
         [("first","import_module",["a","geometry"],1,22),("second","import_module",["b","geometry"],2,22)]),
        ("import a.geometry\nimport a.physics",
         [("geometry","import_module",["a","geometry"],1,10),("physics","import_module",["a","physics"],2,10)]),
        ("module application.geometry\nfunction f():\n    val geo = 1\nimport a as geo",
         [("geo","import_module",["a"],4,13)]),
        ("import a.имя as псевдоним\r\nfrom a.b import имя",
         [("псевдоним","import_module",["a","имя"],1,17),("имя","import_entity",["a","b","имя"],2,17)]),
        ("import toolkit.geometry\nstruct Item:\n    geometry: Int\nextend Item:\n    function geometry():\n        pass",
         [("geometry","import_module",["toolkit","geometry"],1,16)]),
    ]
    inventory_checks=conflict_checks=0
    for engine,parser in engines:
        for source,expected in inventory_cases:
            inventory_checks+=1
            try:
                report=parse_source(source,parser).meta.binding_scope
            except (SyntaxRuleError,LarkError) as exc:
                failures.append(dict(engine=engine,source=source,reason="import inventory rejected",detail=str(exc)))
                continue
            entries=[d for d in report["declarations"] if d["kind"] in {"import_module","import_entity"}]
            actual=[(d["name"],d["kind"],d.get("import_path"),d["line"],d["column"]) for d in entries]
            if actual!=expected or any(d["scope"]!=0 or d["sites"]!=[dict(line=d["line"],column=d["column"])] for d in entries):
                failures.append(dict(engine=engine,source=source,reason="import alias inventory",actual=actual,expected=expected))
        for marked,message,label in IMPORT_CONFLICTS:
            conflict_checks+=1
            line=col=1
            positions={}
            for ch in marked.replace("\r\n","\n"):
                if ch in {"⟦","⟪"}: positions[ch]=(line,col)
                elif ch=="\n": line+=1;col=1
                else: col+=1
            source=marked.replace("⟦","").replace("⟪","")
            try:
                parse_source(source,parser)
            except SyntaxRuleError as exc:
                if ((exc.line,exc.column)!=positions["⟦"] or message not in exc.message
                        or exc.related!=((label,*positions["⟪"]),)):
                    failures.append(dict(engine=engine,source=source,reason="import conflict diagnostic",
                                         actual=str(exc),expected=positions))
            else:
                failures.append(dict(engine=engine,source=source,reason="import conflict accepted"))
    return inventory_checks,conflict_checks


def nth_column(line, name, occurrence):
    start=0
    for _ in range(occurrence):
        index=line.index(name,start)
        start=index+len(name)
    return index+1


def expected_references(source,expected):
    lines=source.splitlines()
    result=[]
    for name,line,index,target_line,target_index,target_kind,kind,*origin in expected:
        marker=origin[0] if origin else name
        result.append(dict(name=name,kind=kind,line=line,column=nth_column(lines[line-1],name,index),
                           target_line=target_line,target_column=nth_column(lines[target_line-1],marker,target_index),
                           target_kind=target_kind))
    return result


def summarize(references):
    return [{k:v for k,v in ref.items() if k!="target_scope"} for ref in references]


# Each expected group lists every physical declaration site of one logical
# case binding. A Cartesian product of independent alternatives must not
# generate a Cartesian product of source sites.
GROUP_CASES=[
    ("simple","match input:\n    case A(val item) | B(val item):\n        use(item)",
     [("item",[(2,1),(2,2)])],0),
    ("nested","match input:\n    case (A(val item) | (B(val item) | C(val item))):\n        use(item)",
     [("item",[(2,1),(2,2),(2,3)])],0),
    ("independent","match input:\n    case (A(val left) | B(val left), C(val right) | D(val right)):\n        use(left, right)",
     [("left",[(2,1),(2,2)]),("right",[(2,1),(2,2)])],0),
    ("rest","match input:\n    case A([*val items]) | B([*val items]):\n        use(items)",
     [("items",[(2,1),(2,2)])],0),
    ("record_constructor","match input:\n    case record(field = val item, *_) | Payload(value = val item, *_):\n        use(item)",
     [("item",[(2,1),(2,2)])],0),
    ("separate_arms","match input:\n    case A(val item) | B(val item):\n        use(item)\n    case C(val item) | D(val item):\n        use(item)",
     [("item",[(2,1),(2,2)]),("item",[(4,1),(4,2)])],0),
    ("nested_shadow","match input:\n    case A(val item) | B(val item):\n        match item:\n            case C(val item) | D(val item):\n                use(item)\n        use(item)",
     [("item",[(2,1),(2,2)]),("item",[(4,1),(4,2)])],1),
    ("unicode_crlf",'match input:\r\n    case (\r\n        A(val имя)\r\n        | B(val имя)\r\n    ) if valid(f"😀{имя}"):\r\n        print(имя)',
     [("имя",[(3,1),(4,1)])],0),
    ("capture_source","match input:\n    case A(val item) | B(val item):\n        val reader = captures [borrow item] () => item\n        reader()",
     [("item",[(2,1),(2,2)])],0),
]
many_names=[f"item_{i:02d}" for i in range(16)]
GROUP_CASES.append(("independent_many",
    "match input:\n    case ("+", ".join(f"A(val {name}) | B(val {name})" for name in many_names)+"):\n        pass",
    [(name,[(2,1),(2,2)]) for name in many_names],0))


def group_audit(engines,failures):
    from source_coordinates import SourceMap, ENCODINGS, diagnostic_points
    groups_checked=sites_checked=editor_checks=related_checks=reference_targets=related_editor_checks=0
    # Reference occurrence, canonical target occurrence and kind.
    expected_targets={
        "separate_arms":[("item",3,1,2,1,"read"),("item",5,1,4,1,"read")],
        "nested_shadow":[("item",3,1,2,1,"read"),("item",5,1,4,1,"read"),
                         ("item",6,1,2,1,"read")],
        "unicode_crlf":[("имя",5,1,3,1,"read"),("имя",6,1,3,1,"read")],
        "capture_source":[("item",3,1,2,1,"capture_source")],
    }
    for ident,source,expected,shadow_count in GROUP_CASES:
        lines=source.splitlines()
        physical=source.splitlines(keepends=True)
        mapping=SourceMap(source)
        wanted=[(name,[dict(line=line,column=nth_column(lines[line-1],name,index))
                       for line,index in occurrences]) for name,occurrences in expected]
        for engine,parser in engines:
            report=parse_source(source,parser).meta.binding_scope
            groups=[entry for entry in report["declarations"] if entry["kind"]=="pattern"]
            actual=[(g["name"],g.get("sites")) for g in groups]
            groups_checked+=len(wanted)
            sites_checked+=sum(len(sites) for _,sites in wanted)
            if actual!=wanted or len(report["shadowing"])!=shadow_count:
                failures.append(dict(id=ident,engine=engine,expected=wanted,actual=actual,
                                     shadows=report["shadowing"],expected_shadows=shadow_count))
                continue
            group_keys={(g["scope"],g["name"],g["line"],g["column"]) for g in groups}
            if len(group_keys)!=len(groups):
                failures.append(dict(id=ident,engine=engine,reason="groups merged across arms"))
            for g in groups:
                if g["sites"][0]!=dict(line=g["line"],column=g["column"]):
                    failures.append(dict(id=ident,engine=engine,reason="canonical site not first",group=g))
                for site in g["sites"]:
                    line,column=site["line"],site["column"]
                    prefix=lines[line-1][:column-1]
                    expected_byte=len(("".join(physical[:line-1])+prefix).encode("utf-8"))
                    p=mapping.parser_position(line,column)
                    for encoding in ENCODINGS:
                        editor_checks+=1
                        count={"utf-8":len(prefix.encode("utf-8")),
                               "utf-16":len(prefix.encode("utf-16-le"))//2,
                               "utf-32":len(prefix)}[encoding]
                        if p.original_byte_offset!=expected_byte or p.lsp(encoding)!={"line":line-1,"character":count}:
                            failures.append(dict(id=ident,engine=engine,reason="site coordinate",site=site,encoding=encoding))
            for ref in report["known_references"]:
                if ref["target_kind"]=="pattern" and (ref["target_scope"],ref["name"],ref["target_line"],ref["target_column"]) not in group_keys:
                    failures.append(dict(id=ident,engine=engine,reason="reference target not in logical group",reference=ref))
            if ident in expected_targets:
                wanted_refs=[(name,line,nth_column(lines[line-1],name,index),target,
                              nth_column(lines[target-1],name,target_index),kind)
                             for name,line,index,target,target_index,kind in expected_targets[ident]]
                actual_refs=[(ref["name"],ref["line"],ref["column"],ref["target_line"],ref["target_column"],ref["kind"])
                             for ref in report["known_references"] if ref["target_kind"]=="pattern"]
                reference_targets+=len(wanted_refs)
                if actual_refs!=wanted_refs:
                    failures.append(dict(id=ident,engine=engine,reason="reference selected wrong group",
                                         expected=wanted_refs,actual=actual_refs))
    for source in [
        "match input:\n    case A(val item) | B(val item) | C(val item):\n        val item = 2",
        'match input:\r\n    case A("😀", val имя) | B(val имя):\r\n        val имя = 2',
    ]:
        name="имя" if "имя" in source else "item"
        lines=source.splitlines()
        physical=source.splitlines(keepends=True)
        mapping=SourceMap(source)
        wanted=tuple(("previous pattern" if i==1 else "alternate pattern binding",2,
                      nth_column(lines[1],name,i)) for i in range(1,lines[1].count(name)+1))
        for engine,parser in engines:
            try:
                parse_source(source,parser)
                failures.append(dict(engine=engine,reason="accepted redeclaration of alternative group"))
            except SyntaxRuleError as exc:
                related_checks+=len(wanted)
                if exc.related!=wanted or (exc.line,exc.column)!=(3,13):
                    failures.append(dict(engine=engine,reason="group redeclaration diagnostics",actual=exc.related,expected=wanted))
                for encoding in ENCODINGS:
                    rendered=diagnostic_points(mapping,exc,encoding)
                    if len(rendered["related"])!=len(wanted):
                        failures.append(dict(engine=engine,reason="related group size",encoding=encoding))
                        continue
                    for row,(label,line,column) in zip(rendered["related"],wanted):
                        related_editor_checks+=1
                        prefix=lines[line-1][:column-1]
                        byte=len(("".join(physical[:line-1])+prefix).encode("utf-8"))
                        count={"utf-8":len(prefix.encode("utf-8")),
                               "utf-16":len(prefix.encode("utf-16-le"))//2,
                               "utf-32":len(prefix)}[encoding]
                        if (row["label"]!=label or row["original_byte_offset"]!=byte
                                or row["editor"]!={"line":line-1,"character":count}):
                            failures.append(dict(engine=engine,reason="related group location",encoding=encoding,actual=row))
            except LarkError as exc:
                failures.append(dict(engine=engine,reason="raw grammar error",actual=str(exc)))
    return dict(pattern_group_cases=len(GROUP_CASES),pattern_groups_checked=groups_checked,
                pattern_sites_checked=sites_checked,pattern_site_editor_checks=editor_checks,
                pattern_group_related_checks=related_checks,pattern_group_reference_targets=reference_targets,
                pattern_group_related_editor_checks=related_editor_checks)


def tuple_target_inventory(engines,failures):
    from binding_scope import binding_tokens, children
    from documentation import documentation_map
    from source_coordinates import SourceMap
    targets=[
        ("nested","(first, (second, third))",["first","second","third"]),
        ("singleton_and_discard","((first,), (_, (second, _)), third)",["first","second","third"]),
        ("all_discard","(_, (_, _), _)",[]),
        ("single_tuple","(first,)",["first"]),
        ("unicode","(\n    имя,\n    (_, размер),\n    last,\n)",["имя","размер","last"]),
    ]
    right="(leaf_last,)"
    left="(leaf_first,)"
    for i in reversed(range(220)):
        right=f"(part{i}, "+right+")"
    for i in range(220):
        left="("+left+f", piece{i})"
    targets.extend([
        ("deep_right",right,[f"part{i}" for i in range(220)]+["leaf_last"]),
        ("deep_left",left,["leaf_first"]+[f"piece{i}" for i in range(220)]),
    ])
    contexts=[
        ("val","## Target.\nval {target} = source","binding_head","val",True),
        ("var","## Target.\nvar {target} = source","binding_head","var",True),
        ("value_do","## Target.\nval {target} = do:\n    source","binding_head","val",True),
        ("for","for {target} in values:\n    pass","for_block","loop",False),
        ("with","with val {target} = acquire():\n    pass","with_block","resource",False),
        ("value_with","val output = with val {target} = acquire():\n    source","with_block","resource",False),
    ]
    inventory_checks=leaf_checks=doc_checks=deep_checks=0
    for shape,target,names in targets:
        for context,template,owner,kind,documented in contexts:
            source=template.format(target=target)
            if shape=="unicode":
                source=source.replace("\n","\r\n")
            mapping=SourceMap(source)
            raw=source.encode("utf-8")
            for engine,parser in engines:
                inventory_checks+=1
                if shape.startswith("deep_"):
                    deep_checks+=1
                try:
                    tree=parse_source(source,parser)
                    node=next(tree.find_data(owner))
                    binding=children(node)[1 if owner=="binding_head" else 0]
                    tokens=binding_tokens(binding)
                    actual_names=[str(token) for token in tokens]
                    info=tree.meta.binding_scope
                    declarations=[row for row in info["declarations"] if row["kind"]==kind]
                    if (binding.data!="tuple_binding" or actual_names!=names
                            or [row["name"] for row in declarations]!=names):
                        failures.append(dict(id=shape,engine=engine,context=context,reason="whole tuple leaf inventory",
                                             actual=actual_names,expected=names,declared=[row["name"] for row in declarations]))
                        continue
                    previous=-1
                    for token,row in zip(tokens,declarations):
                        leaf_checks+=1
                        point=mapping.parser_position(token.line,token.column)
                        if (row["sites"]!=[dict(line=token.line,column=token.column)]
                                or point.original_byte_offset<=previous
                                or not raw[point.original_byte_offset:].startswith(str(token).encode("utf-8"))):
                            failures.append(dict(id=shape,engine=engine,context=context,reason="tuple leaf source order",name=str(token)))
                        previous=point.original_byte_offset
                    if documented:
                        doc_checks+=1
                        blocks=documentation_map(source,tree)
                        if (len(blocks)!=1 or blocks[0]["target"] is None
                                or blocks[0]["target"]["names"]!=names
                                or blocks[0]["target"]["kind"]!=("value_binding" if context=="value_do" else "binding")):
                            failures.append(dict(id=shape,engine=engine,context=context,reason="tuple doc target leaf inventory"))
                except (SyntaxRuleError,LarkError,ValueError,AssertionError,StopIteration) as exc:
                    failures.append(dict(id=shape,engine=engine,context=context,reason=str(exc)))
    return dict(tuple_inventory_checks=inventory_checks,tuple_inventory_leaf_checks=leaf_checks,
                tuple_inventory_doc_checks=doc_checks,tuple_inventory_deep_checks=deep_checks)


def run(reference):
    deterministic=DeterministicParser()
    failures=[]
    reference_checks=capture_edges=pattern_path_checks=0
    expected_lambda_edges={
        "default_lambda_local":[True],
        "default_nested_lambda":[True,True],
        "attribute_lambda_local":[False],
        "field_default_lambda_local":[True],
        "distinct_constraint_lambda_local":[True],
        "computed_type_lambda_local":[False],
        "specialization_direct_lambda":[False],
        "specialization_nested_lambda":[False],
        "specialization_local_capture":[False,True],
        "specialization_metadata_interpolation":[False],
        "specialization_lambda_sibling_arguments":[False,True],
        "interface_contract_lambda_local":[True],
        "function_contract_lambda_local":[True],
        "attribute_capture_local_only":[False],
        "attribute_nested_capture_local":[False,True],
        "metadata_nested_fence":[False,False],
        "attribute_lambda_interpolation":[False],
        "metadata_local_pipe_root":[False],
        "metadata_shadow_is_local":[False,True],
        "metadata_outer_only_deferred":[],
        "lambda_shadow":[True],
        "pipe_lambda_parameter_shadow":[True],
    }
    lookup_edge_checks=0
    for ident,source,expected,shadows in REFERENCE_CASES:
        wanted=expected_references(source,expected)
        reference_checks+=len(wanted)*2
        pattern_path_checks+=2*sum(ref["kind"]=="pattern_path" for ref in wanted)
        for engine,parser in [("earley",reference),("deterministic",deterministic)]:
            report=parse_source(source,parser).meta.binding_scope
            actual=summarize(report["known_references"])
            if ident in expected_lambda_edges:
                edges=[entry.get("parent_lookup") for entry in report["scopes"] if entry["kind"]=="lambda"]
                lookup_edge_checks+=len(expected_lambda_edges[ident])+1
                if edges!=expected_lambda_edges[ident]:
                    failures.append(dict(id=ident,engine=engine,reason="deferred parent lookup edges",
                                         expected=expected_lambda_edges[ident],actual=edges))
            if ident=="metadata_shadow_is_local":
                expected_outer=nth_column(source.splitlines()[1],"item",1)
                if len(report["shadowing"])!=1 or (report["shadowing"][0]["previous_line"],
                     report["shadowing"][0]["previous_column"])!=(2,expected_outer):
                    failures.append(dict(id=ident,engine=engine,reason="shadowing crossed deferred edge",
                                         shadows=report["shadowing"]))
            if actual!=wanted or len(report["shadowing"])!=shadows:
                failures.append(dict(id=ident,engine=engine,expected=wanted,actual=actual,
                                     expected_shadows=shadows,shadows=report["shadowing"]))
            # A capture entry is simultaneously a source occurrence in
            # the enclosing scope and a declaration in the new scope.
            # Validate both endpoints and strict ancestry independently
            # of the expected scalar coordinates above.
            scopes={entry["id"]:entry["parent"] for entry in report["scopes"]}
            declarations={(entry["name"],entry["line"],entry["column"]):entry
                          for entry in report["declarations"]}
            for entry in report["declarations"]:
                if (entry["kind"]!="pattern" and not entry.get("synthetic")
                        and entry.get("sites")!=[dict(line=entry["line"],column=entry["column"])]):
                    failures.append(dict(id=ident,engine=engine,reason="ordinary declaration must retain singleton site",entry=entry))
            for link in report["known_references"]:
                if link["kind"]!="capture_source":
                    continue
                capture_edges+=1
                capture=declarations.get((link["name"],link["line"],link["column"]))
                target=declarations.get((link["name"],link["target_line"],link["target_column"]))
                ancestor=scopes[capture["scope"]] if capture else None
                while ancestor is not None and ancestor!=link["target_scope"]:
                    ancestor=scopes[ancestor]
                if (capture is None or capture["kind"]!="capture" or target is None
                    or target["scope"]!=link["target_scope"] or ancestor is None):
                    failures.append(dict(id=ident,engine=engine,reason="capture source/local binding endpoints",
                                         link=link,capture=capture,target=target))
            if ident=="assignment_does_not_create_name" and report["declarations"]:
                failures.append(dict(id=ident,engine=engine,reason="implicit binder created"))
    for ident,source,line,column,previous_line,previous_column in DUPLICATES:
        for engine,parser in [("earley",reference),("deterministic",deterministic)]:
            try:
                parse_source(source,parser)
                failures.append(dict(id=ident,engine=engine,reason="accepted duplicate declaration"))
            except (LarkError,SyntaxRuleError) as exc:
                actual=(getattr(exc,"line",None),getattr(exc,"column",None))
                related=getattr(exc,"related",())
                previous_positions=[(ln,col) for _,ln,col in related]
                if (actual!=(line,column) or "duplicate lexical binding" not in str(exc)
                        or previous_positions!=[(previous_line,previous_column)]):
                    failures.append(dict(id=ident,engine=engine,expected=[line,column],
                                         actual=actual,reason=str(exc)))
    policy_checks=0
    # Shadowing is a normal operation, not a warning. The binding graph
    # remains available for an explicitly requested informational report.
    for case_id in ("initializer_outer","import_child_shadow","default_previous_shadow","contract_result_lambda_shadow"):
        source=next(case[1] for case in REFERENCE_CASES if case[0]==case_id)
        for engine,parser in [("earley",reference),("deterministic",deterministic)]:
            tree=parse_source(source,parser)
            for opt_in in (False,True):
                report=naming_audit([(engine,tree)],include_shadowing=opt_in)
                policy_checks+=1
                if (len(report["shadowing"])!=int(opt_in)
                        or report["exceptions"] or report["unicode_warnings"]):
                    failures.append(dict(id="shadowing_policy",case=case_id,engine=engine,opt_in=opt_in,actual=report))
    resource_shape_checks=0
    from validate import children
    from tree_utils import equal as trees_equal
    for header,expected_names,expected_target in [
        ("with scope()",[],None),
        ("with val resource = scope()",["resource"],"name_binding"),
        ("with val _ = scope()",[],"discard_binding"),
        ("with val (reader, writer) = scope()",["reader","writer"],"tuple_binding"),
        ("with val ((reader, _), writer) = scope()",["reader","writer"],"tuple_binding"),
        ("with val (_, _) = scope()",[],"tuple_binding"),
        ("with val (reader,) = scope()",["reader"],"tuple_binding"),
    ]:
        source=header+":\n    pass"
        parsed=[]
        for engine,parser in [("earley",reference),("deterministic",deterministic)]:
            resource_shape_checks+=1
            tree=parse_source(source,parser)
            parsed.append(tree)
            info=tree.meta.binding_scope
            blocks=list(tree.find_data("with_block"))
            parts=children(blocks[0])
            actual_target=str(parts[0].data) if len(parts)==3 else None
            acquired=parts[-2]
            actual_names=[d["name"] for d in info["declarations"] if d["kind"]=="resource"]
            scopes=[d for d in info["scopes"] if d["kind"]=="with"]
            if (len(blocks)!=1 or len(scopes)!=1 or actual_names!=expected_names
                    or actual_target!=expected_target
                    or source[acquired.meta.start_pos:acquired.meta.end_pos]!="scope()"):
                failures.append(dict(id="resource_shape",source=source,engine=engine,
                                     names=actual_names,expected=expected_names,target=actual_target,scopes=scopes))
        if not trees_equal(*parsed,positions=True):
            failures.append(dict(id="resource_shape",source=source,reason="independent parser trees differ"))
    engines=[("earley",reference),("deterministic",deterministic)]
    group_report=group_audit(engines,failures)
    import_inventories,import_conflicts=import_audit(engines,failures)
    default_prefixes,default_conflicts=default_header_audit(engines,failures)
    contract_origins,contract_views,contract_references=contract_origin_audit(engines,failures)
    tuple_inventory=tuple_target_inventory(engines,failures)
    result=dict(reference_cases=len(REFERENCE_CASES),reference_checks=reference_checks,
                resource_shape_checks=resource_shape_checks,capture_source_edges=capture_edges,
                pattern_path_checks=pattern_path_checks,
                lookup_edge_checks=lookup_edge_checks,
                policy_checks=policy_checks,
                shadowing_checks=len(REFERENCE_CASES)*2,duplicate_diagnostics=len(DUPLICATES)*2,
                import_inventory_checks=import_inventories,import_conflict_checks=import_conflicts,
                default_prefix_checks=default_prefixes,default_conflict_checks=default_conflicts,
                contract_origin_checks=contract_origins,contract_view_checks=contract_views,
                contract_reference_checks=contract_references,
                failures=failures,**group_report,**tuple_inventory,
                limitations=["lexical candidate bindings only; deferred parent lookup edges do not restrict the language",
                             "no unknown-name rejection, import/type/overload resolution or assignment legality"])
    (HERE/"scope-results.json").write_text(json.dumps(result,ensure_ascii=True,indent=2)+"\n")
    print(f"Scope: {len(REFERENCE_CASES)} cases, {reference_checks} exact lexical references, "
          f"{len(DUPLICATES)*2} duplicate diagnostics, {resource_shape_checks} resource shapes, {capture_edges} capture source edges, {pattern_path_checks} pattern-path candidates, "
          f"{group_report['pattern_sites_checked']} alternative binding sites, "
          f"{import_inventories} import inventories, {import_conflicts} import conflicts, "
          f"{default_prefixes} default prefixes, {default_conflicts} default conflicts, {len(failures)} failures")
    print(f"Contract scopes: {contract_origins} origin checks, {contract_views} header views, {contract_references} contextual links")
    print(f"Whole tuple inventory: {tuple_inventory['tuple_inventory_checks']} targets, "
          f"{tuple_inventory['tuple_inventory_leaf_checks']} ordered leaves, "
          f"{tuple_inventory['tuple_inventory_doc_checks']} doc targets, "
          f"{tuple_inventory['tuple_inventory_deep_checks']} deep targets")
    for failure in failures[:10]:
        print(json.dumps(failure,ensure_ascii=True))
    if failures:
        raise AssertionError("lexical scope checks failed")
