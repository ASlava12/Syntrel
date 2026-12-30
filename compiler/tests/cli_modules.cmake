string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/syntrel-modules-${id}")
file(MAKE_DIRECTORY "${dir}/math" "${dir}/app")
function(fail message)
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "${message}")
endfunction()
function(run expect expected_out expected_err)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
    if(NOT status STREQUAL "${expect}" OR NOT out STREQUAL "${expected_out}" OR NOT err MATCHES "${expected_err}")
        fail("${ARGN} returned ${status}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(root "${dir}/main.lsyn")
set(numbers "${dir}/math/numbers.lsyn")
set(out "${dir}/example")
file(WRITE "${numbers}" [=[module math.numbers
from math.extra import scale

public struct Point:
    value: Int[32]

public enum Flag[T]:
    Yes(value: T)
    No

function adjust(value: Int[32]) -> Int[32]:
    return value + 1

public function score(value: Int[32]) -> Int[32]:
    return adjust(scale(value))

public function invalid_when_called():
    assert false, "dependency diagnostic"

public function inferred_flag() -> Flag[Int]:
    val id = x => x
    return id(Yes(42))

public function zero() -> Int[32]:
    return 0

public function unused(values: List[Text], huge: Int) -> Result[Int, ConsoleError]:
    console.write_line("unused public function")?
    return Ok(huge)
]=])
file(WRITE "${dir}/math/extra.lsyn" [=[import math.numbers as own_cycle
public function scale(value: Int[32]) -> Int[32]:
    return value * 2 + own_cycle.zero()
@entry
function other_launch():
    assert false, "dependency entry ran"
]=])
file(WRITE "${dir}/app/internal.lsyn" [=[import math.extra as same
public function inner() -> Int[32]:
    return same.scale(4)
function invisible() -> Int[32]:
    return 17
]=])
file(WRITE "${root}" [=[module app
import math.numbers as same
from math.numbers import (
    score as compute,
    Point as Datum,
)

function local_shadow(same: record(score: (Int[32]) -> Int[32] effects [])) -> Int[32]:
    val callback: (Int[32]) -> Int[32] effects [] = value => same.score(value)
    return callback(2)

function twice(value: Int[32]) -> Int[32]:
    return value * 2

function item(point: same.Point) -> Int[32]:
    return point.value

function exercise() -> Int[32]:
    val f: (Int[32]) -> Int[32] effects [] = same.score
    val p: Datum = same.Point(10)
    val q: same.Point = Datum(4)
    val id = x => x
    assert id(same.Flag.Yes(value = 42)) == same.inferred_flag()
    val flag: same.Flag[Int[32]] = same.Flag::[Int[32]].No
    val fallback: Int[32] = match flag:
        case same.Flag.No:
            f(2)
        case same.Flag.Yes(value):
            value
    return p.value + q.value + (1 |> compute) + fallback + local_shadow(record(score = twice)) + layer.inner()

@entry
function launch() -> ExitStatus:
    assert (1 |> compute) == 3 and layer.inner() == 8
    return ExitStatus(7)

import app.internal as layer
]=])
foreach(mode run jit)
    run(0 "34\n" "^$" "${CLI}" "${mode}" "${root}" exercise)
    run(0 "12\n" "^$" "${CLI}" "${mode}" "${root}" item "Point(value = 12)")
    run(0 "9\n" "^$" "${CLI}" "${mode}" "${root}" item "math.numbers.Point(value = 9)")
endforeach()
foreach(mode start start-jit)
    run(7 "" "^$" "${CLI}" "${mode}" "${root}")
endforeach()
run(0 "" "^$" "${CLI}" build "${root}" "${out}")
run(7 "" "^$" "${out}")
execute_process(COMMAND "${NM}" "${out}" RESULT_VARIABLE status OUTPUT_VARIABLE symbols ERROR_VARIABLE err)
if(NOT status STREQUAL "0" OR symbols MATCHES "(^|\n)[0-9A-Fa-f \t]*[A-Za-z][ \t]+_?syntrel_(big|blob|list|console|float)_" OR NOT symbols MATCHES "syntrel_process_entry")
    fail("unexpected runtime symbols in granular AOT output [${symbols}] [${err}]")
endif()
run(1 "" "E_IO.*output must differ from source path" "${CLI}" build "${root}" "${numbers}")
run(1 "" "E_IO.*output must differ from source path" "${CLI}" emit-object "${root}" exercise "${numbers}")
run(1 "" "E_FUNCTION.*root source file" "${CLI}" run "${root}" internal::invisible)

file(WRITE "${dir}/session-input" "\n:reset\n:quit\n")
execute_process(COMMAND "${CLI}" check --session "${root}" INPUT_FILE "${dir}/session-input"
    OUTPUT_VARIABLE queries ERROR_VARIABLE err RESULT_VARIABLE status TIMEOUT 20)
string(REGEX MATCHALL "OK: [0-9]+ functions, 0 reused, [1-9][0-9]* checked" cold_reports "${queries}")
list(LENGTH cold_reports cold_count)
if(NOT status STREQUAL "0" OR NOT err STREQUAL "" OR NOT cold_count EQUAL 2 OR
    NOT queries MATCHES "OK: [0-9]+ functions, [1-9][0-9]* reused, 0 checked")
    fail("unexpected incremental check session [${queries}] [${err}]")
endif()

execute_process(COMMAND "${CLI}" build --session "${root}" "${out}" INPUT_FILE "${dir}/session-input"
    OUTPUT_VARIABLE builds ERROR_VARIABLE err RESULT_VARIABLE status TIMEOUT 20)
string(REGEX MATCHALL "AOT object generated, executable linked" generated "${builds}")
list(LENGTH generated generated_count)
set(repeated "linked")
if(LINK_REPORT)
    set(repeated "unchanged")
endif()
if(NOT status STREQUAL "0" OR NOT err STREQUAL "" OR NOT generated_count EQUAL 2 OR
    NOT builds MATCHES "AOT object reused, executable ${repeated}")
    fail("unexpected native build session [${builds}] [${err}]")
endif()
run(7 "" "^$" "${out}")
file(GLOB leftovers "${dir}/.syntrel-link*")
if(leftovers)
    fail("build session left temporary objects [${leftovers}]")
endif()

execute_process(COMMAND "${CLI}" emit-ir "${root}" launch OUTPUT_VARIABLE original_ir RESULT_VARIABLE original_status)
file(READ "${numbers}" original_numbers)
string(REPLACE "function adjust" "function dead() -> Int:\n    return 123456789012345678901234567890\n\nfunction adjust"
    changed_numbers "${original_numbers}")
file(WRITE "${numbers}" "${changed_numbers}")
execute_process(COMMAND "${CLI}" emit-ir "${root}" launch OUTPUT_VARIABLE updated_ir RESULT_VARIABLE updated_status)
if(NOT original_status STREQUAL "0" OR NOT updated_status STREQUAL "0" OR NOT original_ir STREQUAL updated_ir)
    fail("adding an unreachable declaration changed emitted LLVM IR")
endif()
file(WRITE "${numbers}" "${original_numbers}")

file(WRITE "${root}" "import math.numbers\nnumbers.invalid_when_called()\n")
foreach(mode start start-jit)
    run(1 "" "numbers.lsyn:18:5" "${CLI}" "${mode}" "${root}")
endforeach()
run(0 "" "^$" "${CLI}" build "${root}" "${out}")
run(1 "" "numbers.lsyn:18:5" "${out}")

file(WRITE "${root}" "import math.numbers\nnumbers.adjust(1)\n")
run(1 "" "E_VISIBILITY.*adjust.*numbers.lsyn" "${CLI}" check "${root}")
file(WRITE "${root}" "from math.numbers import adjust\n")
run(1 "" "E_VISIBILITY.*adjust" "${CLI}" check "${root}")
file(WRITE "${root}" "import math.numbers as scores\nimport math.extra as scores\n")
run(1 "" "E_NAME.*conflicting file-scope name 'scores'.*first declaration" "${CLI}" check "${root}")
file(WRITE "${root}" "val (a, numbers) = (1, 2)\nimport math.numbers\n")
run(1 "" "E_NAME.*conflicting file-scope name 'numbers'.*first declaration" "${CLI}" check "${root}")
file(WRITE "${root}" "import math.numbers\nnumbers.missing(1)\n")
run(1 "" "E_IMPORT.*missing" "${CLI}" check "${root}")
file(WRITE "${root}" "import missing.module_name\n")
run(1 "" "E_IMPORT.*cannot load module" "${CLI}" check "${root}")
file(WRITE "${root}" "import math.numbers\n")
file(WRITE "${numbers}" "module wrong\n")
run(1 "" "E_MODULE.*header.*imported here" "${CLI}" check "${root}")
file(WRITE "${numbers}" "assert false\n")
run(1 "" "E_MODULE.*declarations only" "${CLI}" check "${root}")
file(WRITE "${numbers}" [=[enum Hidden:
    Data(value: Int)
public function read(x: Hidden) -> Unit:
    pass
]=])
run(1 "" "E_VISIBILITY.*public declaration exposes nonpublic type" "${CLI}" check "${root}")

# A private representation stays behind the module boundary. Validate both
# explicit signatures and the result completed by named error inference.
set(counter [=[module math.numbers
struct Entry:
    value: Int
public struct Counter:
    module var entries: List[Entry] = []
    step: Int = 1
public function create(n: Int) -> Counter:
    return Counter([Entry(n)], 2)
public function read(borrow c: Counter) -> Int:
    return c.entries[0].value
public function checked(n: Int) -> Result[Counter]:
    if n < 0:
        return Err(false)
    return Ok(create(n))
public function wrap[T](value: T) -> Option[T]:
    return Some(value)
public function choose[T](value: T, fallback: T) -> Bool:
    return value == fallback
public struct Package[T]:
    item: T
public enum Flag[T]:
    Yes(value: T)
    No
]=])
file(WRITE "${numbers}" "${counter}")
file(WRITE "${root}" [=[import math.numbers
val c = numbers.create(42)
assert numbers.read(c) == 42
assert c.step == 2
assert numbers.Counter().step == 1
assert numbers.checked(42) == Ok(c)
function projected() -> Int:
    val double = n => n * 2
    val numbers.Counter(step = offset, *_) = numbers.create(42)
    val inc = x => x + offset
    return double(inc(19))
function inferred_sibling() -> Bool:
    val build = x => numbers.choose(fallback = numbers.wrap(42), value = x)
    return build(None)
assert inferred_sibling() == false
function inferred_closure() -> Bool:
    val fallback = () => numbers.wrap(42)
    val build = x => numbers.choose(x, fallback())
    return build(None)
assert inferred_closure() == false
function inferred_wrap() -> Option[Option[Int]]:
    val build = x => numbers.wrap(x)
    return build(None)
assert inferred_wrap() == Some(None)
function packaged() -> Result[numbers.Package[Option[Int]], ConstructionError]:
    val make = x => numbers.Package.try_create(x)
    return make(None)
function flagged() -> numbers.Flag[Option[Int]]:
    val make = x => numbers.Flag.Yes(x)
    return make(None)
function nested_package() -> Result[numbers.Package[numbers.Flag[Option[Int]]], ConstructionError]:
    val make = x => numbers.Package.try_create(item = numbers.Flag.Yes(x))
    return make(None)
function explicit_package() -> Result[numbers.Package[UInt[8]], ConstructionError]:
    val id = x => x
    return id(numbers.Package::[UInt[8]].try_create(42))
assert packaged() == Ok(numbers.Package::[Option[Int]](None))
assert flagged() == numbers.Flag::[Option[Int]].Yes(None)
assert nested_package() == Ok(numbers.Package(flagged()))
assert explicit_package() == Ok(numbers.Package::[UInt[8]](42))
assert projected() == 42
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" "${root}")
endforeach()
run(0 "" "^$" "${CLI}" build -O2 "${root}" "${out}")
run(0 "" "^$" "${out}")
file(WRITE "${root}" [=[import math.numbers
function forbidden():
    val id = x => x
    val numbers.Counter(entries = hidden, *_) = numbers.create(42)
    ignore id(hidden)
]=])
# Report the inaccessible binding before lambda inference fails, without its private type.
execute_process(COMMAND "${CLI}" check "${root}" RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status STREQUAL "1" OR NOT error MATCHES "E_VISIBILITY.*entries" OR error MATCHES "Entry")
    fail("private projection exposed a type or passed checking: ${error}")
endif()
file(WRITE "${root}" [=[import math.numbers
function forbidden() -> numbers.Counter:
    val create = x => numbers.Counter(entries = x)
    return create([])
]=])
execute_process(COMMAND "${CLI}" check "${root}" RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status STREQUAL "1" OR NOT error MATCHES "E_VISIBILITY.*entries" OR error MATCHES "Entry")
    fail("private constructor input exposed a type or passed checking: ${error}")
endif()
file(WRITE "${root}" [=[import math.numbers
function forbidden() -> Result[numbers.Counter, ConstructionError]:
    val create = x => numbers.Counter.try_create(entries = x)
    return create([])
]=])
execute_process(COMMAND "${CLI}" check "${root}" RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status STREQUAL "1" OR NOT error MATCHES "E_VISIBILITY.*entries" OR error MATCHES "Entry")
    fail("checked constructor exposed a private field type or passed checking: ${error}")
endif()
file(WRITE "${root}" [=[import math.numbers
function shadowed() -> Result[numbers.Package[Option[Int]], ConstructionError]:
    val make = numbers => numbers.Package.try_create(numbers)
    return make(None)
]=])
execute_process(COMMAND "${CLI}" check "${root}" RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status STREQUAL "1" OR NOT error MATCHES "E_INFER.*numbers")
    fail("shadowed module used for constructor inference: ${error}")
endif()
foreach(code "val x = numbers.create(1).entries"
             "var c = numbers.create(1)\nc.entries = []"
             "val x = numbers.Counter([], 2)"
             "val x = numbers.Counter(entries = [])"
             "val x = numbers.Entry(1)")
    file(WRITE "${root}" "import math.numbers\n${code}\n")
    run(1 "" "E_VISIBILITY" "${CLI}" check "${root}")
endforeach()
file(WRITE "${root}" "import math.numbers\n")
foreach(leak "public struct Bad:\n    data: List[Entry]"
             "public enum Bad:\n    Data(value: Entry)"
             "public function bad() -> Entry:\n    return Entry(1)"
             "public struct Box[T]:\n    module item: T\npublic struct Bad:\n    value: Box[Entry]")
    file(WRITE "${numbers}" "${counter}\n${leak}\n")
    run(1 "" "E_VISIBILITY.*nonpublic type.*Entry" "${CLI}" check "${root}")
endforeach()
file(WRITE "${numbers}" "${counter}\npublic struct Box[T]:\n    module item: T\npublic function bad() -> Result[Int]:\n    return Err(Box(Entry(1)))\n")
file(WRITE "${root}" "import math.numbers\nignore numbers.bad()\n")
run(1 "" "E_VISIBILITY.*inferred result.*Entry" "${CLI}" check "${root}")

if(UNIX)
    set(alias "${dir}/number-alias.lsyn")
    file(CREATE_LINK "${numbers}" "${alias}")
    file(WRITE "${root}" "import math.numbers\nimport number_alias\n")
    file(RENAME "${alias}" "${dir}/number_alias.lsyn")
    run(1 "" "E_MODULE.*one source file" "${CLI}" check "${root}")

    file(MAKE_DIRECTORY "${dir}/nested" "${dir}/a")
    file(WRITE "${dir}/nested/root.lsyn" "import outside\n")
    file(WRITE "${dir}/outside.lsyn" "public function f() -> Int:\n    return 3\n")
    file(CREATE_LINK "${dir}/outside.lsyn" "${dir}/nested/outside.lsyn" SYMBOLIC)
    run(1 "" "E_IMPORT.*outside the root source directory" "${CLI}" check "${dir}/nested/root.lsyn")

    file(WRITE "${dir}/a::b.lsyn" "import a.b\nfunction f() -> Int:\n    return b.f() + 1\n")
    file(WRITE "${dir}/a/b.lsyn" "public function f() -> Int:\n    return 2\n")
    run(0 "3\n" "^$" "${CLI}" run "${dir}/a::b.lsyn" f)
endif()

# A local project beyond the old byte, module and import budgets. Each
# layer shares the leaf, with distinct aliases for the imported names.
file(WRITE "${dir}/leaf.lsyn" "public function answer() -> Int[32]:\n    return 42\n")
set(edges "")
foreach(index RANGE 1 32)
    string(APPEND edges "import leaf as alias${index}\n")
endforeach()
set(entry "")
string(REPEAT "x" 131072 padding)
foreach(index RANGE 1 129)
    string(APPEND entry "import layer${index}\n")
    file(WRITE "${dir}/layer${index}.lsyn" "${edges}#${padding}\npublic function value() -> Int[32]:\n    return alias32.answer()\n")
endforeach()
file(WRITE "${root}" "${entry}function read() -> Int[32]:\n    return layer129.value()\n")
run(0 "42\n" "^$" "${CLI}" run "${root}" read)
run(0 "42\n" "^$" "${CLI}" jit "${root}" read)

# A single large file must also survive native source embedding.
string(REPEAT "x" 4194305 padding)
file(WRITE "${root}" "#${padding}\n@entry\nfunction main() -> ExitStatus:\n    return ExitStatus(0)\n")
run(0 "" "^$" "${CLI}" build "${root}" "${out}")
run(0 "" "^$" "${out}")

file(REMOVE_RECURSE "${dir}")
