string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/syntrel-capture-${id}")
file(MAKE_DIRECTORY "${dir}")
function(fail detail)
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "${detail}")
endfunction()
function(run status errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 8)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "" OR NOT err MATCHES "${errors}")
        fail("${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
function(expect_bytes name expected)
    file(READ "${dir}/${name}" actual HEX)
    if(NOT actual STREQUAL expected)
        fail("${name} differs from the expected binary data")
    endif()
endfunction()

string(REPEAT "o" 262144 text)
string(SHA256 expected_out "${text}")
string(REPEAT "e" 262144 text)
string(SHA256 expected_err "${text}")
unset(text)

function(capture_cases)
    run(37 "^$" ${ARGN} "${dir}/out" "${dir}/err" "${FIXTURE}" exact)
    file(SIZE "${dir}/out" size_out)
    file(SIZE "${dir}/err" size_err)
    if(NOT size_out EQUAL 524288 OR NOT size_err EQUAL 524288)
        fail("capture truncated output at the exact limit")
    endif()
    run(37 "^$" ${ARGN} "${dir}/out" "${dir}/err" "${FIXTURE}" split)
    file(SHA256 "${dir}/out" actual_out)
    file(SHA256 "${dir}/err" actual_err)
    if(NOT actual_out STREQUAL expected_out OR NOT actual_err STREQUAL expected_err)
        fail("large stdout or stderr is incomplete")
    endif()
    run(1 "CaptureLogError.Process" ${ARGN} "${dir}/out" "${dir}/err" "${FIXTURE}" limit)
    file(SHA256 "${dir}/out" actual_out)
    file(SHA256 "${dir}/err" actual_err)
    if(NOT actual_out STREQUAL expected_out OR NOT actual_err STREQUAL expected_err)
        fail("failed capture changed a log")
    endif()

    run(127 "^$" sh -c [=[exec 8</dev/null && exec "$@" </dev/zero]=] descriptor
        ${ARGN} "${dir}/out" "${dir}/err" "${FIXTURE}" raw)
    expect_bytes(out "0061ff0a")
    expect_bytes(err "6200fe0a")
    run(125 "^$" ${ARGN} "${dir}/out" "${dir}/err" "${FIXTURE}" signal)
    expect_bytes(out "")
    expect_bytes(err "")
endfunction()

capture_cases("${CLI}" start --blob-bytes 524288 "${SOURCE}")
capture_cases("${CLI}" start-jit --blob-bytes 524288 "${SOURCE}")
run(0 "^$" "${CLI}" build --blob-bytes 524288 "${SOURCE}" "${dir}/capture-log")
capture_cases("${dir}/capture-log")
run(127 "^$" sh -c [=[exec "$@" 0<&- 1>&- 2>&-]=] closed
    "${dir}/capture-log" "${dir}/out" "${dir}/err" "${FIXTURE}" raw)
expect_bytes(out "0061ff0a")
expect_bytes(err "6200fe0a")

run(0 "^$" "${CLI}" build-bundle --blob-bytes 524288 "${dir}/bundle" "capture=${SOURCE}")
capture_cases("${dir}/bundle/run" capture)

run(0 "^$" "${CLI}" start "${SOURCE}" "${dir}/out" "${dir}/err" "${FIXTURE}" limit)
file(SIZE "${dir}/err" size_err)
if(NOT size_err EQUAL 524289)
    fail("default capture truncated stderr")
endif()
execute_process(COMMAND "${FIXTURE}" produce OUTPUT_FILE "${dir}/expected" RESULT_VARIABLE produced)
if(NOT produced STREQUAL "0")
    fail("failed to produce input")
endif()
file(SHA256 "${dir}/expected" expected_binary)
function(pipeline_cases)
    file(REMOVE "${dir}/result")
    run(0 "^$" ${ARGN} "${dir}/result" "${FIXTURE}" "${FIXTURE}" produce)
    file(SHA256 "${dir}/result" actual)
    if(NOT actual STREQUAL expected_binary)
        fail("binary data changed in transit")
    endif()
    run(23 "^$" ${ARGN} "${dir}/result" "${FIXTURE}" "${dir}/absent" reject)
    file(SHA256 "${dir}/result" actual)
    if(NOT actual STREQUAL expected_binary)
        fail("failed producer changed output")
    endif()
endfunction()
pipeline_cases("${CLI}" start "${PIPELINE}")
pipeline_cases("${CLI}" start-jit "${PIPELINE}")
run(0 "^$" "${CLI}" build "${PIPELINE}" "${dir}/pipeline")
pipeline_cases("${dir}/pipeline")
run(0 "^$" "${CLI}" build-bundle "${dir}/pipes" "pipe=${PIPELINE}")
pipeline_cases("${dir}/pipes/run" pipe)

set(defaults "${CMAKE_CURRENT_LIST_DIR}/fixtures/process_defaults.lsyn")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" "${defaults}")
endforeach()
foreach(opt -O0 -O2)
    run(0 "^$" "${CLI}" build "${opt}" "${defaults}" "${dir}/defaults")
    run(0 "^$" "${dir}/defaults")
endforeach()
run(0 "^$" "${CLI}" build-bundle "${dir}/optional" "app=${defaults}")
run(0 "^$" "${dir}/optional/run" app)

set(probe "${dir}/probe.lsyn")
file(WRITE "${probe}" [=[function unavailable(tool: Text) -> Result[ProcessOutput, ProcessError]:
    return process.capture(tool)

@entry
function probe(args: List[Text]) -> Result[ExitStatus, ProcessError]:
    if args[0] == "feed":
        val producer = process.capture(args[1], ["produce"], 5000)?
        val consumer = process.capture(args[1], args[2:], 300, stdin = producer.stdout)?
        match consumer.status:
            case ProcessStatus.Exited(code):
                if args[2] == "reject":
                    assert consumer.stdout == "done".encode_utf8()
                return Ok(ExitStatus(code))
            case ProcessStatus.Signaled(_):
                return Ok(ExitStatus(125))

    if args[0] == "argv":
        val captured = process.capture(args[1], ["argv", "", "$(literal)", "two words"], 5000)?
        match captured.status:
            case ProcessStatus.Exited(code):
                return Ok(ExitStatus(code))
            case ProcessStatus.Signaled(_):
                return Ok(ExitStatus(125))

    if args[0] == "argument":
        val nul = "\0"
        match process.capture(args[1], ["argv", nul], 5000):
            case Err(ProcessError.InvalidArgument(index)):
                if index == 1:
                    return Ok(ExitStatus(0))
            case Ok(_) | Err(_):
                pass
        return Ok(ExitStatus(3))

    val milliseconds: UInt[32] = match args[0]:
        case "zero":
            0
        case _:
            300
    val outcome = process.capture(args[1], args[2:], milliseconds)?
    return Ok(ExitStatus(3))
]=])
foreach(mode start start-jit)
    run(23 "^$" "${CLI}" "${mode}" "${probe}" feed "${FIXTURE}" reject)
    run(1 "ProcessError.TimedOut" "${CLI}" "${mode}" "${probe}" feed "${FIXTURE}" closed)
    run(0 "^$" "${CLI}" "${mode}" "${probe}" argv "${FIXTURE}")
    run(0 "^$" "${CLI}" "${mode}" "${probe}" argument "${FIXTURE}")
    run(1 "ProcessError.TimedOut" "${CLI}" "${mode}" "${probe}" zero "${FIXTURE}" raw)
    run(1 "ProcessError.TimedOut" "${CLI}" "${mode}" "${probe}" timeout "${FIXTURE}" closed)
    run(1 "ProcessError.NotFound" "${CLI}" "${mode}" "${probe}" missing sh)
    run(1 "ProcessError.OutputLimit" "${CLI}" "${mode}" --blob-bytes 524288 "${probe}" limit "${FIXTURE}" limit)
endforeach()
run(0 "^$" "${CLI}" build "${probe}" "${dir}/probe")
run(1 "ProcessError.TimedOut" "${dir}/probe" timeout "${FIXTURE}" descendant "${dir}/escaped")
run(0 "^$" "${dir}/probe" feed "${FIXTURE}" inherited "${dir}/inherited")
run(0 "^$" sleep 2)
file(SHA256 "${dir}/inherited" received)
if(NOT received STREQUAL expected_binary)
    fail("inherited stdin was truncated when the direct child exited")
endif()
if(EXISTS "${dir}/escaped")
    fail("timeout left a child-group descendant running")
endif()

foreach(mode run jit)
    execute_process(COMMAND "${CLI}" "${mode}" "${probe}" unavailable "${FIXTURE}"
        RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 8)
    if(NOT got STREQUAL "0" OR NOT out MATCHES "ProcessError.Unavailable" OR NOT err STREQUAL "")
        fail("named ${mode} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endforeach()

run(0 "^$" "${CLI}" build-component "${probe}" unavailable "${dir}/capture.lib")
execute_process(COMMAND "${CLI}" run-component "${probe}" unavailable "${dir}/capture.lib" "${FIXTURE}"
    RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 8)
if(NOT got STREQUAL "0" OR NOT out MATCHES "ProcessError.Unavailable" OR NOT err STREQUAL "")
    fail("component returned ${got}, stdout [${out}], stderr [${err}]")
endif()
execute_process(COMMAND "${NM}" "${dir}/capture.lib" RESULT_VARIABLE symbols_status OUTPUT_VARIABLE symbols)
if(NOT symbols_status STREQUAL "0" OR symbols MATCHES "syntrel_child_capture")
    fail("packed component linked the process runtime")
endif()

# A source module named process owns its own capture symbol.
file(WRITE "${dir}/process.lsyn" [=[module process

public function capture() -> UInt[8]:
    return 17
]=])
file(WRITE "${dir}/shadow.lsyn" [=[import process

@entry
function main() -> ExitStatus:
    effects []
    return ExitStatus(process.capture())
]=])
run(17 "^$" "${CLI}" start-jit "${dir}/shadow.lsyn")

set(budget "${dir}/attempts.lsyn")
file(WRITE "${budget}" [=[function attempt(tool: Text) -> Bool:
    match process.capture(tool, [], 0):
        case Err(ProcessError.TimedOut):
            return true
        case Ok(_) | Err(_):
            return false

function invoke(check: (Text) -> Bool effects [io], tool: Text) -> Bool:
    return check(tool)

@entry
function main(args: List[Text]) -> Result[ExitStatus, ProcessError]:
    for _ in range(0, 128):
        assert invoke(attempt, args[0])
    if args.length() == 1:
        return Ok(ExitStatus(0))
    if args[1] == "again":
        assert invoke(attempt, args[0])
        return Ok(ExitStatus(0))
    val output = process.capture(args[0], ["descendant", args[1]], 5000)?
    return Ok(ExitStatus(3))
]=])
function(check_budget)
    run(0 "^$" ${ARGN} "${FIXTURE}")
    run(1 "E_LIMIT.*process capture attempt budget exhausted" ${ARGN} "${FIXTURE}" "${dir}/unexpected")
    if(EXISTS "${dir}/unexpected")
        fail("process launched after attempts were exhausted")
    endif()
endfunction()
check_budget("${CLI}" start --process-attempts 128 "${budget}")
check_budget("${CLI}" start-jit --process-attempts 128 "${budget}")
run(0 "^$" "${CLI}" build --process-attempts 128 "${budget}" "${dir}/budget")
check_budget("${dir}/budget")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" "${budget}" "${FIXTURE}" again)
endforeach()
run(0 "^$" "${CLI}" build "${budget}" "${dir}/normal")
run(0 "^$" "${dir}/normal" "${FIXTURE}" again)

set(shared "${dir}/shared.lsyn")
file(WRITE "${shared}" [=[@entry
function main(args: List[Text]) -> Result[ExitStatus, ProcessPipelineError]:
    for _ in range(0, 127):
        match process.capture(args[0], [], 0):
            case Err(ProcessError.TimedOut):
                pass
            case Ok(_) | Err(_):
                return Ok(ExitStatus(4))
    if args.length() == 1:
        val last = process.pipeline([[args[0], "raw"]], 5000)?
        assert last.statuses[0] == ProcessStatus.Exited(127)
        return Ok(ExitStatus(0))
    val over = process.pipeline([[args[0], "descendant", args[1]], ["/bin/cat"]], 5000)?
    return Ok(ExitStatus(5))
]=])
check_budget("${CLI}" start --process-attempts 128 "${shared}")
check_budget("${CLI}" start-jit --process-attempts 128 "${shared}")
run(0 "^$" "${CLI}" build --process-attempts 128 "${shared}" "${dir}/shared")
check_budget("${dir}/shared")

set(pure "${dir}/pure.lsyn")
file(WRITE "${pure}" [=[function pure(path: Text) -> Result[ProcessOutput, ProcessError]:
    effects []
    return process.capture(path)
]=])
run(1 "E_EFFECT" "${CLI}" check "${pure}")
function(reject diagnostic expression)
    file(WRITE "${dir}/reject.lsyn" "${expression}\n")
    run(1 "${diagnostic}" "${CLI}" check "${dir}/reject.lsyn")
endfunction()
reject("E_MUST_USE" [=[process.capture("/bin/echo")]=])
reject("E_MUST_USE" [=[process.pipeline([["/bin/cat"]])]=])
reject("E_ARGUMENT" [=[ignore process.capture(timeout_ms = 100)]=])
reject("E_ARGUMENT" [=[ignore process.pipeline(stdin = b"x")]=])
reject("E_ARGUMENT" [=[ignore process.capture("/bin/cat", [], 1, timeout_ms = 2)]=])
reject("E_ARGUMENT" [=[ignore process.pipeline([], stdin = b"", stdin = b"")]=])
reject("E_TYPE" [=[ignore process.pipeline([], timeout_ms = true)]=])
reject("E_TYPE" [=[ignore process.capture("/bin/cat", stdin = "text")]=])
reject("E_TYPE" [=[ignore process.capture("/bin/cat", timeout_ms = Some(true))]=])
reject("E_MUST_USE" [=[process.capture("/bin/echo", [], 1000)]=])
reject("E_ARGUMENT" [=[val x = process.capture("/bin/echo", [], timeout = 1000)]=])
reject("E_TYPE" [=[val x = process.capture("/bin/echo", [1], 1000)]=])
reject("E_TYPE" [=[val x = process.capture("/bin/cat", [], 1000, stdin = "text")]=])
reject("E_LITERAL" [=[val x = process.capture("/bin/echo", [], -1)]=])
reject("E_MUST_USE" [=[process.pipeline([["/bin/cat"]], 1000)]=])
reject("E_TYPE" [=[val x = process.pipeline(["/bin/cat"], 1000)]=])
reject("E_TYPE" [=[val x = process.pipeline([["/bin/cat"]], 1000, stdin = "text")]=])
reject("E_TYPE" [=[ignore process.capture("/bin/cat", max_output_bytes = true)]=])
reject("E_TYPE" [=[ignore process.pipeline([], max_output_bytes = "10")]=])
file(REMOVE_RECURSE "${dir}")
