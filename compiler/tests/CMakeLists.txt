add_executable(lang-core-tests core_tests.cpp)
target_link_libraries(lang-core-tests PRIVATE lang_core)
target_compile_options(lang-core-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME core COMMAND lang-core-tests)

add_executable(lang-hir-tests hir_tests.cpp)
target_link_libraries(lang-hir-tests PRIVATE lang_core)
target_compile_options(lang-hir-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME hir COMMAND lang-hir-tests)

add_executable(lang-session-tests session_tests.cpp)
target_link_libraries(lang-session-tests PRIVATE lang_core)
target_compile_options(lang-session-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME session COMMAND lang-session-tests)

if(UNIX)
    add_executable(lang-child-reader-tests child_reader_tests.cpp)
    target_link_libraries(lang-child-reader-tests PRIVATE lang_tasks_runtime lang_capture_runtime lang_bigint_runtime Threads::Threads)
    add_test(NAME child_reader_runtime COMMAND lang-child-reader-tests)
    set_tests_properties(child_reader_runtime PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)

    add_executable(lang-tcp-tests tcp_runtime_tests.cpp)
    target_link_libraries(lang-tcp-tests PRIVATE lang_files_runtime lang_tasks_runtime Threads::Threads)
    add_test(NAME tcp_runtime COMMAND lang-tcp-tests)
    add_executable(lang-tcp-poll-tests tcp_runtime_tests.cpp ../runtime/tcp.cpp)
    target_compile_definitions(lang-tcp-poll-tests PRIVATE SYNTREL_TCP_POLL)
    target_link_libraries(lang-tcp-poll-tests PRIVATE lang_files_runtime lang_tasks_runtime Threads::Threads)
    add_test(NAME tcp_poll_runtime COMMAND lang-tcp-poll-tests)
    add_executable(lang-tcp-read-tests tcp_read_tests.cpp ../runtime/tcp.cpp)
    target_link_libraries(lang-tcp-read-tests PRIVATE lang_blob_runtime Threads::Threads)
    add_test(NAME tcp_read_runtime COMMAND lang-tcp-read-tests)
    set_tests_properties(tcp_runtime tcp_poll_runtime tcp_read_runtime PROPERTIES TIMEOUT 20)

    add_executable(lang-native-tests native_tests.cpp)
    target_link_libraries(lang-native-tests PRIVATE lang_jit ${CMAKE_DL_LIBS})
    add_dependencies(lang-native-tests lang_bigint_runtime lang_blob_runtime lang_list_runtime lang_console_runtime lang_float_runtime)
    target_compile_options(lang-native-tests PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_definitions(lang-native-tests PRIVATE
        LANG_TEST_CC="${CMAKE_C_COMPILER}"
        LANG_TEST_CXX="${CMAKE_CXX_COMPILER}"
        LANG_BIGINT_RUNTIME="$<TARGET_FILE:lang_bigint_runtime>"
        LANG_BLOB_RUNTIME="$<TARGET_FILE:lang_blob_runtime>"
        LANG_LIST_RUNTIME="$<TARGET_FILE:lang_list_runtime>"
        LANG_CONSOLE_RUNTIME="$<TARGET_FILE:lang_console_runtime>"
        LANG_FLOAT_RUNTIME="$<TARGET_FILE:lang_float_runtime>"
        LANG_BIGINT_ORACLE="${CMAKE_CURRENT_SOURCE_DIR}/bigint_oracle.tsv"
        LANG_TEST_INCLUDE="${PROJECT_SOURCE_DIR}/compiler/include")
    add_test(NAME native COMMAND lang-native-tests)
    add_test(NAME native_float COMMAND lang-native-tests --float)
    set_tests_properties(native PROPERTIES TIMEOUT 300)
endif()

add_executable(lang-numeric-tests numeric_tests.cpp)
target_link_libraries(lang-numeric-tests PRIVATE lang_core)
target_compile_options(lang-numeric-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME numeric COMMAND lang-numeric-tests)

add_executable(lang-bigint-tests bigint_tests.cpp)
target_link_libraries(lang-bigint-tests PRIVATE lang_native)
target_compile_options(lang-bigint-tests PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(lang-bigint-tests PRIVATE LANG_BIGINT_ORACLE="${CMAKE_CURRENT_SOURCE_DIR}/bigint_oracle.tsv")
add_test(NAME bigint COMMAND lang-bigint-tests)

add_executable(lang-frontend-tests frontend_tests.cpp)
target_link_libraries(lang-frontend-tests PRIVATE lang_native)
target_compile_options(lang-frontend-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME frontend COMMAND lang-frontend-tests)
add_executable(lang-repl-prefix-tests repl_prefix_tests.cpp)
target_link_libraries(lang-repl-prefix-tests PRIVATE lang_core)
add_test(NAME repl_prefixes COMMAND lang-repl-prefix-tests "${PROJECT_SOURCE_DIR}/examples/working")
set_tests_properties(repl_prefixes PROPERTIES TIMEOUT 180)
set_tests_properties(frontend PROPERTIES TIMEOUT 90)
add_test(NAME cli_factorial COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/factorial.lsyn" factorial 30)
set_tests_properties(cli_factorial PROPERTIES PASS_REGULAR_EXPRESSION "^265252859812191058636308480000000")
add_test(NAME cli_gcd COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/gcd.lsyn" gcd -987654321000000000000000 123456789000000000000000)
set_tests_properties(cli_gcd PROPERTIES PASS_REGULAR_EXPRESSION "^9000000000000000")
add_test(NAME cli_fixed_add COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/fixed_add.lsyn" add 20 22)
set_tests_properties(cli_fixed_add PROPERTIES PASS_REGULAR_EXPRESSION "^42")

if(UNIX)
    add_test(NAME cli_aot COMMAND "${CMAKE_COMMAND}"
        "-DDRIVER=${PROJECT_SOURCE_DIR}/examples/portable/driver.c"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/fixed_add.lsyn"
        "-DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/compiler/include"
        "-DCC=${CMAKE_C_COMPILER}"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_aot.cmake")
endif()

add_executable(lang-bigint-runtime-tests bigint_runtime_tests.cpp)
target_link_libraries(lang-bigint-runtime-tests PRIVATE lang_bigint_runtime)
target_compile_options(lang-bigint-runtime-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME bigint_runtime COMMAND lang-bigint-runtime-tests)

if(UNIX)
    add_test(NAME cli_bigint_aot COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/factorial.lsyn"
        "-DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/compiler/include"
        "-DCXX=${CMAKE_CXX_COMPILER}"
        "-DRUNTIME=$<TARGET_FILE:lang_bigint_runtime>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_bigint_aot.cmake")
endif()

add_executable(lang-jit-tests jit_tests.cpp)
target_link_libraries(lang-jit-tests PRIVATE lang_jit)
target_compile_options(lang-jit-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME jit COMMAND lang-jit-tests)
add_test(NAME cli_jit_factorial COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/factorial.lsyn" factorial 30)
set_tests_properties(cli_jit_factorial PROPERTIES PASS_REGULAR_EXPRESSION "^265252859812191058636308480000000")
add_test(NAME cli_jit_gcd COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/gcd.lsyn" gcd -987654321000000000000000 123456789000000000000000)
set_tests_properties(cli_jit_gcd PROPERTIES PASS_REGULAR_EXPRESSION "^9000000000000000")
add_test(NAME cli_jit_fixed_add COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/fixed_add.lsyn" add 20 22)
set_tests_properties(cli_jit_fixed_add PROPERTIES PASS_REGULAR_EXPRESSION "^42")
add_test(NAME cli_version COMMAND syntrel --version)
add_test(NAME cli_tuple_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/divmod.lsyn" verify 17 5)
set_tests_properties(cli_tuple_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^[(]3, 2, true[)]")
add_test(NAME cli_tuple_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/divmod.lsyn" verify -17 5)
set_tests_properties(cli_tuple_jit PROPERTIES PASS_REGULAR_EXPRESSION "^[(]-4, 3, true[)]")
add_test(NAME cli_tuple_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/divmod.lsyn" reverse "(12, -34)")
set_tests_properties(cli_tuple_argument PROPERTIES PASS_REGULAR_EXPRESSION "^[(]-34, 12[)]")
add_test(NAME cli_tuple_invalid_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/divmod.lsyn" reverse "(12,)")
set_tests_properties(cli_tuple_invalid_argument PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_geometry_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/geometry.lsyn" geometry 17 5 10 -3)
set_tests_properties(cli_geometry_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]area = 85, origin = Point[(]x = 10, y = -3[)], perimeter = 44[)]")
add_test(NAME cli_geometry_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/geometry.lsyn" geometry 17 5 10 -3)
set_tests_properties(cli_geometry_jit PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]area = 85, origin = Point[(]x = 10, y = -3[)], perimeter = 44[)]")
add_test(NAME cli_geometry_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/geometry.lsyn" translate "Rectangle(height=5, origin=Point(y=2,x=1), width=17)" 10 -3)
set_tests_properties(cli_geometry_argument PROPERTIES PASS_REGULAR_EXPRESSION "^Rectangle[(]origin = Point[(]x = 11, y = -1[)], width = 17, height = 5[)]")
add_test(NAME cli_geometry_invalid_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/geometry.lsyn" translate "Rectangle(height=5, origin=Point(y=2,x=1), height=17)" 10 -3)
set_tests_properties(cli_geometry_invalid_argument PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_enum_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/division.lsyn" classify 17 5)
set_tests_properties(cli_enum_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]result = Division.Remainder[(]quotient = 3, remainder = 2[)], successful = true[)]")
add_test(NAME cli_enum_jit_exact COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/division.lsyn" classify 20 5)
set_tests_properties(cli_enum_jit_exact PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]result = Division.Exact[(]quotient = 4[)], successful = true[)]")
add_test(NAME cli_enum_jit_empty COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/division.lsyn" classify 20 0)
set_tests_properties(cli_enum_jit_empty PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]result = Division.ZeroDivisor, successful = false[)]")
add_test(NAME cli_enum_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/division.lsyn" successful "Division.Remainder(remainder=2, quotient=3)")
set_tests_properties(cli_enum_argument PROPERTIES PASS_REGULAR_EXPRESSION "^true")
add_test(NAME cli_enum_invalid_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/division.lsyn" successful "Division.ZeroDivisor()")
set_tests_properties(cli_enum_invalid_argument PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_result_success COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/result.lsyn" percentage 1 4)
set_tests_properties(cli_result_success PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = 25[)]")
add_test(NAME cli_result_error COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/result.lsyn" percentage 1 0)
set_tests_properties(cli_result_error PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ArithmeticError.ZeroDivisor[)]")
add_test(NAME cli_option_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/result.lsyn" as_option 17 5)
set_tests_properties(cli_option_jit PROPERTIES PASS_REGULAR_EXPRESSION "Some[(]value = Division\\[Int\\][(]quotient = 3, remainder = 2[)][)]")
add_test(NAME cli_generic_argument COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/result.lsyn" describe "Result[Division[Int], ArithmeticError].Ok(value=Division[Int](quotient=42,remainder=0))")
set_tests_properties(cli_generic_argument PROPERTIES PASS_REGULAR_EXPRESSION "^42")
add_test(NAME cli_generic_function_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/generic_functions.lsyn" report 42 true)
set_tests_properties(cli_generic_function_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = Pair\\[Bool, Int\\][(]first = true, second = 42[)][)]")
add_test(NAME cli_generic_function_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/generic_functions.lsyn" report 42 false)
set_tests_properties(cli_generic_function_jit PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = Rejection.Disabled[)]")
add_test(NAME cli_generic_function_later_inference COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/generic_functions.lsyn" preview 42 false)
set_tests_properties(cli_generic_function_later_inference PROPERTIES PASS_REGULAR_EXPRESSION "[(]Option\\[Int\\].None, true[)]")
add_test(NAME cli_interface_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/interfaces.lsyn" analyze 3 4 2)
set_tests_properties(cli_interface_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]original = 12, scaled = 48, square = 9[)]")
add_test(NAME cli_interface_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/interfaces.lsyn" analyze 3 4 2)
set_tests_properties(cli_interface_jit PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]original = 12, scaled = 48, square = 9[)]")
add_test(NAME cli_associated_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/interfaces.lsyn" unit_area)
set_tests_properties(cli_associated_jit PROPERTIES PASS_REGULAR_EXPRESSION "^1")
add_test(NAME cli_parameterized_interface_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/generic_interfaces.lsyn" report 42 true)
set_tests_properties(cli_parameterized_interface_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]original = 42, selected = true, tagged = [(]42, true[)][)]")
add_test(NAME cli_parameterized_interface_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/generic_interfaces.lsyn" report 12345678901234567890 false)
set_tests_properties(cli_parameterized_interface_jit PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]original = 12345678901234567890, selected = false, tagged = [(]12345678901234567890, false[)][)]")
add_test(NAME cli_contract_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/contracts.lsyn" report 42 0 10)
set_tests_properties(cli_contract_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]input = 42, output = 10[)]")
add_test(NAME cli_contract_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/contracts.lsyn" checked_area 7 6)
set_tests_properties(cli_contract_jit PROPERTIES PASS_REGULAR_EXPRESSION "^42")
add_test(NAME cli_contract_precondition COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/contracts.lsyn" clamp 42 10 0)
set_tests_properties(cli_contract_precondition PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_contract_assertion COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/contracts.lsyn" checked_area 1000001 1)
set_tests_properties(cli_contract_assertion PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_refinement_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" report 42 0 1000000000000000000000)
set_tests_properties(cli_refinement_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]progress = Percentage[(]42[)], window = Window[(]start = 0, end = 1000000000000000000000[)][)]")
add_test(NAME cli_refinement_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" report 42 0 1000000000000000000000)
set_tests_properties(cli_refinement_jit PROPERTIES PASS_REGULAR_EXPRESSION "^record[(]progress = Percentage[(]42[)], window = Window[(]start = 0, end = 1000000000000000000000[)][)]")
add_test(NAME cli_refinement_input COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" raw_value "Percentage(99)")
set_tests_properties(cli_refinement_input PROPERTIES PASS_REGULAR_EXPRESSION "^99")
add_test(NAME cli_refinement_constraint COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" report 101 0 100)
set_tests_properties(cli_refinement_constraint PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_refinement_invariant COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" report 42 101 100)
set_tests_properties(cli_refinement_invariant PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_refinement_invalid_input COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/refinements.lsyn" resize "Window(start = 10, end = 0)" 0)
set_tests_properties(cli_refinement_invalid_input PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_conversion_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/conversions.lsyn" progress 42 1000000000000000000000)
set_tests_properties(cli_conversion_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = record[(]completed = ByteCount[(]420000000000000000000[)], percent = Percentage[(]42[)][)][)]")
add_test(NAME cli_conversion_constraint COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/conversions.lsyn" progress 101 1000)
set_tests_properties(cli_conversion_constraint PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ConversionError.ConstraintViolation[)]")
add_test(NAME cli_conversion_range COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/conversions.lsyn" progress 256 1000)
set_tests_properties(cli_conversion_range PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ConversionError.OutOfRange[)]")
add_test(NAME cli_conversion_bigint_bound COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/conversions.lsyn" progress 42 -1)
set_tests_properties(cli_conversion_bigint_bound PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ConversionError.ConstraintViolation[)]")
add_test(NAME cli_conversion_narrow COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/conversions.lsyn" narrow -9223372036854775808)
set_tests_properties(cli_conversion_narrow PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = -9223372036854775808[)]")
add_test(NAME cli_creation_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/checked_construction.lsyn" schedule 0 1000000000000000000000 42)
set_tests_properties(cli_creation_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = Task[(]window = Window[(]start = 0, end = 1000000000000000000000[)], progress = Percentage[(]42[)][)][)]")
add_test(NAME cli_creation_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/checked_construction.lsyn" schedule 0 1000000000000000000000 42)
set_tests_properties(cli_creation_jit PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = Task[(]window = Window[(]start = 0, end = 1000000000000000000000[)], progress = Percentage[(]42[)][)][)]")
add_test(NAME cli_creation_invariant COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/checked_construction.lsyn" schedule 2 1 42)
set_tests_properties(cli_creation_invariant PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ConstructionError.InvariantViolation[)]")
add_test(NAME cli_creation_constraint COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/checked_construction.lsyn" schedule 0 100 101)
set_tests_properties(cli_creation_constraint PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = ConstructionError.ConstraintViolation[)]")
add_executable(lang-blob-runtime-tests blob_runtime_tests.cpp)
target_link_libraries(lang-blob-runtime-tests PRIVATE lang_blob_runtime)
target_compile_options(lang-blob-runtime-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME blob_runtime COMMAND lang-blob-runtime-tests)
add_test(NAME cli_text_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" greet "мир")
set_tests_properties(cli_text_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "Привет, мир!")
add_test(NAME cli_text_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" inspect "é😀")
set_tests_properties(cli_text_jit PROPERTIES PASS_REGULAR_EXPRESSION "bytes = 6, scalars = 2")
add_test(NAME cli_bytes_decode COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" decode hex:c3a9)
set_tests_properties(cli_bytes_decode PROPERTIES PASS_REGULAR_EXPRESSION "Ok[(]value = \"é!\"[)]")
add_test(NAME cli_bytes_invalid COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" decode hex:ff)
set_tests_properties(cli_bytes_invalid PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = EncodingError.InvalidUtf8[(]offset = 0[)][)]")
add_test(NAME cli_text_mixed COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" message "мир" 123456789012345678901)
set_tests_properties(cli_text_mixed PROPERTIES PASS_REGULAR_EXPRESSION "count = 123456789012345678901")
add_test(NAME cli_text_nested COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/text_bytes.lsyn" echo "Message(label = \"a,b=()\", payload = b\"x\", count = 42)")
set_tests_properties(cli_text_nested PROPERTIES PASS_REGULAR_EXPRESSION "count = 42")
add_test(NAME cli_sequence_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" inspect "aé😀b" 2)
set_tests_properties(cli_sequence_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "Some[(]value = '😀'[)]")
add_test(NAME cli_sequence_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" inspect "aé😀b" -1)
set_tests_properties(cli_sequence_jit PROPERTIES PASS_REGULAR_EXPRESSION "reversed = \"b😀éa\"")
add_test(NAME cli_sequence_error COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" select "aé😀b" 0 4 0)
set_tests_properties(cli_sequence_error PROPERTIES PASS_REGULAR_EXPRESSION "Err[(]error = SequenceError.ZeroStep[)]")
add_test(NAME cli_char COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" describe "😀")
set_tests_properties(cli_char PROPERTIES PASS_REGULAR_EXPRESSION "code_point = 128512")
add_test(NAME cli_char_nested COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" character_from_pair "(',', '😀')")
set_tests_properties(cli_char_nested PROPERTIES PASS_REGULAR_EXPRESSION "^'😀'")
add_test(NAME cli_char_invalid COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/sequences.lsyn" describe "é")
set_tests_properties(cli_char_invalid PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_array_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" summarize "Array(7,-2,100000000000000000000)")
set_tests_properties(cli_array_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "total = 100000000000000000005")
add_test(NAME cli_array_fixed COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" fixed 1 2 65535)
set_tests_properties(cli_array_fixed PROPERTIES PASS_REGULAR_EXPRESSION "Array\\[UInt\\[16\\], 3\\][(]1, 2, 65535[)]")
add_test(NAME cli_array_get COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" select "Array(\"é\", \"😀\")" 1)
set_tests_properties(cli_array_get PROPERTIES PASS_REGULAR_EXPRESSION "Some[(]value = \"😀\"[)]")
add_test(NAME cli_array_fill COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" replicated мир)
set_tests_properties(cli_array_fill PROPERTIES PASS_REGULAR_EXPRESSION "Array\\[Text, 3\\][(]\"мир\", \"мир\", \"мир\"[)]")
add_test(NAME cli_array_nested COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" nested "Array(Array('a','b'), Array('é','😀'))" 1 1)
set_tests_properties(cli_array_nested PROPERTIES PASS_REGULAR_EXPRESSION "^'😀'")
add_test(NAME cli_array_invalid COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/arrays.lsyn" summarize "Array(1,2)")
set_tests_properties(cli_array_invalid PROPERTIES WILL_FAIL TRUE)
add_test(NAME cli_pipeline_position COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/ergonomics.lsyn" calculate 42)
set_tests_properties(cli_pipeline_position PROPERTIES PASS_REGULAR_EXPRESSION "^59")
add_test(NAME cli_contextual_wrap COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/ergonomics.lsyn" advance 255)
set_tests_properties(cli_contextual_wrap PROPERTIES PASS_REGULAR_EXPRESSION "^0")
add_test(NAME cli_value_pattern COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/ergonomics.lsyn" choose "(42, 7)" 42)
set_tests_properties(cli_value_pattern PROPERTIES PASS_REGULAR_EXPRESSION "^7")
add_test(NAME cli_indexed_update COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/indexed_updates.lsyn" increment "Array(1,2,3)" 1 42)
set_tests_properties(cli_indexed_update PROPERTIES PASS_REGULAR_EXPRESSION "Array\\[Int, 3\\][(]1, 44, 3[)]")
add_test(NAME cli_indexed_nested COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/indexed_updates.lsyn" replace_cell "Array(Array(1,2),Array(3,4))" 1 0 42)
set_tests_properties(cli_indexed_nested PROPERTIES PASS_REGULAR_EXPRESSION "Array\\[UInt\\[8\\], 2\\][(]42, 4[)]")
add_test(NAME cli_indexed_wrapping COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/indexed_updates.lsyn" wrapping_count "Array(255,42)" 0)
set_tests_properties(cli_indexed_wrapping PROPERTIES PASS_REGULAR_EXPRESSION "[(]0, 42[)]")
add_test(NAME cli_indexed_failure COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/indexed_updates.lsyn" increment "Array(1,2,3)" -1 42)
set_tests_properties(cli_indexed_failure PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_list_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" summarize "[1,2,3]" 1 40)
set_tests_properties(cli_list_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "\\[1, 42, 3, 100\\]")
add_test(NAME cli_list_fixed COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" fixed)
set_tests_properties(cli_list_fixed PROPERTIES PASS_REGULAR_EXPRESSION "\\[0, 1, 42\\]")
add_test(NAME cli_list_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" summarize "[1,2,3]" 1 40)
set_tests_properties(cli_list_jit PROPERTIES PASS_REGULAR_EXPRESSION "\\[1, 42, 3, 100\\]")
add_test(NAME cli_list_fixed_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" fixed)
set_tests_properties(cli_list_fixed_jit PROPERTIES PASS_REGULAR_EXPRESSION "\\[0, 1, 42\\]")
add_test(NAME cli_list_words_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" words "[\"a\",\"b\"]")
set_tests_properties(cli_list_words_jit PROPERTIES PASS_REGULAR_EXPRESSION "\"end\"")
add_test(NAME cli_list_failure COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn" summarize "[1,2,3]" 3 40)
set_tests_properties(cli_list_failure PROPERTIES WILL_FAIL TRUE)

add_executable(lang-list-runtime-tests list_runtime_tests.cpp)
target_link_libraries(lang-list-runtime-tests PRIVATE lang_list_runtime lang_bigint_runtime lang_blob_runtime)
target_compile_options(lang-list-runtime-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME list_runtime COMMAND lang-list-runtime-tests)

add_executable(lang-list-wire-tests list_wire_tests.cpp)
target_link_libraries(lang-list-wire-tests PRIVATE lang_native)
target_compile_options(lang-list-wire-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME list_wire COMMAND lang-list-wire-tests)

if(UNIX)
    add_test(NAME cli_list_aot COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/lists.lsyn"
        "-DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/compiler/include"
        "-DCXX=${CMAKE_CXX_COMPILER}"
        "-DRUNTIME=$<TARGET_FILE:lang_list_runtime>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_list_aot.cmake")
endif()

add_test(NAME cli_for_list COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/iteration.lsyn" sum "[100, -2, 3]")
set_tests_properties(cli_for_list PROPERTIES PASS_REGULAR_EXPRESSION "^101")
add_test(NAME cli_for_tuple_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/iteration.lsyn" summarize "[(2,true),(9,false),(3,true)]")
set_tests_properties(cli_for_tuple_jit PROPERTIES PASS_REGULAR_EXPRESSION "[(]5, 2[)]")
add_test(NAME cli_for_text_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/iteration.lsyn" scalars "aé😀")
set_tests_properties(cli_for_text_jit PROPERTIES PASS_REGULAR_EXPRESSION "^3")
add_test(NAME cli_for_empty COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/iteration.lsyn" sum "[]")
set_tests_properties(cli_for_empty PROPERTIES PASS_REGULAR_EXPRESSION "^0")
add_test(NAME cli_access_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/access.lsyn" report 5)
set_tests_properties(cli_access_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "[(]11, 16[)]")
add_test(NAME cli_access_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/access.lsyn" update "[10, 20]")
set_tests_properties(cli_access_jit PROPERTIES PASS_REGULAR_EXPRESSION "[(]\\[41, 21\\], 0[)]")
add_test(NAME cli_defer_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/deferred_cleanup.lsyn" scope_order)
set_tests_properties(cli_defer_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "^321")
add_test(NAME cli_defer_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/deferred_cleanup.lsyn" visited)
set_tests_properties(cli_defer_jit PROPERTIES PASS_REGULAR_EXPRESSION "\\[10, 0, 11, 1, 2, 3\\]")
add_test(NAME cli_take_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/ownership.lsyn" rebuild)
set_tests_properties(cli_take_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "hello world")
add_test(NAME cli_take_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/ownership.lsyn" pipeline)
set_tests_properties(cli_take_jit PROPERTIES PASS_REGULAR_EXPRESSION "contents")
add_test(NAME cli_shared_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/shared.lsyn" report "[1, 2]")
set_tests_properties(cli_shared_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "[(]true, false, \\[1, 2\\], \\[1, 2, 99\\][)]")
add_test(NAME cli_shared_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/shared.lsyn" report "[1, 2]")
set_tests_properties(cli_shared_jit PROPERTIES PASS_REGULAR_EXPRESSION "[(]true, false, \\[1, 2\\], \\[1, 2, 99\\][)]")
add_test(NAME cli_effect_summary COMMAND syntrel effects "${PROJECT_SOURCE_DIR}/examples/working/effects.lsyn" report)
set_tests_properties(cli_effect_summary PROPERTIES PASS_REGULAR_EXPRESSION "inferred \\[identity\\]; published \\[identity\\]")
add_test(NAME cli_effect_execution COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/effects.lsyn" report 9)
set_tests_properties(cli_effect_execution PROPERTIES PASS_REGULAR_EXPRESSION "[(]10, true[)]")
add_test(NAME cli_callable_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/callables.lsyn" report true "[1, 2, 3]")
set_tests_properties(cli_callable_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "\\[2, 3, 4\\]")
add_test(NAME cli_callable_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/callables.lsyn" report false "[1, 2, 3]")
set_tests_properties(cli_callable_jit PROPERTIES PASS_REGULAR_EXPRESSION "\\[0, 1, 2\\]")
add_test(NAME cli_closure_interpreter COMMAND syntrel run "${PROJECT_SOURCE_DIR}/examples/working/closures.lsyn" report 10 "[1, 2, 3]")
set_tests_properties(cli_closure_interpreter PROPERTIES PASS_REGULAR_EXPRESSION "\\[11, 12, 13\\]")
add_test(NAME cli_closure_jit COMMAND syntrel jit "${PROJECT_SOURCE_DIR}/examples/working/closures.lsyn" report -2 "[1, 2, 3]")
set_tests_properties(cli_closure_jit PROPERTIES PASS_REGULAR_EXPRESSION "\\[-1, 0, 1\\]")

add_test(NAME cli_entry COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/entry.lsyn"
    "-DCXX=${CMAKE_CXX_COMPILER}"
    "-DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/compiler/include"
    "-DLIST_RUNTIME=$<TARGET_FILE:lang_list_runtime>"
    "-DBLOB_RUNTIME=$<TARGET_FILE:lang_blob_runtime>"
    "-DBIG_RUNTIME=$<TARGET_FILE:lang_bigint_runtime>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_entry.cmake")

add_test(NAME cli_console COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/console.lsyn"
    "-DTOOL=${PROJECT_SOURCE_DIR}/examples/working/text_cli.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_console.cmake")

add_executable(lang-console-runtime-tests console_runtime_tests.cpp)
target_link_libraries(lang-console-runtime-tests PRIVATE lang_console_runtime)
target_compile_options(lang-console-runtime-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME console_runtime COMMAND lang-console-runtime-tests)

add_test(NAME cli_build COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DTOOL=${PROJECT_SOURCE_DIR}/examples/working/text_cli.lsyn"
    "-DCONSOLE=${PROJECT_SOURCE_DIR}/examples/working/console.lsyn"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DNM=${CMAKE_NM}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_build.cmake")

add_test(NAME cli_script COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DSCRIPT=${PROJECT_SOURCE_DIR}/examples/working/script.lsyn"
    "-DFORMATTED=${PROJECT_SOURCE_DIR}/examples/working/formatted_text.lsyn"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_script.cmake")

add_test(NAME cli_repl COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_repl.cmake")

add_test(NAME cli_repl_jit COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DREPL_OPTION=--jit"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_repl.cmake")

add_test(NAME cli_modules COMMAND "${CMAKE_COMMAND}"
    "-DLINK_REPORT=${LANG_LINK_DEPENDENCY_FILE}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DNM=${CMAKE_NM}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_modules.cmake")

if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME native_components COMMAND lang-native-tests --components "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_components COMMAND "${CMAKE_COMMAND}"
        "-DCXX=${CMAKE_CXX_COMPILER}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DHOST_APPLE=${APPLE}"
        "-DNM=${CMAKE_NM}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_components.cmake")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(CheckCXXSymbolExists)
    check_cxx_symbol_exists(posix_spawn_file_actions_addclosefrom_np "spawn.h" LANG_HAVE_SPAWN_CLOSEFROM)
endif()
if(APPLE OR LANG_HAVE_SPAWN_CLOSEFROM)
    add_executable(lang-capture-fixture capture_fixture.c)
    add_test(NAME cli_streaming COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DFIXTURE=$<TARGET_FILE:lang-capture-fixture>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/stream_count.lsyn"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_streaming.cmake")
    add_test(NAME cli_capture COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DNM=${CMAKE_NM}"
        "-DFIXTURE=$<TARGET_FILE:lang-capture-fixture>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/capture_log.lsyn"
        "-DPIPELINE=${PROJECT_SOURCE_DIR}/examples/working/process_pipeline.lsyn"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_capture.cmake")
endif()

if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME cli_bundle COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DHOST_APPLE=${APPLE}"
        "-DNM=${CMAKE_NM}"
        "-DARCH=${CMAKE_SYSTEM_PROCESSOR}"
        "-DLLVM_OBJDUMP=${LLVM_TOOLS_BINARY_DIR}/llvm-objdump"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_bundle.cmake")
    add_test(NAME cli_float COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_float.cmake")
    add_test(NAME cli_files COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/file_copy.lsyn"
        "-DNM=${CMAKE_NM}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_files.cmake")
    add_test(NAME cli_float_text COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/average_cli.lsyn"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_float_text.cmake")
endif()

add_test(NAME cli_std_sources COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/file_stats.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_std_sources.cmake")

add_test(NAME cli_json COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/file_stats.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_json.cmake")

add_test(NAME cli_field_defaults COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_field_defaults.cmake")

add_test(NAME cli_sequence_patterns COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_sequence_patterns.cmake")

add_test(NAME cli_local_blocks COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_local_blocks.cmake")

add_test(NAME cli_value_blocks COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_value_blocks.cmake")

add_test(NAME cli_match_places COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/telemetry_report.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_match_places.cmake")

add_test(NAME cli_result_combinators COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/result_pipeline.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_result_combinators.cmake")

if(UNIX)
    add_executable(lang-task-tests task_scope.cpp)
    target_link_libraries(lang-task-tests PRIVATE lang_files_runtime lang_tasks_runtime Threads::Threads)
    add_test(NAME task_scope COMMAND lang-task-tests)
    add_test(NAME cli_task_scope COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_task_scope.cmake")
    add_test(NAME cli_computation_tasks COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:syntrel>"
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/parallel_primes.lsyn"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_computation_tasks.cmake")
endif()

add_executable(lang-task-memory-tests task_memory_tests.cpp)
target_link_libraries(lang-task-memory-tests PRIVATE lang_tasks_runtime lang_list_runtime lang_bigint_runtime lang_blob_runtime)
target_compile_options(lang-task-memory-tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME task_memory COMMAND lang-task-memory-tests)

if(LANG_LINK_DEPENDENCY_FILE AND UNIX)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME cli_aot_cache COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_aot_cache.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_aot_cache PROPERTIES TIMEOUT 90)
        add_test(NAME cli_link_session COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_link_session.py"
            "$<TARGET_FILE:syntrel>" "${CMAKE_CURRENT_BINARY_DIR}" ${LANG_SESSION_TRANSPORT})
        set_tests_properties(cli_link_session PROPERTIES TIMEOUT 45)
        add_test(NAME cli_graph_cache COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../benchmark-graph.py" --cli "$<TARGET_FILE:syntrel>"
            --modules 31 --width 6 --cache-bytes 131072 --edits 2 --require-partial --resources)
        set_tests_properties(cli_graph_cache PROPERTIES TIMEOUT 90)
        add_test(NAME cli_shared_cache COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../benchmark-graph.py" --cli "$<TARGET_FILE:syntrel>"
            --modules 31 --width 6 --shared --edits 2 --require-elastic --resources)
        set_tests_properties(cli_shared_cache PROPERTIES TIMEOUT 90)
    endif()
endif()

if(UNIX)
    add_executable(lang-link-snapshot-tests link_snapshot_tests.cpp ../src/link_snapshot.cpp)
    target_link_libraries(lang-link-snapshot-tests PRIVATE lang_core Threads::Threads)
    target_compile_options(lang-link-snapshot-tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME link_snapshot COMMAND lang-link-snapshot-tests)
    set_tests_properties(link_snapshot PROPERTIES TIMEOUT 30)
endif()

add_test(NAME cli_list_pipeline COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/list_pipeline.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_list_pipeline.cmake")

add_test(NAME cli_collections COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/frequencies.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_collections.cmake")

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME sanitizer_gate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_gate.py")
    set_tests_properties(sanitizer_gate PROPERTIES TIMEOUT 90)
    add_test(NAME cli_repl_modules COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_repl_modules.py"
        "$<TARGET_FILE:syntrel>" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(cli_repl_modules PROPERTIES TIMEOUT 40)
endif()

if(UNIX AND LANG_HAVE_HISTEDIT AND LANG_EDIT_LIBRARY AND Python3_Interpreter_FOUND)
    add_test(NAME cli_repl_tab COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_repl_tab.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_repl_tab PROPERTIES TIMEOUT 35)
endif()

add_test(NAME cli_steps COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/million_sum.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_steps.cmake")

add_test(NAME cli_memory COMMAND "${CMAKE_COMMAND}"
    "-DCLI=$<TARGET_FILE:syntrel>"
    "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
    "-DSOURCE=${PROJECT_SOURCE_DIR}/examples/working/large_list.lsyn"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_memory.cmake")

if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME cli_wc COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_wc.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/wc.lsyn")
    set_tests_properties(cli_wc PROPERTIES TIMEOUT 90)
endif()

if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME cli_utf8_stream COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_utf8_stream.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/utf8_check.lsyn")
    set_tests_properties(cli_utf8_stream PROPERTIES TIMEOUT 90)
endif()

if(UNIX AND Python3_Interpreter_FOUND)
    add_executable(lang-publication-tests file_publication.cpp)
    target_link_libraries(lang-publication-tests PRIVATE lang_files_runtime Threads::Threads)
    add_test(NAME file_publication COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/file_publication.py" "$<TARGET_FILE:lang-publication-tests>")
    set_tests_properties(file_publication PROPERTIES TIMEOUT 40)
    add_test(NAME cli_cache COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_cache.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_cache PROPERTIES TIMEOUT 120)
    add_test(NAME cli_wall COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_wall.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working" "$<TARGET_EXISTS:lang-capture-fixture>")
    set_tests_properties(cli_wall PROPERTIES TIMEOUT 120)
    add_test(NAME cli_output_timeout COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_output_timeout.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_output_timeout PROPERTIES TIMEOUT 90)
    add_test(NAME cli_stdin COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_stdin.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working")
    set_tests_properties(cli_stdin PROPERTIES TIMEOUT 90)
endif()

if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME cli_input COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_input.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/input_summary.lsyn")
    set_tests_properties(cli_input PROPERTIES TIMEOUT 120)
    add_test(NAME cli_reader_generic COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_reader_generic.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/line_window.lsyn")
    set_tests_properties(cli_reader_generic PROPERTIES TIMEOUT 120)
    add_test(NAME cli_check_api COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_check_api.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_check_api PROPERTIES TIMEOUT 30)
    add_test(NAME cli_packages COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_packages.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_packages PROPERTIES TIMEOUT 90)
    add_test(NAME cli_package_versions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_package_versions.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_package_versions PROPERTIES TIMEOUT 90)
    if(APPLE OR LANG_HAVE_SPAWN_CLOSEFROM)
        add_test(NAME cli_child COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_child.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_child PROPERTIES TIMEOUT 90)
        add_test(NAME cli_git_sources COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_git_sources.py" "$<TARGET_FILE:syntrel>")
        add_test(NAME cli_git_scale COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_git_scale.py" "$<TARGET_FILE:syntrel>")
        add_test(NAME cli_git_https COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_git_https.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_git_sources cli_git_scale cli_git_https PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME cli_registry COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_registry.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_registry PROPERTIES TIMEOUT 30)
    add_test(NAME cli_format_groups COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_format_groups.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_format_groups PROPERTIES TIMEOUT 180)
    add_test(NAME cli_bigint_values COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_bigint_values.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_bigint_values PROPERTIES TIMEOUT 90)
    add_test(NAME cli_power COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_power.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_power PROPERTIES TIMEOUT 90)
    add_test(NAME cli_sort COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_sort.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_sort PROPERTIES TIMEOUT 90)
    add_test(NAME cli_test_runner COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_test_runner.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_test_runner PROPERTIES TIMEOUT 60)
    add_test(NAME cli_test_session COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_test_session.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_test_session PROPERTIES TIMEOUT 60)
    add_test(NAME cli_test_proofs COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_test_proofs.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_test_proofs PROPERTIES TIMEOUT 90)
    add_test(NAME cli_check_cache COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_check_cache.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_check_cache PROPERTIES TIMEOUT 90)
    add_test(NAME cli_project_entry COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_project_entry.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_project_entry PROPERTIES TIMEOUT 90)
    add_test(NAME cli_package_scale COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_package_scale.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_package_scale PROPERTIES TIMEOUT 120)
    add_test(NAME cli_package_lock COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_package_lock.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_package_lock PROPERTIES TIMEOUT 90)
    add_test(NAME cli_prerelease COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prerelease.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prerelease PROPERTIES TIMEOUT 90)
    add_test(NAME cli_package_catalog COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_package_catalog.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_package_catalog PROPERTIES TIMEOUT 90)
    add_test(NAME cli_check_release COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_check_release.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_check_release PROPERTIES TIMEOUT 30)
    add_test(NAME cli_inferred_errors COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_inferred_errors.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/inferred_errors.lsyn")
    set_tests_properties(cli_inferred_errors PROPERTIES TIMEOUT 90)
    add_test(NAME cli_fallible_context COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_fallible_context.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/fallible_context.lsyn")
    set_tests_properties(cli_fallible_context PROPERTIES TIMEOUT 120)
    add_test(NAME cli_resource COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_resource.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/resource.lsyn")
    set_tests_properties(cli_resource PROPERTIES TIMEOUT 120)
    add_test(NAME cli_resource_exits COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_resource_exits.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_resource_exits PROPERTIES TIMEOUT 150)
    add_test(NAME cli_prove_model COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prove_model.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prove_model PROPERTIES TIMEOUT 90)
    add_test(NAME cli_prove COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prove.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prove PROPERTIES TIMEOUT 120)
    add_test(NAME cli_prove_exhaustive COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prove_exhaustive.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prove_exhaustive PROPERTIES TIMEOUT 120)
    add_test(NAME cli_prove_session COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prove_session.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prove_session PROPERTIES TIMEOUT 90)
    add_test(NAME cli_prove_generated COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_prove_generated.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_prove_generated PROPERTIES TIMEOUT 120)
    add_test(NAME cli_elide_proven COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_elide_proven.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_elide_proven PROPERTIES TIMEOUT 120)
    add_test(NAME cli_task_take COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_task_take.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_task_take PROPERTIES TIMEOUT 180)
    add_test(NAME cli_interface_ownership COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_interface_ownership.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_interface_ownership PROPERTIES TIMEOUT 90)
    add_test(NAME cli_ownership_conditions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_ownership_conditions.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_ownership_conditions PROPERTIES TIMEOUT 150)
    add_test(NAME cli_noncopyable COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_noncopyable.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/noncopyable.lsyn")
    set_tests_properties(cli_noncopyable PROPERTIES TIMEOUT 120)
    add_test(NAME cli_context COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_context.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/context.lsyn")
    set_tests_properties(cli_context PROPERTIES TIMEOUT 120)
    add_test(NAME cli_reader_outcomes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_reader_outcomes.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/checked_feed.lsyn")
    set_tests_properties(cli_reader_outcomes PROPERTIES TIMEOUT 120)
    add_test(NAME cli_readers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_readers.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/table_rows.lsyn")
    set_tests_properties(cli_readers PROPERTIES TIMEOUT 120)
    add_test(NAME cli_stack COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_stack.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_stack PROPERTIES TIMEOUT 120)
    add_test(NAME cli_nesting COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_nesting.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_nesting PROPERTIES TIMEOUT 120)
    add_test(NAME cli_match_coverage COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_match_coverage.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_match_nested COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_match_nested.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_match_nested PROPERTIES TIMEOUT 120)
    add_test(NAME cli_match_sequences COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_match_sequences.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_match_sequences PROPERTIES TIMEOUT 120)
    add_test(NAME cli_match_examples COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_match_examples.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_spelling COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_spelling.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_method_hints COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_method_hints.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_primitive_extensions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_primitive_extensions.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_text_extensions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_text_extensions.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_receiver_context COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_receiver_context.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_argument_types COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_argument_types.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_constants COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_constants.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_constants PROPERTIES TIMEOUT 120)
    add_test(NAME cli_chains COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_chains.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_chains PROPERTIES TIMEOUT 180)
    add_test(NAME cli_large_arrays COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_large_arrays.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_large_arrays PROPERTIES TIMEOUT 180)
    add_test(NAME cli_wide_calls COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_wide_calls.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_wide_calls PROPERTIES TIMEOUT 180)
    add_test(NAME cli_deep_types COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_deep_types.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_deep_types PROPERTIES TIMEOUT 180)
    add_test(NAME cli_call_trace COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_call_trace.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_call_trace PROPERTIES TIMEOUT 120)
    add_test(NAME cli_iteration_sites COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_iteration_sites.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_iteration_sites PROPERTIES TIMEOUT 90)
    add_test(NAME cli_float_bytes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_float_bytes.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_float_bytes PROPERTIES TIMEOUT 120)
    add_test(NAME cli_float_decimal COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_float_decimal.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_float_decimal PROPERTIES TIMEOUT 120)
    add_test(NAME cli_find COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_find.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_find PROPERTIES TIMEOUT 60)
    add_test(NAME cli_object_targets COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_object_targets.py" "$<TARGET_FILE:syntrel>" "${SYNTREL_MIPS}" "${SYNTREL_ARM}" ${SYNTREL_EXTRA_TARGETS})
    set_tests_properties(cli_object_targets PROPERTIES TIMEOUT 90)
    foreach(mode both aot)
        add_test(NAME cli_elf64_${mode} COMMAND "$<TARGET_FILE:syntrel>"
            test --${mode} "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/elf64.lsyn")
        set_tests_properties(cli_elf64_${mode} PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION "1 passed, 0 failed")
    endforeach()
    add_test(NAME cli_sv39 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_sv39.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_sv39 PROPERTIES TIMEOUT 90)
    add_test(NAME cli_verified_checks COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_verified_checks.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_verified_checks PROPERTIES TIMEOUT 90)
    add_test(NAME cli_array_bounds COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_array_bounds.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_array_bounds PROPERTIES TIMEOUT 90)
    add_test(NAME cli_array_lengths COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_array_lengths.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_array_lengths PROPERTIES TIMEOUT 90)
    add_test(NAME cli_ring COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_ring.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_ring PROPERTIES TIMEOUT 120)
    if(Python3_VERSION VERSION_GREATER_EQUAL "3.9")
        add_test(NAME cli_step_graph COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_step_graph.py" "$<TARGET_FILE:syntrel>" graph)
        add_test(NAME cli_step_graph_loops COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_step_graph.py" "$<TARGET_FILE:syntrel>" loops)
        set_tests_properties(cli_step_graph cli_step_graph_loops PROPERTIES TIMEOUT 60)
    endif()
    add_test(NAME cli_frames COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_frames.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_frames PROPERTIES TIMEOUT 150)
    add_test(NAME cli_scheduler COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_scheduler.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_scheduler PROPERTIES TIMEOUT 90)
    if("RISCV" IN_LIST SYNTREL_EXTRA_TARGETS)
        add_test(NAME cli_riscv_elf COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_riscv_elf.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_riscv_elf PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
        add_test(NAME cli_riscv_tasks COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_riscv_tasks.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_riscv_tasks PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
        add_test(NAME cli_riscv_parallel COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_riscv_parallel.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_riscv_parallel PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
        add_test(NAME cli_riscv_boot COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_riscv_boot.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_riscv_boot PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
    endif()
    if(SYNTREL_ARM AND (DEFINED ENV{ANDROID_NDK_HOME} OR DEFINED ENV{ANDROID_NDK_ROOT}))
        find_program(AAR_JAVAC javac)
        find_program(AAR_JAR jar)
        if(AAR_JAVAC AND AAR_JAR)
            add_test(NAME cli_aar COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/cli_aar.py" "$<TARGET_FILE:syntrel>")
            set_tests_properties(cli_aar PROPERTIES TIMEOUT 360)
        endif()
    endif()
    if(APPLE)
        add_test(NAME cli_macos COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_macos.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_macos PROPERTIES TIMEOUT 360)
        execute_process(COMMAND /usr/bin/xcrun --sdk iphoneos --show-sdk-path
            RESULT_VARIABLE ios_sdk_status OUTPUT_QUIET ERROR_QUIET TIMEOUT 10)
        execute_process(COMMAND /usr/bin/xcrun --sdk iphonesimulator --show-sdk-path
            RESULT_VARIABLE ios_sim_status OUTPUT_QUIET ERROR_QUIET TIMEOUT 10)
        if(ios_sdk_status STREQUAL "0" AND ios_sim_status STREQUAL "0")
            add_test(NAME cli_xcframework COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/cli_xcframework.py" "$<TARGET_FILE:syntrel>")
            set_tests_properties(cli_xcframework PROPERTIES TIMEOUT 360)
        endif()
    endif()
    find_program(PLAN9_CLANG clang)
    find_program(PLAN9_LLD ld.lld)
    if(PLAN9_CLANG AND PLAN9_LLD)
        add_test(NAME cli_plan9 COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/cli_plan9.py" "$<TARGET_FILE:syntrel>")
        set_tests_properties(cli_plan9 PROPERTIES TIMEOUT 90
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<PATH:GET_PARENT_PATH,${PLAN9_CLANG}>;PATH=path_list_prepend:$<PATH:GET_PARENT_PATH,${PLAN9_LLD}>")
    endif()
    add_test(NAME cli_ui COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_ui.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_ui PROPERTIES TIMEOUT 90)
    add_test(NAME cli_recipes COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_recipes.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_recipes PROPERTIES TIMEOUT 120)
    add_test(NAME cli_masked_cast COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_masked_cast.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_masked_cast PROPERTIES TIMEOUT 90)
    add_test(NAME cli_integer_bytes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_integer_bytes.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_integer_bytes PROPERTIES TIMEOUT 120)
    add_test(NAME cli_ip COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_ip.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_ip PROPERTIES TIMEOUT 120)
    add_test(NAME cli_uri COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_uri.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_uri PROPERTIES TIMEOUT 120)
    add_test(NAME cli_base64 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_base64.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_base64 PROPERTIES TIMEOUT 120)
    add_test(NAME cli_digest COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_digest.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_fieldgen COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_fieldgen.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_fieldgen PROPERTIES TIMEOUT 120)
    add_test(NAME cli_cursors COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_cursors.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/cursors.lsyn")
    set_tests_properties(cli_cursors PROPERTIES TIMEOUT 90)
    add_test(NAME cli_enumerated_values COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_enumerated_values.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/enumerated_values.lsyn")
    set_tests_properties(cli_enumerated_values PROPERTIES TIMEOUT 90)
    add_test(NAME cli_enumerate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_enumerate.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/enumerate.lsyn")
    set_tests_properties(cli_enumerate PROPERTIES TIMEOUT 90)
    add_test(NAME cli_lines COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_lines.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/number_lines.lsyn")
    set_tests_properties(cli_lines PROPERTIES TIMEOUT 90)
endif()

if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME cli_text_fields COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_text_fields.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/ctest_summary.lsyn")
    set_tests_properties(cli_text_fields PROPERTIES TIMEOUT 90)
    add_test(NAME cli_bytes_split COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_bytes_split.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_bytes_split PROPERTIES TIMEOUT 90)
    add_test(NAME cli_large_values COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_large_values.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_large_values PROPERTIES TIMEOUT 120)
    add_test(NAME cli_list_bounds COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_list_bounds.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_byte_range COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_byte_range.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_no_blob_copy COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_no_blob_copy.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_cost_compare COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_cost_compare.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_live_branches COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_live_branches.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_live_branches PROPERTIES TIMEOUT 60)
    add_test(NAME cli_data_cost COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_data_cost.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_application_limits COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_application_limits.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_application_limits PROPERTIES TIMEOUT 120)
    add_test(NAME cli_log_summary COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_log_summary.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/log_summary.lsyn")
    set_tests_properties(cli_log_summary PROPERTIES TIMEOUT 180)
    add_test(NAME cli_log_channels COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_log_channels.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/log_summary.lsyn")
    set_tests_properties(cli_log_channels PROPERTIES TIMEOUT 90)
    add_test(NAME cli_log_session COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_log_session.py" "$<TARGET_FILE:syntrel>"
        "${PROJECT_SOURCE_DIR}/examples/working/log_summary.lsyn")
    set_tests_properties(cli_log_session PROPERTIES TIMEOUT 180)
endif()

if(TARGET syntrel-sdk AND Python3_Interpreter_FOUND)
    add_test(NAME cli_tutorial COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cli_tutorial.py"
        "$<TARGET_FILE:syntrel>" "${PROJECT_SOURCE_DIR}/docs/tutorial/examples" "$<TARGET_EXISTS:lang-capture-fixture>")
    set_tests_properties(cli_tutorial PROPERTIES TIMEOUT 120)
    add_test(NAME cli_sdk COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cli_sdk.py"
        "${CMAKE_COMMAND}" "${PROJECT_BINARY_DIR}" "$<CONFIG>")
    set_tests_properties(cli_sdk PROPERTIES TIMEOUT 150)
    if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME sdk_switch COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/sdk_switch.py")
        set_tests_properties(sdk_switch PROPERTIES TIMEOUT 60)
    endif()
endif()

if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME cli_json_arrays COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_arrays.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_json_patch COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_patch.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_json_merge COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_merge.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_csv_output COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_csv_output.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_csv_output PROPERTIES TIMEOUT 120)
    add_test(NAME cli_csv_typed COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_csv_typed.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_csv_typed PROPERTIES TIMEOUT 120)
    add_test(NAME cli_csv_named COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_csv_named.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_csv_named PROPERTIES TIMEOUT 120)
    add_test(NAME cli_csv COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_csv.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_csv PROPERTIES TIMEOUT 120)
    add_test(NAME cli_json_document COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_document.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_json_strings COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_strings.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_json_bytes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_bytes.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_file_limits COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_file_limits.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_file_limits PROPERTIES TIMEOUT 120)
    add_test(NAME cli_ui_worker COMMAND syntrel test --both tests/worker_test.lsyn)
    add_test(NAME cli_ui_worker_aot COMMAND syntrel test --aot tests/worker_test.lsyn)
    set_tests_properties(cli_ui_worker cli_ui_worker_aot PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/examples/ui" TIMEOUT 60)
    add_test(NAME cli_ui_local COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_ui_local.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_ui_local PROPERTIES TIMEOUT 90)
    add_test(NAME cli_tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_tcp.py" "$<TARGET_FILE:syntrel>")
    add_executable(edge-workers "${PROJECT_SOURCE_DIR}/examples/edge/http/workers.c")
    target_compile_features(edge-workers PRIVATE c_std_11)
    add_test(NAME cli_load_client COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/edge/http/reference/test_client.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_load_client PROPERTIES TIMEOUT 90)
    add_test(NAME cli_worker_report COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/edge/http/reference/test_worker_report.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_worker_report PROPERTIES TIMEOUT 90)
    add_test(NAME cli_dns COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_dns.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_dns PROPERTIES TIMEOUT 90)
    add_test(NAME cli_websocket COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_websocket.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_websocket PROPERTIES TIMEOUT 150)
    add_test(NAME cli_http2 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_http2.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_http2 PROPERTIES TIMEOUT 150)
    add_test(NAME cli_binary_header COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_binary_header.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_binary_header PROPERTIES TIMEOUT 90)
    add_test(NAME cli_packed_fields COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_packed_fields.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_packed_fields PROPERTIES TIMEOUT 240)
    add_test(NAME cli_shrink COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_shrink.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_shrink PROPERTIES TIMEOUT 90)
    add_test(NAME cli_header_samples COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_header_samples.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_header_samples PROPERTIES TIMEOUT 90)
    add_test(NAME cli_header_input COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_header_input.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_header_input PROPERTIES TIMEOUT 90)
    add_test(NAME cli_header_stream COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_header_stream.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_header_stream PROPERTIES TIMEOUT 90)
    add_test(NAME cli_length_stream COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_header_stream.py" "$<TARGET_FILE:syntrel>" --length)
    set_tests_properties(cli_length_stream PROPERTIES TIMEOUT 90)
    add_test(NAME cli_udp_lengths COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_udp_lengths.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_udp_lengths PROPERTIES TIMEOUT 90)
    add_test(NAME cli_binary_contract COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/protocol/test.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_binary_contract PROPERTIES TIMEOUT 90)
    add_test(NAME cli_edge_contract COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/edge/http/contract/test.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_edge_contract PROPERTIES TIMEOUT 90)
    add_test(NAME cli_edge_http COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/edge/http/native_check.py" "$<TARGET_FILE:syntrel>" "$<TARGET_FILE:edge-workers>")
    add_test(NAME cli_kv_interrupt COMMAND syntrel test --both tests/interrupt_test.lsyn)
    add_test(NAME cli_kv_interrupt_aot COMMAND syntrel test --aot tests/interrupt_test.lsyn)
    set_tests_properties(cli_kv_interrupt cli_kv_interrupt_aot PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/examples/kv" TIMEOUT 90)
    # Keep repeated JIT startups for each journal scenario within its own timeout.
    add_test(NAME cli_kv COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/kv/check.py" "$<TARGET_FILE:syntrel>" replay)
    foreach(section IN ITEMS batches records index)
        add_test(NAME cli_kv_${section} COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/examples/kv/check.py" "$<TARGET_FILE:syntrel>" ${section})
        set_tests_properties(cli_kv_${section} PROPERTIES TIMEOUT 150)
    endforeach()
    add_test(NAME cli_kv_checkpoint COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/kv/check_checkpoint.py" "$<TARGET_FILE:syntrel>")
    add_test(NAME cli_kv_service COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/examples/kv/check_service.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_tcp cli_edge_http cli_kv_service cli_kv cli_kv_checkpoint PROPERTIES TIMEOUT 150)
    add_test(NAME cli_json_files COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_files.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_json_files PROPERTIES TIMEOUT 180)
    add_test(NAME cli_json_byte_binding COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli_json_byte_binding.py" "$<TARGET_FILE:syntrel>")
    set_tests_properties(cli_json_arrays cli_json_document cli_json_merge cli_json_patch PROPERTIES TIMEOUT 120)
    set_tests_properties(cli_json_strings cli_json_bytes cli_json_byte_binding PROPERTIES TIMEOUT 180)
endif()

option(LANG_FUZZ_FRONTEND "Instrument lang_core and build the Clang libFuzzer driver" OFF)
if(LANG_FUZZ_FRONTEND)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "LANG_FUZZ_FRONTEND requires Clang with compiler-rt libFuzzer")
    endif()
    target_compile_options(lang_core PRIVATE -fsanitize=fuzzer-no-link,address,undefined
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(lang_core INTERFACE -fsanitize=address,undefined)
    add_executable(lang-fuzz-frontend fuzz_frontend.cpp)
    target_link_libraries(lang-fuzz-frontend PRIVATE lang_core)
    target_compile_options(lang-fuzz-frontend PRIVATE -fsanitize=fuzzer-no-link,address,undefined
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(lang-fuzz-frontend PRIVATE -fsanitize=fuzzer)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME fuzz_frontend COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/run_frontend_fuzz.py" $<TARGET_FILE:lang-fuzz-frontend>)
    set_tests_properties(fuzz_frontend PROPERTIES TIMEOUT 180 LABELS fuzz)
endif()

function(lang_runtime_fuzzer name seed)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "lang-fuzz-${name} requires Clang with compiler-rt libFuzzer")
    endif()
    add_executable(lang-fuzz-${name} fuzz_${name}.cpp ${ARGN})
    target_include_directories(lang-fuzz-${name} PRIVATE ../include)
    target_compile_options(lang-fuzz-${name} PRIVATE -fsanitize=fuzzer-no-link,address,undefined
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(lang-fuzz-${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    add_test(NAME fuzz_${name} COMMAND lang-fuzz-${name} -runs=100000 -seed=${seed} -max_len=4096 -timeout=10)
    set_tests_properties(fuzz_${name} PROPERTIES TIMEOUT 120 LABELS fuzz)
endfunction()

option(LANG_FUZZ_BLOB "Build an isolated libFuzzer driver for Text and Bytes ABI decoding" OFF)
if(LANG_FUZZ_BLOB)
    lang_runtime_fuzzer(blob 319 ../runtime/blob.cpp)
    target_include_directories(lang-fuzz-blob SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(lang-fuzz-blob PRIVATE ${LANG_LLVM_CORE_LIBRARIES})
endif()

option(LANG_FUZZ_COLLECTIONS "Build an isolated libFuzzer driver for Array and List ABI" OFF)
if(LANG_FUZZ_COLLECTIONS)
    lang_runtime_fuzzer(collections 320 ../runtime/list.cpp ../runtime/list_wire.cpp)
endif()

option(LANG_ASAN_RUNTIME "Run standalone runtime tests under ASan and UBSan" OFF)
if(LANG_ASAN_RUNTIME)
    add_test(NAME runtime_asan_ubsan COMMAND "${CMAKE_COMMAND}" -E env "CXX=${CMAKE_CXX_COMPILER}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../run-runtime-sanitizers.sh")
    set_tests_properties(runtime_asan_ubsan PROPERTIES TIMEOUT 360 LABELS "asan;ubsan")
endif()

option(LANG_TSAN_RUNTIME "Run standalone threaded runtime tests under ThreadSanitizer" OFF)
if(LANG_TSAN_RUNTIME)
    add_test(NAME runtime_tsan COMMAND "${CMAKE_COMMAND}" -E env "CXX=${CMAKE_CXX_COMPILER}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../run-runtime-sanitizers.sh" --thread)
    set_tests_properties(runtime_tsan PROPERTIES TIMEOUT 240 LABELS tsan)
endif()

option(LANG_FUZZ_MIXED "Build the mixed payload ABI libFuzzer driver" OFF)
if(LANG_FUZZ_MIXED)
    lang_runtime_fuzzer(mixed 321 ../runtime/list.cpp ../runtime/list_wire.cpp
        ../runtime/bigint.cpp ../runtime/blob.cpp)
endif()

option(LANG_ASAN_AOT "Check host Syntrel objects and their runtime under AddressSanitizer" OFF)
option(LANG_TSAN_AOT "Check host Syntrel workers and their runtime under ThreadSanitizer" OFF)
add_executable(lang-native-result-tests native_result_tests.cpp)
target_compile_options(lang-native-result-tests PRIVATE -Wall -Wextra -Wpedantic)
if(LANG_ASAN_AOT)
    # Instrument the actual host decoder, independently of generated objects.
    target_sources(lang-native-result-tests PRIVATE ../src/native_abi.cpp)
    target_link_libraries(lang-native-result-tests PRIVATE lang_core)
    target_compile_options(lang-native-result-tests PRIVATE -O1 -g -fsanitize=address,undefined
        -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(lang-native-result-tests PRIVATE -fsanitize=address,undefined)
    add_test(NAME native_result_asan COMMAND lang-native-result-tests)
    set_tests_properties(native_result_asan PROPERTIES TIMEOUT 60 LABELS "asan;ubsan")
else()
    target_link_libraries(lang-native-result-tests PRIVATE lang_native)
    add_test(NAME native_result COMMAND lang-native-result-tests)
endif()
if(LANG_ASAN_AOT OR LANG_TSAN_AOT)
    if(NOT UNIX OR CMAKE_CROSSCOMPILING OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "AOT sanitizers require a native Unix Clang build")
    endif()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(lang-sanitizer-emit sanitizer_emit.cpp)
    target_link_libraries(lang-sanitizer-emit PRIVATE lang_native)
    function(lang_sanitized_process name flags labels)
        set(runtime lang-${name}-runtime)
        add_library(${runtime} STATIC
            ../runtime/process_main.cpp ../runtime/process_runner.cpp ../runtime/call_trace.cpp
            ../runtime/console.cpp ../runtime/blob.cpp ../runtime/bigint.cpp
            ../runtime/list.cpp ../runtime/tasks.cpp cancel_probe.cpp)
        target_include_directories(${runtime} PRIVATE ../include)
        target_compile_options(${runtime} PRIVATE -O1 -g "-fsanitize=${flags}"
            -fno-sanitize-recover=all -fno-omit-frame-pointer)
        add_test(NAME aot_${name} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_aot.py"
            "${name}" "$<TARGET_FILE:lang-sanitizer-emit>" "${CMAKE_CXX_COMPILER}" "${CMAKE_NM}" "$<TARGET_FILE:${runtime}>")
        set_tests_properties(aot_${name} PROPERTIES TIMEOUT 180 LABELS "${labels}")
    endfunction()
    if(LANG_ASAN_AOT)
        lang_sanitized_process(asan address,undefined "asan;ubsan")
    endif()
    if(LANG_TSAN_AOT)
        lang_sanitized_process(tsan thread tsan)
        target_sources(lang-tsan-runtime PRIVATE tsan_control.cpp)
    endif()
endif()
