cmake_minimum_required(VERSION 3.20)
project(SyntrelPortable LANGUAGES CXX)

# Keep the host compiler and LLVM out of the target build.
add_library(syntrel_values STATIC ../runtime/bigint.cpp ../runtime/blob.cpp
    ../runtime/list.cpp ../runtime/list_wire.cpp)
add_library(Syntrel::Values ALIAS syntrel_values)
target_compile_features(syntrel_values PRIVATE cxx_std_20)
target_include_directories(syntrel_values PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../include")
set_target_properties(syntrel_values PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)

add_library(syntrel_float STATIC EXCLUDE_FROM_ALL ../runtime/float.cpp
    ../runtime/float_power.cpp ../runtime/float_text.cpp)
add_library(Syntrel::Float ALIAS syntrel_float)
target_compile_features(syntrel_float PRIVATE cxx_std_20)
target_include_directories(syntrel_float PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../include")
set_target_properties(syntrel_float PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)

if(SYNTREL_FRAME_OBJECT OR SYNTREL_FLOAT_OBJECT)
    enable_language(C)
endif()
function(syntrel_probe name object runtime)
    get_filename_component(path "${object}" ABSOLUTE)
    set_source_files_properties("${path}" PROPERTIES EXTERNAL_OBJECT TRUE)
    add_executable(${name} ${name}.c "${path}")
    target_link_libraries(${name} PRIVATE ${runtime})
endfunction()
if(SYNTREL_FRAME_OBJECT)
    syntrel_probe(check_frame "${SYNTREL_FRAME_OBJECT}" Syntrel::Values)
endif()
if(SYNTREL_FLOAT_OBJECT)
    syntrel_probe(check_float "${SYNTREL_FLOAT_OBJECT}" Syntrel::Float)
endif()
