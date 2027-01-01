add_library(lang_console_runtime STATIC runtime/console.cpp)
target_include_directories(lang_console_runtime PUBLIC include)
target_compile_options(lang_console_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_console_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(lang_core STATIC src/api_check.cpp src/mir.cpp src/verified_checks.cpp src/effects.cpp src/numeric.cpp src/interpreter.cpp src/data_cost.cpp src/hir.cpp src/method_hints.cpp src/core_iteration.cpp src/access.cpp src/must_use.cpp src/lower.cpp src/session.cpp src/frontend.cpp)
set(sdk_inputs "")
set(core_methods_source "")
foreach(module result option)
    set(source "${PROJECT_SOURCE_DIR}/stdlib/core/${module}.lsyn")
    list(APPEND sdk_inputs "share/syntrel/stdlib/core/${module}.lsyn")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" content)
    string(APPEND core_methods_source "${content}\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/core_methods.inc"
    CONTENT "R\"lang_std(@core_methods_source@)lang_std\"" @ONLY)
target_include_directories(lang_core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(lang_core PUBLIC include)
target_include_directories(lang_core SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
target_link_libraries(lang_core PUBLIC lang_console_runtime ${LANG_LLVM_CORE_LIBRARIES})
target_compile_options(lang_core PRIVATE -Wall -Wextra -Wpedantic)

add_library(lang_native STATIC src/native.cpp src/native_abi.cpp src/component.cpp src/component_inspect.cpp)
if(SYNTREL_ARM)
    target_compile_definitions(lang_native PUBLIC SYNTREL_LLVM_ARM=1)
endif()
if(SYNTREL_MIPS)
    target_compile_definitions(lang_native PUBLIC SYNTREL_LLVM_MIPS=1)
endif()
foreach(backend IN LISTS SYNTREL_EXTRA_TARGETS)
    string(TOUPPER "${backend}" macro_name)
    target_compile_definitions(lang_native PUBLIC SYNTREL_LLVM_${macro_name}=1)
endforeach()
target_link_libraries(lang_native PUBLIC lang_core ${LANG_LLVM_NATIVE_LIBRARIES} PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(lang_native PRIVATE -Wall -Wextra -Wpedantic)

# Optional runtime component. No LLVM linkage or dependency here.
add_library(lang_bigint_runtime STATIC runtime/bigint.cpp)
target_include_directories(lang_bigint_runtime PUBLIC include)
target_compile_options(lang_bigint_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_bigint_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(lang_blob_runtime STATIC runtime/blob.cpp)
target_include_directories(lang_blob_runtime PUBLIC include)
target_compile_options(lang_blob_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_blob_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(lang_tasks_runtime STATIC runtime/tasks.cpp)
target_include_directories(lang_tasks_runtime PUBLIC include)
target_compile_options(lang_tasks_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_tasks_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(lang_tasks_runtime PRIVATE Threads::Threads)
target_link_libraries(lang_core PRIVATE lang_tasks_runtime Threads::Threads)

add_library(lang_files_runtime STATIC runtime/files.cpp runtime/file_tasks.cpp runtime/tcp.cpp)
target_include_directories(lang_files_runtime PUBLIC include)
target_compile_options(lang_files_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_files_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(lang_files_runtime PRIVATE lang_blob_runtime Threads::Threads)
target_link_libraries(lang_core PRIVATE lang_files_runtime)

# Generic typed-slot List runtime; optional resource domains are passed via
# function tables, so this archive has no dependency on BigInt or Blob.
add_library(lang_list_runtime STATIC runtime/list.cpp runtime/list_wire.cpp)
target_include_directories(lang_list_runtime PUBLIC include)
target_compile_options(lang_list_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_list_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(lang_capture_runtime STATIC runtime/child_process.cpp)
target_include_directories(lang_capture_runtime PUBLIC include)
target_compile_options(lang_capture_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_capture_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(lang_capture_runtime PRIVATE lang_blob_runtime lang_list_runtime)
target_link_libraries(lang_core PRIVATE lang_capture_runtime)

add_library(lang_float_runtime STATIC runtime/float.cpp runtime/float_power.cpp runtime/float_text.cpp)
target_include_directories(lang_float_runtime PUBLIC include)
target_compile_options(lang_float_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lang_float_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(lang_core PRIVATE lang_float_runtime)

add_library(lang_jit STATIC src/jit.cpp)
target_link_libraries(lang_jit PUBLIC lang_native lang_bigint_runtime lang_blob_runtime lang_list_runtime lang_float_runtime ${LANG_LLVM_JIT_LIBRARIES})
target_compile_options(lang_jit PRIVATE -Wall -Wextra -Wpedantic)

# Standalone process launcher has no LLVM or compiler library dependency.
add_library(lang_process_runner OBJECT runtime/process_runner.cpp runtime/call_trace.cpp)
set_target_properties(lang_process_runner PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(lang_process_runner PRIVATE include)
target_compile_options(lang_process_runner PRIVATE -Wall -Wextra -Wpedantic)
add_library(lang_timed_launcher STATIC runtime/process_main.cpp runtime/process_cost.cpp runtime/process_runner.cpp runtime/call_trace.cpp)
set_target_properties(lang_timed_launcher PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(lang_timed_launcher PUBLIC include)
target_compile_definitions(lang_timed_launcher PRIVATE LANG_TIMED_LAUNCHER)
target_compile_options(lang_timed_launcher PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(lang_timed_launcher PRIVATE Threads::Threads)
add_library(lang_process_launcher STATIC runtime/process_main.cpp runtime/process_cost.cpp $<TARGET_OBJECTS:lang_process_runner>)
target_include_directories(lang_process_launcher PUBLIC include)
target_compile_options(lang_process_launcher PRIVATE -Wall -Wextra -Wpedantic)

if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(lang_bundle_launcher STATIC runtime/bundle_main.cpp $<TARGET_OBJECTS:lang_process_runner>)
    target_include_directories(lang_bundle_launcher PRIVATE include)
    target_compile_options(lang_bundle_launcher PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(lang_cli OBJECT src/cli.cpp src/check_cache.cpp src/find_context.cpp src/prove_model.cpp src/prove.cpp src/prove_induction.cpp src/mobile.cpp src/mobile_bindings.cpp src/package.cpp src/git_sources.cpp src/package_version.cpp src/package_lock.cpp src/release.cpp src/session_resources.cpp src/repl_editor.cpp src/link_snapshot.cpp src/source_project.cpp)
target_link_libraries(lang_cli PUBLIC lang_jit PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(lang_cli PRIVATE -Wall -Wextra -Wpedantic)
add_executable(syntrel src/aot_build.cpp)
target_link_libraries(syntrel PRIVATE lang_cli)
target_compile_definitions(syntrel PRIVATE LANG_PORTABLE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
# Share embedded source modules between diagnostics and the CLI. Only imported modules enter the project.
include("${CMAKE_CURRENT_SOURCE_DIR}/protocol-profiles.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/recipes.cmake")
set(std_sources "")
foreach(module text bytes numbers json csv result option list collections reader writer iter net ip uri fields fieldgen checksum digest http riscv_virt atomic ring scheduler frames sv39 elf64 ui ui_local child storage testing verify)
    set(source "${PROJECT_SOURCE_DIR}/stdlib/std/${module}.lsyn")
    list(APPEND sdk_inputs "share/syntrel/stdlib/std/${module}.lsyn")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" content)
    string(APPEND std_sources "{\"std.${module}\",embedded_source(R\"lang_std(${content})lang_std\")},\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/std_sources.inc" CONTENT "@std_sources@" @ONLY)
# Keep the release descriptor identical in the CLI and the installed SDK.
# Fingerprint exactly the modules compiled above and the public ABI headers.
foreach(kind native process bundle)
    list(APPEND sdk_inputs "include/lang/${kind}_abi.h")
endforeach()
set(sdk_hashes "")
foreach(path IN LISTS sdk_inputs)
    if(path MATCHES "^include/")
        set(input "${CMAKE_CURRENT_SOURCE_DIR}/${path}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    else()
        string(REGEX REPLACE "^share/syntrel/" "${PROJECT_SOURCE_DIR}/" input "${path}")
    endif()
    file(SHA256 "${input}" digest)
    if(sdk_hashes)
        string(APPEND sdk_hashes ",")
    endif()
    string(APPEND sdk_hashes "\n    \"${path}\": \"${digest}\"")
endforeach()
foreach(kind native process)
    string(TOUPPER "${kind}" upper)
    file(STRINGS "include/lang/${kind}_abi.h" revision REGEX "^#define SYNTREL_${upper}_ABI_VERSION [0-9]+$")
    if(NOT revision)
        message(FATAL_ERROR "Missing ${kind} ABI revision")
    endif()
    string(REGEX REPLACE ".* " "" ${kind}_revision "${revision}")
endforeach()
configure_file(src/sdk.json.in sdk.json @ONLY)
file(READ "${CMAKE_CURRENT_BINARY_DIR}/sdk.json" sdk_json)
foreach(kind package_lock registry)
    string(JSON ${kind}_revision GET "${sdk_json}" formats ${kind})
endforeach()
foreach(kind component bundle_entry bundle_info bundle_timed)
    string(JSON ${kind}_revision GET "${sdk_json}" abi_versions ${kind})
endforeach()
configure_file(src/sdk_metadata.hpp.in sdk_metadata.hpp @ONLY)
target_include_directories(lang_cli PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set(_runtime_targets lang_process_launcher lang_timed_launcher lang_bigint_runtime lang_blob_runtime
    lang_list_runtime lang_console_runtime lang_float_runtime lang_files_runtime lang_tasks_runtime lang_capture_runtime)
if(TARGET lang_bundle_launcher)
    list(APPEND _runtime_targets lang_bundle_launcher)
endif()
# ELF linkers discard whole sections. Keep the optional entry points of
# each runtime archive separable even when they share a translation unit.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(runtime IN LISTS _runtime_targets)
        target_compile_options(${runtime} PRIVATE -ffunction-sections -fdata-sections)
    endforeach()
endif()
add_dependencies(syntrel ${_runtime_targets})
set(LANG_HOST_LINKER_DRIVER "${CMAKE_CXX_COMPILER}" CACHE FILEPATH "Host C++ driver for standalone programs (must match configured runtime ABI)")
# Apple's ld requires a seekable input. Matching Mach-O LLD also accepts
# a pipe, allowing sessions to stream the archive without a temporary file.
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    find_program(LANG_SESSION_LLD NAMES ld64.lld HINTS "${LLVM_TOOLS_BINARY_DIR}" "/opt/homebrew/opt/lld/bin" "/usr/local/opt/lld/bin")
    if(LANG_SESSION_LLD)
        execute_process(COMMAND "${LANG_SESSION_LLD}" --version OUTPUT_VARIABLE _lld_version
                        RESULT_VARIABLE _lld_status ERROR_QUIET TIMEOUT 5)
        if(_lld_status EQUAL 0 AND _lld_version MATCHES "LLD ${LLVM_VERSION_MAJOR}[.]")
            set(LANG_SESSION_TRANSPORT pipe)
            target_compile_definitions(syntrel PRIVATE LANG_SESSION_LLD="${LANG_SESSION_LLD}")
            message(STATUS "Session archive pipe: ${LANG_SESSION_LLD}")
        else()
            message(STATUS "Matching Mach-O LLD unavailable, using temporary session archives")
        endif()
    endif()
endif()
include(CheckLinkerFlag)
if(APPLE)
    check_linker_flag(CXX "LINKER:-dependency_info,lang-link-probe.d" LANG_LINK_DEPENDENCY_FILE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    check_linker_flag(CXX "LINKER:--dependency-file=lang-link-probe.d" LANG_LINK_DEPENDENCY_FILE)
endif()
if(LANG_LINK_DEPENDENCY_FILE)
    target_compile_definitions(syntrel PRIVATE LANG_LINK_DEPENDENCIES=1)
endif()
set(_process_link_flags "${CMAKE_CXX_COMPILER_ARG1} ${CMAKE_CXX_FLAGS} ${CMAKE_EXE_LINKER_FLAGS}")
foreach(_config Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${_config}" _upper)
    string(APPEND _process_link_flags " $<$<CONFIG:${_config}>:${CMAKE_CXX_FLAGS_${_upper}} ${CMAKE_EXE_LINKER_FLAGS_${_upper}}>")
endforeach()
# Only the AOT driver differs between a local build and a staged SDK.
function(lang_configure_driver target archive_path driver linker)
    if(APPLE AND target STREQUAL "syntrel-sdk")
        # Apple Clang selects the SDK of the active developer tools.
        set(CMAKE_OSX_SYSROOT "")
    endif()
    target_compile_definitions(${target} PRIVATE
        LANG_HOST_LD="${linker}"
        LANG_PROCESS_LINKER="${driver}"
        LANG_TIMED_LAUNCHER="$<${archive_path}:lang_timed_launcher>"
        LANG_PROCESS_LAUNCHER="$<${archive_path}:lang_process_launcher>"
        LANG_PROCESS_BIGINT="$<${archive_path}:lang_bigint_runtime>"
        LANG_PROCESS_BLOB="$<${archive_path}:lang_blob_runtime>"
        LANG_PROCESS_LIST="$<${archive_path}:lang_list_runtime>"
        LANG_PROCESS_CONSOLE="$<${archive_path}:lang_console_runtime>"
        LANG_PROCESS_CAPTURE="$<${archive_path}:lang_capture_runtime>"
        LANG_PROCESS_TASKS="$<${archive_path}:lang_tasks_runtime>"
        LANG_PROCESS_FILES="$<${archive_path}:lang_files_runtime>"
        LANG_PROCESS_FLOAT="$<${archive_path}:lang_float_runtime>"
        LANG_PROCESS_LINK_FLAGS="${_process_link_flags}"
        LANG_PROCESS_COMPILER_TARGET="${CMAKE_CXX_COMPILER_TARGET}"
        LANG_PROCESS_SYSROOT="${CMAKE_SYSROOT}"
        LANG_PROCESS_OSX_SYSROOT="${CMAKE_OSX_SYSROOT}"
        LANG_PROCESS_OSX_DEPLOYMENT="${CMAKE_OSX_DEPLOYMENT_TARGET}")
    if(TARGET lang_bundle_launcher)
        target_compile_definitions(${target} PRIVATE
            LANG_BUNDLE_LAUNCHER="$<${archive_path}:lang_bundle_launcher>"
            LANG_BUNDLE_DL_LIBS="${CMAKE_DL_LIBS}")
    endif()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endfunction()
lang_configure_driver(syntrel TARGET_FILE "${LANG_HOST_LINKER_DRIVER}" "${CMAKE_LINKER}")
if(UNIX)
    include(CheckIncludeFileCXX)
    check_include_file_cxx(histedit.h LANG_HAVE_HISTEDIT)
    find_library(LANG_EDIT_LIBRARY edit)
    if(LANG_HAVE_HISTEDIT AND LANG_EDIT_LIBRARY)
        target_compile_definitions(lang_cli PRIVATE LANG_LIBEDIT=1)
        target_link_libraries(lang_cli PUBLIC "${LANG_EDIT_LIBRARY}")
    endif()
endif()
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(syntrel-sdk src/aot_build.cpp)
    target_link_libraries(syntrel-sdk PRIVATE lang_cli)
    add_dependencies(syntrel-sdk ${_runtime_targets})
    set_target_properties(syntrel-sdk PROPERTIES OUTPUT_NAME syntrel
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/sdk/bin")
    target_compile_definitions(syntrel-sdk PRIVATE LANG_INSTALLED_SDK=1)
    if(LANG_LINK_DEPENDENCY_FILE)
        target_compile_definitions(syntrel-sdk PRIVATE LANG_LINK_DEPENDENCIES=1)
    endif()
    if(APPLE)
        set(_sdk_driver "/usr/bin/clang++")
        set(_sdk_ld "/usr/bin/ld")
        if(LANG_SESSION_TRANSPORT STREQUAL "pipe")
            target_compile_definitions(syntrel-sdk PRIVATE LANG_SESSION_LLD="ld64.lld")
            set(_sdk_lld "${LANG_SESSION_LLD}")
        endif()
    else()
        set(_sdk_driver "${LANG_HOST_LINKER_DRIVER}")
        set(_sdk_ld "${CMAKE_LINKER}")
        # Let the loader find indirect LLVM dependencies in the packaged
        # directory too. Use the final RPATH at link time so an absolute
        # build-tree LLVM path never affects ELF padding or the build ID.
        target_link_options(syntrel-sdk PRIVATE "LINKER:--disable-new-dtags")
        set_target_properties(syntrel-sdk PROPERTIES BUILD_WITH_INSTALL_RPATH YES
            INSTALL_RPATH "$ORIGIN/../libexec/syntrel;$ORIGIN/../lib/syntrel/host")
    endif()
    lang_configure_driver(syntrel-sdk TARGET_FILE_NAME "${_sdk_driver}" "${_sdk_ld}")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sdk-lld.txt" CONTENT "${_sdk_lld}\n")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/sdk.json" "${PROJECT_SOURCE_DIR}/CHANGELOG.md"
        DESTINATION share/syntrel COMPONENT SDK)
    install(TARGETS syntrel-sdk RUNTIME DESTINATION bin COMPONENT SDK)
    install(TARGETS ${_runtime_targets} ARCHIVE DESTINATION lib/syntrel COMPONENT SDK)
    install(FILES include/lang/native_abi.h include/lang/process_abi.h include/lang/bundle_abi.h
        DESTINATION include/lang COMPONENT SDK)
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/stdlib/" DESTINATION share/syntrel/stdlib
        COMPONENT SDK FILES_MATCHING PATTERN "*.lsyn")
    # Standalone target-side sources for Syntrel::Values. No host LLVM required.
    set(kit share/syntrel/compiler)
    install(FILES portable/CMakeLists.txt portable/check_frame.c portable/check_float.c portable/check_task_borrow.c portable/mips.cmake DESTINATION ${kit}/portable COMPONENT SDK)
    install(FILES runtime/bigint.cpp runtime/blob.cpp runtime/list.cpp runtime/list_wire.cpp
        runtime/blob_cache.hpp runtime/blob_storage.hpp runtime/list_context.hpp
        runtime/task_memory.hpp runtime/task_cancellation.hpp DESTINATION ${kit}/runtime COMPONENT SDK)
    install(FILES include/lang/native_abi.h include/lang/payload_runtime.h include/lang/task_budget.hpp
        include/lang/bigint_runtime.h include/lang/blob_runtime.h include/lang/list_runtime.h
        include/lang/tcp.hpp include/lang/decimal.hpp include/lang/execution_limits.hpp
        include/lang/sequence.hpp include/lang/utf8.hpp include/lang/json_string.hpp include/lang/list_summary.hpp
        DESTINATION ${kit}/include/lang COMPONENT SDK)
    install(FILES runtime/android_entry.cpp runtime/mobile_entry.cpp runtime/child_process.cpp runtime/float.cpp runtime/float_power.cpp runtime/float_text.cpp
        DESTINATION ${kit}/runtime COMPONENT SDK)
    install(FILES include/lang/child_process.h include/lang/child_process.hpp include/lang/float_runtime.h
        include/lang/float_spelling.hpp DESTINATION ${kit}/include/lang COMPONENT SDK)
    install(FILES runtime/plan9.c runtime/tasks.cpp runtime/process_main.cpp runtime/process_cost.cpp runtime/process_runner.cpp runtime/process_runner.hpp
        runtime/call_trace.cpp runtime/console.cpp runtime/files.cpp runtime/file_tasks.cpp runtime/tcp.cpp
        runtime/file_writer.hpp runtime/files_windows.hpp runtime/task_scope.hpp runtime/task_start.hpp runtime/tcp_ready.hpp runtime/tcp_windows.hpp runtime/wake_pipe.hpp
        DESTINATION ${kit}/runtime COMPONENT SDK)
    install(FILES include/lang/task_runtime.h include/lang/call_trace.hpp include/lang/console_runtime.h include/lang/file_runtime.h
        include/lang/files.hpp include/lang/native_status.hpp include/lang/data_profile.hpp include/lang/process_abi.h include/lang/process_deadline.hpp
        include/lang/process_host.hpp include/lang/process_output.hpp include/lang/stack_bounds.hpp
        DESTINATION ${kit}/include/lang COMPONENT SDK)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/working/file_copy.lsyn" tests/fixtures/tcp_echo.lsyn
        "${PROJECT_SOURCE_DIR}/examples/working/join_args.lsyn" tests/fixtures/portable_tasks.lsyn tests/fixtures/task_borrow.lsyn
        "${PROJECT_SOURCE_DIR}/examples/working/stream_count.lsyn"
        DESTINATION share/syntrel/examples/portable COMPONENT SDK)
    include("${CMAKE_CURRENT_SOURCE_DIR}/sdk-tutorial.cmake")
    install(FILES "${PROJECT_SOURCE_DIR}/examples/working/fixed_add.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/average_cli.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/floating.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/portable/samples.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/portable/ContentView.swift"
        "${PROJECT_SOURCE_DIR}/examples/portable/MainActivity.kt"
        "${PROJECT_SOURCE_DIR}/examples/portable/wasm.mjs"
        "${PROJECT_SOURCE_DIR}/examples/portable/driver.c"
        "${PROJECT_SOURCE_DIR}/examples/portable/README.md"
        DESTINATION share/syntrel/examples/portable COMPONENT SDK)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/working/log_summary.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/ctest_summary.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/line_window.lsyn"
        DESTINATION share/syntrel/examples COMPONENT SDK)
endif()
