function(install_sdk_tutorial)
    # The installed tutorial lives beside examples and stdlib, without the
    # repository's docs/ parent. Keep its direct links relative to the SDK.
    set(course "${PROJECT_SOURCE_DIR}/docs/tutorial")
    set(handbook "${CMAKE_CURRENT_BINARY_DIR}/sdk-tutorial")
    file(MAKE_DIRECTORY "${handbook}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${course}/README.md" "${PROJECT_SOURCE_DIR}/docs/implementation.md"
        "${PROJECT_SOURCE_DIR}/examples/kv/README.md")
    file(READ "${course}/README.md" guide)
    string(REPLACE "](../../examples/working/" "](../examples/" guide "${guide}")
    string(REPLACE "](../../examples/" "](../examples/" guide "${guide}")
    string(REPLACE "](../../compiler/tests/fixtures/" "](../examples/" guide "${guide}")
    string(REPLACE "](../implementation.md#" "](implementation.md#" guide "${guide}")
    string(REPLACE "syntrel run examples/working/closures.lsyn" "syntrel run ../examples/closures.lsyn" guide "${guide}")
    file(WRITE "${handbook}/README.md" "${guide}")

    # Include the exact implementation notes linked by the lessons. References
    # within the notes to compiler development files point to the source tree.
    set(repo "https://github.com/ASlava12/Syntrel/blob/main")
    file(READ "${PROJECT_SOURCE_DIR}/docs/implementation.md" journal)
    string(REGEX MATCHALL "implementation[.]md#[^)]*-adr-[0-9]+" links "${guide}")
    list(REMOVE_DUPLICATES links)
    set(notes "# Заметки о реализации из учебника Syntrel\n")
    foreach(link IN LISTS links)
        string(REGEX MATCH "[0-9]+$" number "${link}")
        string(FIND "${journal}" " (ADR ${number})\n" position)
        if(position LESS 0)
            message(FATAL_ERROR "Missing tutorial chapter: ${link}")
        endif()
        string(SUBSTRING "${journal}" 0 ${position} before)
        string(FIND "${before}" "\n## " start REVERSE)
        string(SUBSTRING "${journal}" ${start} -1 section)
        string(FIND "${section}" "\n\n## " stop)
        string(SUBSTRING "${section}" 0 ${stop} section)
        string(REPLACE "](tutorial/" "](" section "${section}")
        string(REPLACE "](../" "](${repo}/" section "${section}")
        string(REPLACE "](${repo}/stdlib/" "](../stdlib/" section "${section}")
        string(REPLACE "](${repo}/examples/kv/README.md" "](../examples/kv/README.md" section "${section}")
        string(APPEND notes "${section}\n")
    endforeach()
    file(WRITE "${handbook}/implementation.md" "${notes}")

    file(READ "${PROJECT_SOURCE_DIR}/examples/kv/README.md" kv)
    string(REPLACE "](../../docs/" "](${repo}/docs/" kv "${kv}")
    string(REGEX REPLACE "\\]\\(([a-zA-Z0-9_-]+[.](py|csv))\\)" "](${repo}/examples/kv/\\1)" kv "${kv}")
    file(WRITE "${handbook}/kv.md" "${kv}")

    install(DIRECTORY "${course}/examples" DESTINATION share/syntrel/tutorial COMPONENT SDK
        FILES_MATCHING PATTERN "*.lsyn")
    install(FILES "${handbook}/README.md" "${handbook}/implementation.md"
        "${course}/first-project.md" "${course}/exercises.md"
        DESTINATION share/syntrel/tutorial COMPONENT SDK)
    install(FILES "${handbook}/kv.md" DESTINATION share/syntrel/examples/kv COMPONENT SDK RENAME README.md)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/ui/transcript.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/ui/dialog.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/ui/messages.jsonl"
        DESTINATION share/syntrel/examples/ui COMPONENT SDK)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/ui/tests/worker_test.lsyn"
        DESTINATION share/syntrel/examples/ui/tests COMPONENT SDK)
    install(FILES "${PROJECT_SOURCE_DIR}/examples/edge/models/lease.lsyn"
        DESTINATION share/syntrel/examples/edge/models COMPONENT SDK)
    # Keep runnable protocol examples and their local package dependencies together.
    set(protocol "${PROJECT_SOURCE_DIR}/examples/protocol")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${protocol}/standards/README.md")
    file(READ "${protocol}/standards/README.md" standards)
    string(REPLACE "](../../../compiler/" "](${repo}/compiler/" standards "${standards}")
    string(REPLACE "](../../edge/README.md" "](${repo}/examples/edge/README.md" standards "${standards}")
    file(WRITE "${handbook}/standards.md" "${standards}")
    install(DIRECTORY "${protocol}" DESTINATION share/syntrel/examples COMPONENT SDK
        FILES_MATCHING PATTERN "*.lsyn" PATTERN "*.json")
    install(FILES "${protocol}/README.md" DESTINATION share/syntrel/examples/protocol COMPONENT SDK)
    install(FILES "${handbook}/standards.md" DESTINATION share/syntrel/examples/protocol/standards
        COMPONENT SDK RENAME README.md)
    set(contract "${PROJECT_SOURCE_DIR}/examples/edge/http/contract")
    install(FILES "${contract}/README.md" "${contract}/test.py"
        DESTINATION share/syntrel/examples/edge/http/contract COMPONENT SDK)
    install(PROGRAMS "${contract}/regenerate.sh"
        DESTINATION share/syntrel/examples/edge/http/contract COMPONENT SDK)
    foreach(wire IN ITEMS http2 websocket contract reference)
        install(DIRECTORY "${PROJECT_SOURCE_DIR}/examples/edge/http/${wire}"
            DESTINATION share/syntrel/examples/edge/http COMPONENT SDK
            FILES_MATCHING PATTERN "*.lsyn" PATTERN "package.nlpkg")
    endforeach()
    install(FILES "${PROJECT_SOURCE_DIR}/examples/edge/src/package.nlpkg"
        DESTINATION share/syntrel/examples/edge/src COMPONENT SDK)
    foreach(project IN ITEMS kv edge)
        install(DIRECTORY "${PROJECT_SOURCE_DIR}/examples/${project}/src"
            DESTINATION "share/syntrel/examples/${project}" COMPONENT SDK FILES_MATCHING PATTERN "*.lsyn")
    endforeach()
    install(FILES "${PROJECT_SOURCE_DIR}/examples/working/file_sizes.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/row_totals.lsyn"
        "${PROJECT_SOURCE_DIR}/examples/working/closures.lsyn"
        "${PROJECT_SOURCE_DIR}/compiler/tests/fixtures/tcp_append.lsyn"
        "${PROJECT_SOURCE_DIR}/compiler/tests/fixtures/tcp_replace.lsyn"
        DESTINATION share/syntrel/examples COMPONENT SDK)
endfunction()

install_sdk_tutorial()
