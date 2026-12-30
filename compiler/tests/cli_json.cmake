string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/json-${id}")
file(MAKE_DIRECTORY "${dir}")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${dir}/left" "12\n")
file(WRITE "${dir}/right" "-4")
file(WRITE "${dir}/empty" "")
function(stats)
    run(0 "{\"count\":2,\"total\":8,\"mean\":{\"numerator\":8,\"denominator\":2}}\n" "^$" ${ARGN} --json left right)
    run(0 "{\"count\":0,\"total\":0,\"mean\":null}\n" "^$" ${ARGN} --json empty)
endfunction()
foreach(mode start start-jit)
    stats("${CLI}" "${mode}" "${SOURCE}")
endforeach()
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/stats")
stats("${dir}/stats")

file(WRITE "${dir}/model.lsyn" [=[module model

@derive(Serialize)
public struct Envelope[T]:
    @wire_name("a\"b")
    label: Text
    payload: T
    active: Bool
    sequence: Wrapping[UInt[8]]
]=])
file(WRITE "${dir}/probe.lsyn" [=[import std.json as codec
from model import Envelope

@derive(Serialize)
struct Empty:
    pass

function report() -> Result[Text, codec.JsonError]:
    effects []
    val nums = Array::[Int, 3](1, 0, -340282366920938463463374607431768211456)
    val rows = [Some(nums), None]
    val box = Envelope("ёж\n\0\t\"\\🙂", rows, true, 255)
    return codec.encode(box)

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    match report():
        case Ok(output):
            console.write_line(output)?
        case Err(_):
            return Ok(ExitStatus(1))
    match codec.encode(Empty()):
        case Ok(value):
            assert value == "{}"
        case Err(_):
            return Ok(ExitStatus(2))
    match codec.encode([0.25, -0.5]):
        case Ok(value):
            assert value == "[0.25,-0.5]"
        case Err(_):
            return Ok(ExitStatus(3))
    for value in [1.0 / 0.0, 0.0 / 0.0]:
        match codec.encode([value]):
            case Err(codec.JsonError.NonFinite):
                pass
            case Ok(_) | Err(_):
                return Ok(ExitStatus(4))
    return Ok(ExitStatus(0))
]=])
set(expected [=[{"a\"b":"ёж\u000a\u0000\u0009\"\\🙂","payload":[[1,0,-340282366920938463463374607431768211456],null],"active":true,"sequence":255}
]=])
foreach(mode start start-jit)
    run(0 "${expected}" "^$" "${CLI}" "${mode}" probe.lsyn)
endforeach()
run(0 "" "^$" "${CLI}" build probe.lsyn "${dir}/probe")
run(0 "${expected}" "^$" "${dir}/probe")
function(reject message body)
    file(WRITE "${dir}/reject.lsyn" "from std import json\n${body}\n")
    run(1 "" "${message}" "${CLI}" check reject.lsyn)
endfunction()
reject("E_DERIVE.*duplicate" [=[@derive(Serialize)
struct Bad:
    key: Int
    @wire_name("key")
    second: Bool]=])
reject("E_DERIVE.*requires" [=[struct Bad:
    @wire_name("key")
    second: Bool]=])
reject("E_DERIVE.*requires @derive" [=[struct Secret:
    key: Int
function leak(value: Secret) -> Result[Text, json.JsonError]:
    return json.encode(value)]=])
reject("E_DERIVE.*Bytes.*reject.lsyn:4" [=[@derive(Serialize)
struct Bad:
    raw: List[Option[Bytes]]
function leak(value: Bad) -> Result[Text, json.JsonError]:
    return json.encode(value)]=])
file(REMOVE_RECURSE "${dir}")
