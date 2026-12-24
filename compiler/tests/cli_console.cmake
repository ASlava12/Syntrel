foreach(mode start start-jit)
    execute_process(COMMAND "${CLI}" "${mode}" "${SOURCE}" "Привет" "world" ""
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0" OR NOT out STREQUAL "Привет\nworld\n\n" OR NOT err STREQUAL "")
        message(FATAL_ERROR "Console output mismatch: ${mode} (${status}) ${out} ${err}")
    endif()
    if(UNIX)
        execute_process(COMMAND sh -c [=[exec 1>&-; exec "$@"]=] console "${CLI}" "${mode}" "${SOURCE}" "text"
            RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
        if(NOT status STREQUAL "1" OR NOT err MATCHES "ConsoleError.WriteFailed")
            message(FATAL_ERROR "Closed stdout did not produce typed Err: ${mode} (${status}) ${err}")
        endif()
    endif()
endforeach()
foreach(mode run jit)
    execute_process(COMMAND "${CLI}" "${mode}" "${SOURCE}" launch "[\"text\"]"
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0" OR NOT out MATCHES "ConsoleError.Unavailable" OR NOT err STREQUAL "")
        message(FATAL_ERROR "Named invocation should lack capability: ${mode} (${status}) ${out} ${err}")
    endif()
endforeach()

foreach(mode start start-jit)
    execute_process(COMMAND "${CLI}" "${mode}" "${TOOL}" --reverse "aé💡"
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "0" OR NOT out STREQUAL "💡éa\n" OR NOT err STREQUAL "")
        message(FATAL_ERROR "Unicode text tool mismatch: ${mode} (${status}) ${out} ${err}")
    endif()
    execute_process(COMMAND "${CLI}" "${mode}" "${TOOL}" --bad X
        RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT status STREQUAL "2" OR NOT out MATCHES "^Usage:" OR NOT err STREQUAL "")
        message(FATAL_ERROR "Text tool usage mismatch: ${mode} (${status}) ${out} ${err}")
    endif()
endforeach()
