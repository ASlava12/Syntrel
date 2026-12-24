string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef id)
set(dir "${BUILD_ROOT}/new-lang-files-${id}")
file(MAKE_DIRECTORY "${dir}/directory" "${dir}/write-search")
function(fail detail)
    file(CHMOD "${dir}/write-search" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    file(REMOVE_RECURSE "${dir}")
    message(FATAL_ERROR "${detail}")
endfunction()
function(run status errors)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    if(NOT got STREQUAL "${status}" OR NOT out STREQUAL "" OR NOT err MATCHES "${errors}")
        fail("${ARGN} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endfunction()
function(same first second)
    file(SHA256 "${first}" expected)
    file(SHA256 "${second}" actual)
    if(NOT actual STREQUAL expected)
        fail("${second} differs from ${first}")
    endif()
endfunction()

set(binary "${dir}/binary")
set(utf8 "${dir}/text")
set(target "${dir}/out")
set(fifo "${dir}/fifo")
file(WRITE "${utf8}" "été\r\n💡\n")
file(WRITE "${dir}/empty" "")
file(CHMOD "${dir}/write-search" PERMISSIONS OWNER_WRITE OWNER_EXECUTE)
run(0 "^$" mkfifo "${fifo}")
file(CREATE_LINK "cycle" "${dir}/cycle" SYMBOLIC)
execute_process(COMMAND sh -c [=[printf 'ab\377\000c']=] OUTPUT_FILE "${binary}" RESULT_VARIABLE binary_status)
if(NOT binary_status STREQUAL "0")
    fail("could not create binary fixture")
endif()
# Sparse files exercise per-value limits without allocating megabytes of disk space.
run(0 "^$" dd if=/dev/null "of=${dir}/small" bs=1 count=0 seek=2097152 status=none)
run(0 "^$" dd if=/dev/null "of=${dir}/exact" bs=1 count=0 seek=4194304 status=none)
run(0 "^$" dd if=/dev/null "of=${dir}/large" bs=1 count=0 seek=8388609 status=none)
run(0 "^$" dd if=/dev/null "of=${dir}/oversize" bs=1 count=0 seek=67108865 status=none)

function(copy_cases)
    run(2 "^$" ${ARGN})
    run(0 "^$" ${ARGN} "${binary}" "${target}")
    same("${binary}" "${target}")
    run(0 "^$" ${ARGN} "${binary}" "${target}" --sync-data)
    same("${binary}" "${target}")
    run(2 "^$" ${ARGN} "${binary}" "${target}" --sync-data --sync-data)
    run(1 "FileError.InvalidUtf8" ${ARGN} "${binary}" "${target}" --text --sync-data)
    run(1 "FileError.InvalidUtf8" ${ARGN} "${binary}" "${target}" --text)
    run(1 "FileError.NotFound" ${ARGN} "${dir}/missing" "${target}")
    run(1 "FileError.InvalidPath" ${ARGN} "${dir}/cycle" "${target}")
    run(1 "FileError.NotRegular" ${ARGN} "${fifo}" "${target}")
    run(1 "FileError.NotRegular" ${ARGN} "${dir}/directory" "${target}")
    run(1 "FileError.TooLarge" ${ARGN} "${dir}/oversize" "${target}")
    same("${binary}" "${target}")

    run(0 "^$" ${ARGN} "${dir}/large" "${target}")
    same("${dir}/large" "${target}")
    run(0 "^$" ${ARGN} "${dir}/small" "${target}")
    same("${dir}/small" "${target}")
    run(1 "FileError.TooLarge" sh -c [=[ulimit -f 1 && exec "$@"]=] limit ${ARGN} "${dir}/small" "${target}")
    same("${dir}/small" "${target}")
    run(0 "^$" ${ARGN} "${utf8}" "${target}" --sync-data --text)
    same("${utf8}" "${target}")
    run(0 "^$" ${ARGN} "${dir}/empty" "${target}" --sync-data)
    same("${dir}/empty" "${target}")
    run(0 "^$" ${ARGN} "${dir}/empty" "${target}")
    same("${dir}/empty" "${target}")

    # Atomic replacement targets the symlink's entry, preserving its referent.
    file(REMOVE "${target}")
    file(CREATE_LINK "${binary}" "${target}" SYMBOLIC)
    run(0 "^$" ${ARGN} "${utf8}" "${target}" --text)
    if(IS_SYMLINK "${target}")
        fail("write followed the destination symlink")
    endif()
    same("${utf8}" "${target}")
    file(READ "${binary}" original HEX)
    if(NOT original STREQUAL "6162ff0063")
        fail("write changed the symlink referent")
    endif()
    run(1 "FileError.NotRegular" ${ARGN} "${utf8}" "${dir}/directory")
    run(0 "^$" ${ARGN} "${binary}" "${dir}/write-search/out")
    same("${binary}" "${dir}/write-search/out")
    file(GLOB partial "${dir}/.new-lang-write-*")
    if(partial)
        fail("failed rename left temporary files")
    endif()
endfunction()

copy_cases("${CLI}" start --blob-bytes 67108864 "${SOURCE}")
copy_cases("${CLI}" start-jit --blob-bytes 67108864 "${SOURCE}")
run(0 "^$" "${CLI}" build --blob-bytes 67108864 "${SOURCE}" "${dir}/file-copy")
copy_cases("${dir}/file-copy")
run(0 "^$" "${CLI}" build-bundle --blob-bytes 67108864 "${dir}/bundle" "copy=${SOURCE}")
copy_cases("${dir}/bundle/run" copy)

set(sync_probe "${dir}/sync.lang")
foreach(bad IN ITEMS "sync_data = 1" "sync_data = \"yes\"")
    file(WRITE "${sync_probe}" "ignore files.write_text(\"p\", \"v\", ${bad})\n")
    run(1 "E_TYPE" "${CLI}" check "${sync_probe}")
endforeach()
foreach(bad IN ITEMS "flush = true" "true, false")
    file(WRITE "${sync_probe}" "ignore files.write_bytes(\"p\", b\"v\", ${bad})\n")
    run(1 "E_ARGUMENT" "${CLI}" check "${sync_probe}")
endforeach()

# The third argument has an observable effect. Exactly three bytes cover the
# one-byte marker (legacy ABI) plus the two-byte synchronized text.
file(WRITE "${sync_probe}" [=[function choose(path: Text) -> Bool:
    ignore files.write_bytes(path, b"x")
    return true

@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    files.write_text(path = args[0], data = "я", sync_data = choose(args[1]))?
    return Ok(ExitStatus(0))
]=])
function(sync_case)
    file(WRITE "${target}" "before")
    file(REMOVE "${dir}/marker")
    run(0 "^$" ${ARGN} "${target}" "${dir}/marker")
    file(READ "${target}" value)
    file(READ "${dir}/marker" marker)
    if(NOT value STREQUAL "я" OR NOT marker STREQUAL "x")
        fail("sync_data expression lost its effect or changed output")
    endif()
endfunction()
foreach(mode start start-jit)
    sync_case("${CLI}" "${mode}" --file-io-bytes 3 "${sync_probe}")
endforeach()
run(0 "^$" "${CLI}" build --file-io-bytes 3 "${sync_probe}" "${dir}/sync")
sync_case("${dir}/sync")
run(0 "^$" "${CLI}" build-bundle --file-io-bytes 3 "${dir}/sync-bundle" "copy=${sync_probe}")
sync_case("${dir}/sync-bundle/run" copy)

# Code can recover the UTF-8 byte position. Named execution has no file access.
set(probe "${dir}/probe.lang")
file(WRITE "${probe}" [=[function read(path: Text) -> Result[Text, FileError]:
    return files.read_text(path)

@entry
function probe(args: List[Text]) -> ExitStatus:
    match read(args[0]):
        case Ok(_):
            return ExitStatus(0)
        case Err(FileError.InvalidUtf8(offset)):
            if offset == 2:
                return ExitStatus(0)
        case _:
            pass
    return ExitStatus(3)
]=])
run(0 "^$" "${CLI}" start "${probe}" "${binary}")
run(0 "^$" "${CLI}" start-jit "${probe}" "${binary}")
run(0 "^$" "${CLI}" start "${probe}" "${dir}/exact")
run(0 "^$" "${CLI}" start-jit "${probe}" "${dir}/exact")
foreach(mode run jit)
    execute_process(COMMAND "${CLI}" "${mode}" "${probe}" read "${utf8}" RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    if(NOT got STREQUAL "0" OR NOT out MATCHES "FileError.Unavailable" OR NOT err STREQUAL "")
        fail("named ${mode} returned ${got}, stdout [${out}], stderr [${err}]")
    endif()
endforeach()
run(0 "^$" "${CLI}" build-component "${probe}" read "${dir}/probe.lib")
execute_process(COMMAND "${NM}" "${dir}/probe.lib" RESULT_VARIABLE symbols_status OUTPUT_VARIABLE symbols ERROR_VARIABLE symbols_err)
if(NOT symbols_status STREQUAL "0" OR symbols MATCHES "new_lang_files_")
    fail("named component file runtime inventory failed [${symbols_err}]")
endif()
execute_process(COMMAND "${CLI}" run-component "${probe}" read "${dir}/probe.lib" "${utf8}"
    RESULT_VARIABLE got OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
if(NOT got STREQUAL "0" OR NOT out MATCHES "FileError.Unavailable" OR NOT err STREQUAL "")
    fail("named component returned ${got}, stdout [${out}], stderr [${err}]")
endif()

set(budget "${dir}/budget.lang")
file(WRITE "${budget}" [=[function transfer(writer: (Text) -> Result[Unit, FileError] effects [io], destination: Text) -> Result[Unit, FileError]:
    return writer(destination)

@entry
function spend(args: List[Text]) -> Result[ExitStatus, FileError]:
    val data = files.read_bytes(args[0])?
    val writer: (Text) -> Result[Unit, FileError] effects [io] = path => files.write_bytes(path, data)
    for _ in [0, 1, 2, 3, 4, 5, 6]:
        transfer(writer, args[1])?
    transfer(writer, args[2])?
    return Ok(ExitStatus(0))
]=])
function(budget_case)
    file(WRITE "${target}" "before")
    file(WRITE "${dir}/guard" "preserve")
    run(1 "E_LIMIT.*file I/O byte budget exhausted" ${ARGN} "${dir}/small" "${target}" "${dir}/guard")
    same("${dir}/small" "${target}")
    file(READ "${dir}/guard" guard)
    if(NOT guard STREQUAL "preserve")
        fail("write exceeded budget and reached destination")
    endif()
endfunction()
budget_case("${CLI}" start --file-io-bytes 16777216 "${budget}")
budget_case("${CLI}" start-jit --file-io-bytes 16777216 "${budget}")
run(0 "^$" "${CLI}" build --file-io-bytes 16777216 "${budget}" "${dir}/file-budget")
budget_case("${dir}/file-budget")

# Two readers use 8 MiB each. A pure sibling must not reserve file bytes.
run(0 "^$" dd if=/dev/null "of=${dir}/chunk" bs=1 count=0 seek=524288 status=none)
set(worker_budget "${dir}/worker-budget.lang")
file(WRITE "${worker_budget}" [=[function measure(path: Text) -> Result[UInt[64], FileError]:
    val data = files.read_bytes(path)?
    return Ok(data.byte_length())

function scan(path: Text) -> Result[UInt[64], FileError]:
    var n: UInt[64] = 0
    var i = 0
    while i < 16:
        n += measure(path)?
        i += 1
    return Ok(n)

function pure() -> Bool:
    return true

@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val path = args[0]
    val (a, ok, b) = with val group = tasks.scope():
        val first = group.spawn(() => scan(path))
        val second = group.spawn(() => pure())
        val third = group.spawn(() => scan(path))
        (group.join(first)?, group.join(second), group.join(third)?)
    assert a == 8388608 and b == a and ok
    if args.length() == 2:
        val extra = measure(args[1])?
        assert extra > 0
    return Ok(ExitStatus(0))
]=])
function(worker_budget_case)
    run(0 "^$" ${ARGN} "${dir}/chunk")
    run(1 "E_LIMIT.*file I/O byte budget exhausted" ${ARGN} "${dir}/chunk" "${dir}/chunk")
endfunction()
worker_budget_case("${CLI}" start --file-io-bytes 16777216 "${worker_budget}")
worker_budget_case("${CLI}" start-jit --file-io-bytes 16777216 "${worker_budget}")
run(0 "^$" "${CLI}" build --file-io-bytes 16777216 "${worker_budget}" "${dir}/worker-budget")
worker_budget_case("${dir}/worker-budget")

# Verify that both write errors survive matching and propagation to the
# process entry across all engines, distinct from IoFailure and TimedOut.
set(full "${dir}/full.lang")
file(WRITE "${full}" [=[function store(path: Text) -> Result[Unit, FileError]:
    if path == "published":
        return Err(FileError.PublishedWithCleanupError)
    if path == "simulate-full":
        return Err(FileError.NoSpace)
    return files.write_text(path, "ok")

@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    match store(args[0]):
        case Err(FileError.PublishedWithCleanupError):
            return Err(FileError.PublishedWithCleanupError)
        case Err(FileError.NoSpace):
            return Err(FileError.NoSpace)
        case Err(_):
            return Ok(ExitStatus(3))
        case Ok(_):
            return Ok(ExitStatus(0))
]=])
run(0 "^$" "${CLI}" build "${full}" "${dir}/full")
foreach(mode start start-jit)
    run(1 "FileError.PublishedWithCleanupError" "${CLI}" "${mode}" "${full}" "published")
    run(1 "FileError.NoSpace" "${CLI}" "${mode}" "${full}" "simulate-full")
    run(3 "^$" "${CLI}" "${mode}" "${full}" "${dir}/directory")
endforeach()
run(1 "FileError.PublishedWithCleanupError" "${dir}/full" "published")
run(1 "FileError.NoSpace" "${dir}/full" "simulate-full")
run(3 "^$" "${dir}/full" "${dir}/directory")

set(pure "${dir}/pure.lang")
file(WRITE "${pure}" [=[function pure(path: Text) -> Result[Text, FileError]:
    effects []
    return files.read_text(path)
]=])
run(1 "E_EFFECT" "${CLI}" check "${pure}")
file(CHMOD "${dir}/write-search" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
file(REMOVE_RECURSE "${dir}")
