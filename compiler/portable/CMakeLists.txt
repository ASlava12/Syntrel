cmake_minimum_required(VERSION 3.20)
project(SyntrelPortable LANGUAGES CXX)

# Keep the host compiler and LLVM out of the target build.
add_library(syntrel_values STATIC ../runtime/bigint.cpp ../runtime/blob.cpp
    ../runtime/list.cpp ../runtime/list_wire.cpp)
add_library(Syntrel::Values ALIAS syntrel_values)
target_compile_features(syntrel_values PRIVATE cxx_std_20)
target_include_directories(syntrel_values PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../include")
set_target_properties(syntrel_values PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)

if(SYNTREL_FRAME_OBJECT)
    enable_language(C)
    get_filename_component(frame "${SYNTREL_FRAME_OBJECT}" ABSOLUTE)
    set_source_files_properties("${frame}" PROPERTIES EXTERNAL_OBJECT TRUE)
    add_executable(check_frame check_frame.c "${frame}")
    target_link_libraries(check_frame PRIVATE Syntrel::Values)
endif()
