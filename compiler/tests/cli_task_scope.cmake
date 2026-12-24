string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/task-scope-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
set(probe "${dir}/tasks.lang")
file(WRITE "${dir}/a" "first")
file(WRITE "${dir}/b" "last")
string(ASCII 255 invalid)
file(WRITE "${dir}/binary" "ab${invalid}")
set(source [=[function load(a: Text, b: Text) -> Result[(Text, Bytes, Text), FileError]:
    effects [io, suspend]
    val triple = with val group = tasks.scope():
        val first = group.spawn(() => files.read_text(a))
        val data = group.spawn(() => files.read_bytes("binary"))
        val last = group.spawn(() => files.read_text(b))
        (group.join(first)?, group.join(data)?, group.join(last)?)
    return Ok(triple)

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    match load(args[0], args[1]):
        case Ok((a, data, b)):
            console.write_line(f"{a} {data.byte_length()} {b}")?
        case Err(FileError.InvalidUtf8(offset)):
            console.write_line(f"utf8 {offset}")?
        case Err(FileError.NotFound):
            console.write_line("missing")?
        case Err(_):
            return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
]=])
file(WRITE "${probe}" "${source}")
function(test_group)
    run(0 "first 3 last\n" "^$" ${ARGN} a b)
    run(0 "utf8 2\n" "^$" ${ARGN} binary absent)
    run(0 "missing\n" "^$" ${ARGN} absent binary)
    run(0 "utf8 2\n" "^$" ${ARGN} a binary)
endfunction()
foreach(mode start start-jit)
    test_group("${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/tasks")
test_group("${dir}/tasks")
foreach(mode run jit)
    run(0 "Result[(Text, Bytes, Text), FileError].Err(error = FileError.Unavailable)\n" "^$"
        "${CLI}" "${mode}" "${probe}" load a b)
endforeach()
function(reject before after diagnostic)
    string(REPLACE "${before}" "${after}" invalid_source "${source}")
    file(WRITE "${probe}" "${invalid_source}")
    run(1 "" "${diagnostic}" "${CLI}" check "${probe}")
endfunction()
reject("join(last)?" "join(first)?" "E_TASK")
# Keeping the last Result is legal, but the original return type expects Text.
reject("join(last)?" "join(last)" "E_TYPE")
reject("join(first)?" "join(first)" "E_MUST_USE")
reject("read_text(b)" "read_text(first)" "E_TASK")
reject("effects [io, suspend]" "effects [io]" "E_EFFECT")
# An optional read may fail without cancelling subsequent work.
file(WRITE "${probe}" [=[function load(a: Text, b: Text) -> Result[Text, FileError]:
    val (prefix, optional, tail) = with val group = tasks.scope():
        val first = group.spawn(() => files.read_text(a))
        val second = group.spawn(() => files.read_text(b))
        val last = group.spawn(() => files.read_bytes("binary"))
        (group.join(first)?, group.join(second), group.join(last))
    val suffix = match optional:
        case Ok(text):
            text
        case Err(_):
            "fallback"
    match tail:
        case Ok(data):
            return Ok(f"{prefix} {suffix} {data.byte_length()}")
        case Err(error):
            return Err(error)

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    match load(args[0], args[1]):
        case Ok(value):
            console.write_line(value)?
        case Err(_):
            console.write_line("required failed")?
    return Ok(ExitStatus(0))
]=])
function(test_optional)
    run(0 "first last 3\n" "^$" ${ARGN} a b)
    run(0 "first fallback 3\n" "^$" ${ARGN} a absent)
    run(0 "first fallback 3\n" "^$" ${ARGN} a binary)
    run(0 "required failed\n" "^$" ${ARGN} absent b)
endfunction()
foreach(mode start start-jit)
    test_optional("${CLI}" "${mode}" "${probe}")
endforeach()
run(0 "" "^$" "${CLI}" build "${probe}" "${dir}/optional")
test_optional("${dir}/optional")
set(note "${CMAKE_CURRENT_LIST_DIR}/../../examples/working/show_note.lang")
function(test_note)
    run(0 "first\nlast\n" "^$" ${ARGN} a b)
    run(0 "first\n" "^$" ${ARGN} a absent)
    run(1 "Note not found: absent\n" "^$" ${ARGN} absent b)
    run(1 "Invalid UTF-8 at byte 2\n" "^$" ${ARGN} a binary)
    run(2 "Usage: show-note NOTE SIGNATURE\n" "^$" ${ARGN})
endfunction()
foreach(mode start start-jit)
    test_note("${CLI}" "${mode}" "${note}")
endforeach()
run(0 "" "^$" "${CLI}" build "${note}" "${dir}/show-note")
test_note("${dir}/show-note")
file(REMOVE_RECURSE "${dir}")
