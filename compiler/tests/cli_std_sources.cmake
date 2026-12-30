string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/std-sources-${id}")
file(MAKE_DIRECTORY "${dir}/std")
function(run status output errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err
        WORKING_DIRECTORY "${dir}" TIMEOUT 30)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "${output}" OR NOT err MATCHES "${errors}")
        file(REMOVE_RECURSE "${dir}")
        message(FATAL_ERROR "${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
file(WRITE "${dir}/left" "　+12 \r\n\t\n")
file(WRITE "${dir}/right" "-4")
file(WRITE "${dir}/empty" "  \r\n\t")
file(WRITE "${dir}/bad" "1\r\n\r3\n - ")
file(WRITE "${dir}/big" "-340282366920938463463374607431768211456")
string(REPEAT "9" 4096 digits)
file(WRITE "${dir}/exact" "${digits}")
file(WRITE "${dir}/long" "${digits}0")
string(ASCII 255 invalid_byte)
file(WRITE "${dir}/broken" "oops\n${invalid_byte}\n")
file(WRITE "${dir}/mixed" "1\r2\r\n\r\n3\r-\r4x")
string(REPEAT "1\n" 2500 rows)
file(WRITE "${dir}/many" "${rows}")
function(stats)
    run(1 "Cannot read broken\n" "^$" ${ARGN} broken)
    run(2 "mixed:5: invalid integer\n" "^$" ${ARGN} mixed)
    run(0 "Count: 2\nSum: 8\nMean: 8/2\n" "^$" ${ARGN} left right)
    run(0 "Count: 0\nSum: 0\nNo measurements\n" "^$" ${ARGN} empty)
    run(0 "Count: 1\nSum: -340282366920938463463374607431768211456\nMean: -340282366920938463463374607431768211456/1\n" "^$" ${ARGN} big)
    run(2 "bad:4: invalid integer\n" "^$" ${ARGN} left bad)
    run(0 "Count: 1\nSum: ${digits}\nMean: ${digits}/1\n" "^$" ${ARGN} exact)
    run(0 "Count: 1\nSum: ${digits}0\nMean: ${digits}0/1\n" "^$" ${ARGN} long)
    run(1 "Cannot read missing\n" "^$" ${ARGN} missing)
endfunction()
stats("${CLI}" start "${SOURCE}")
stats("${CLI}" start-jit "${SOURCE}")
run(0 "" "^$" "${CLI}" build "${SOURCE}" "${dir}/stats")
stats("${dir}/stats")

# The complete input exceeds the byte limit, each individual line fits.
run(0 "" "^$" "${CLI}" build --blob-bytes 4096 "${SOURCE}" "${dir}/stream")
set(summary "Count: 2500\nSum: 2500\nMean: 2500/2500\n")
foreach(mode start start-jit)
    run(0 "${summary}" "^$" "${CLI}" "${mode}" --blob-bytes 4096 "${SOURCE}" many)
endforeach()
run(0 "${summary}" "^$" "${dir}/stream" many)

# Imported modules are available outside the compiler tree. Both import
# spellings share one copy, and a local file cannot replace std.text.
file(WRITE "${dir}/std/text.lsyn" "invalid local file")
file(WRITE "${dir}/probe.lsyn" [=[from std import text as strings
import std.text
from std.numbers import parse_int, IntParseError

function collect(lines: strings.Lines) -> List[Text]:
    var items: List[Text] = []
    for line in lines:
        items.append(line)
    return items

function fields(parts: text.Split) -> List[Text]:
    var items: List[Text] = []
    for field in parts:
        items.append(field)
    return items

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    assert ",".join([]) == ""
    assert "ignored".join(["один"]) == "один"
    assert b"\xff".join([b"\x00", b"", b"ab"]) == b"\x00\xff\xffab"
    assert b"".join([]) == b""
    assert "🍏⇒".join(fields(text.split("🍏⇒x🍏⇒🍏⇒ё🍏⇒", "🍏⇒"))) == "🍏⇒x🍏⇒🍏⇒ё🍏⇒"
    assert text.join(["a", "", "б"], "\0") == "a\0\0б"
    var many: List[Text] = []
    for i in range(300):
        many.append("abc")
    assert "-".join(many).byte_length() == 1199
    assert many.length() == 300
    assert fields(text.split("", ",")) == [""]
    assert fields(text.split("", "")) == [""]
    assert fields(text.split("abc", "")) == ["abc"]
    assert fields(text.split("abc", "::")) == ["abc"]
    assert fields(text.split("ababa", "aba")) == ["", "ba"]
    assert fields(text.split("α\0\0β\0", "\0")) == ["α", "", "β", ""]
    val parts = text.split("🍏⇒x🍏⇒🍏⇒ё🍏⇒", "🍏⇒")
    assert fields(parts) == ["", "x", "", "ё", ""]
    assert fields(parts) == ["", "x", "", "ё", ""]
    match parts.next():
        case Some(("", rest)):
            assert fields(rest) == ["x", "", "ё", ""]
        case _:
            assert false
    assert collect(text.lines("")) == []
    assert collect(strings.lines("\n\r\n")) == ["", ""]
    assert collect(text.lines("a\rб\r\n🙂\n")) == ["a", "б", "🙂"]
    assert text.trim(" α β　") == "α β"
    assert strings.trim("\t\r\n") == ""
    for (raw, expected) in [("-000", 0), ("+123", 123)]:
        match parse_int(raw):
            case Ok(number):
                assert number == expected
            case Err(_):
                return Ok(ExitStatus(3))
    for invalid in ["", "+", "-", " 1", "2 ", "3_4", "٤", "1.0", "1\0"]:
        match parse_int(invalid):
            case Err(IntParseError.InvalidSyntax):
                pass
            case Ok(_) | Err(_):
                return Ok(ExitStatus(4))
    return Ok(ExitStatus(0))
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" probe.lsyn)
endforeach()
run(0 "" "^$" "${CLI}" build probe.lsyn "${dir}/probe")
run(0 "" "^$" "${dir}/probe")
file(WRITE "${dir}/join.lsyn" [=[@entry
function main() -> Result[ExitStatus, ConsoleError]:
    val joined = "--".join(["ab", "", "cd"])
    assert joined.byte_length() == 8
    return Ok(ExitStatus(0))
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" --blob-bytes 8 join.lsyn)
    run(1 "" "E_LIMIT.*exceeds byte budget" "${CLI}" "${mode}" --blob-bytes 7 join.lsyn)
    run(1 "" "E_LIMIT.*live payload" "${CLI}" "${mode}" --blob-live-bytes 14 join.lsyn)
endforeach()
run(0 "" "^$" "${CLI}" build --blob-bytes 8 join.lsyn "${dir}/join-ok")
run(0 "" "^$" "${dir}/join-ok")
run(0 "" "^$" "${CLI}" build --blob-bytes 7 join.lsyn "${dir}/join-limit")
run(1 "" "E_LIMIT.*exceeds byte budget" "${dir}/join-limit")
# A fully materialized traversal would exceed the execution budget here.
string(REPEAT "x\n" 70000 tail)
file(WRITE "${dir}/many" "first\n${tail}")
file(WRITE "${dir}/early.lsyn" [=[from std.text import lines, split

@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val content = files.read_text(args[0])?
    for field in split(content, "\n"):
        assert field == "first"
        break
    for line in lines(content):
        assert line == "first"
        return Ok(ExitStatus(0))
    return Ok(ExitStatus(3))
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" early.lsyn many)
endforeach()
run(0 "" "^$" "${CLI}" build early.lsyn "${dir}/early")
run(0 "" "^$" "${dir}/early" many)
# Streaming through the entire input must fit even a one-element list budget.
file(WRITE "${dir}/stream.lsyn" [=[from std import text

@entry
function main() -> Result[ExitStatus, ConsoleError]:
    var count = 0
    for part in text.split("a::b::::c::", "::"):
        if count == 2 or count == 4:
            assert part.is_empty()
        count += 1
    assert count == 5
    return Ok(ExitStatus(0))
]=])
foreach(mode start start-jit)
    run(0 "" "^$" "${CLI}" "${mode}" --list-elements 1 stream.lsyn)
endforeach()
run(0 "" "^$" "${CLI}" build --list-elements 1 stream.lsyn "${dir}/stream")
run(0 "" "^$" "${dir}/stream")
file(WRITE "${dir}/private.lsyn" "from std.json import quote\n")
run(1 "" "E_VISIBILITY" "${CLI}" check private.lsyn)
file(REMOVE_RECURSE "${dir}")
