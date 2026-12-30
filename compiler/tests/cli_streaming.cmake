string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/streaming-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 15)
    string(STRIP "${out}" out)
    if(NOT got STREQUAL "${status}" OR NOT out MATCHES "${output}" OR NOT err STREQUAL "")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()

set(arguments "${CMAKE_CURRENT_LIST_DIR}/fixtures/process_arguments.lsyn")
foreach(mode start start-jit)
    run(0 "^$" "${CLI}" "${mode}" "${arguments}" "${FIXTURE}")
endforeach()
run(0 "^$" "${CLI}" build "${arguments}" "${dir}/arguments")
run(0 "^$" "${dir}/arguments" "${FIXTURE}")

set(probe "${dir}/probe.lsyn")
file(WRITE "${probe}" [=[function pipeline(tool: Text) -> Result[ProcessPipelineOutput, ProcessPipelineError]:
    return process.pipeline([[tool]])

@entry
function main(args: List[Text]) -> Result[ExitStatus, ProcessPipelineError]:
    val tool = args[0]
    val cat = "/bin/cat"
    val big = process.pipeline([[tool, "large"], [cat], [tool, "count"]], 5000)?
    assert big.statuses.length() == 3
    for status in big.statuses:
        assert status == ProcessStatus.Exited(0)

    val binary = "a\0é".encode_utf8()
    val copied = process.pipeline([[cat], [cat]], 5000, stdin = binary)?
    assert copied.stdout == binary

    val small = process.pipeline([["/usr/bin/yes"], ["/usr/bin/head", "-n", "1"]], 5000)?
    assert small.stdout == "y\n".encode_utf8()
    assert small.statuses[0] == ProcessStatus.Signaled(13)
    assert small.statuses[1] == ProcessStatus.Exited(0)

    val mixed = process.pipeline([[tool, "raw"], [cat]], 5000)?
    assert mixed.statuses[0] == ProcessStatus.Exited(127)
    assert mixed.statuses[1] == ProcessStatus.Exited(0)
    assert mixed.stderr.byte_length() == 4
    assert mixed.stdout.byte_length() == 4

    match process.pipeline([], 5000):
        case Err(ProcessPipelineError.Empty):
            pass
        case Ok(_) | Err(_):
            return Ok(ExitStatus(11))
    match process.pipeline([[tool, "closed"], ["./missing"], [cat]], 5000):
        case Err(ProcessPipelineError.Stage(index, ProcessError.NotFound)):
            assert index == 1
        case Ok(_) | Err(_):
            return Ok(ExitStatus(12))
    match process.pipeline([[cat], [tool, "a", "\0"]], 5000):
        case Err(ProcessPipelineError.Stage(index, ProcessError.InvalidArgument(argument))):
            assert index == 1
            assert argument == 1
        case Ok(_) | Err(_):
            return Ok(ExitStatus(13))
    match process.pipeline([[tool, "closed"], [tool, "descendant", args[1]]], 300):
        case Err(ProcessPipelineError.Capture(ProcessError.TimedOut)):
            pass
        case Ok(_) | Err(_):
            return Ok(ExitStatus(14))
    match process.pipeline([[tool, "large"], [cat]], 5000):
        case Err(ProcessPipelineError.Capture(ProcessError.OutputLimit)):
            pass
        case Ok(_) | Err(_):
            return Ok(ExitStatus(15))
    return Ok(ExitStatus(0))
]=])
foreach(mode start start-jit)
    run(0 "^2097152$" "${CLI}" "${mode}" "${SOURCE}" "${FIXTURE}" large)
    run(0 "^$" "${CLI}" "${mode}" --blob-bytes 1048576 "${probe}" "${FIXTURE}" "${dir}/escaped")
endforeach()
foreach(mode run jit)
    run(0 "ProcessPipelineError.Unavailable" "${CLI}" "${mode}" "${probe}" pipeline "${FIXTURE}")
endforeach()
run(0 "^$" "${CLI}" build --blob-bytes 1048576 "${probe}" "${dir}/probe")
run(0 "^$" "${dir}/probe" "${FIXTURE}" "${dir}/escaped")
run(0 "^$" "${CLI}" build-bundle --blob-bytes 1048576 "${dir}/bundle" "probe=${probe}")
run(0 "^$" "${dir}/bundle/run" probe "${FIXTURE}" "${dir}/escaped")
run(0 "^$" sleep 2)
if(EXISTS "${dir}/escaped")
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "timeout left a descendant alive")
endif()
file(REMOVE_RECURSE "${dir}")
