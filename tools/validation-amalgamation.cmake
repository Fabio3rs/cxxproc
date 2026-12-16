# Generates temporary translation units for native backend/sanitizer validation
# when the available compiler cannot combine modules and instrumentation.
# This is NOT a supported header-only distribution or a replacement module build.
# Usage:
# cmake -DBACKEND=posix -DOUTPUT_DIR=build-validation -P tools/validation-amalgamation.cmake
cmake_minimum_required(VERSION 3.28)
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT DEFINED OUTPUT_DIR)
    set(OUTPUT_DIR "${root}/build-validation")
endif()
get_filename_component(OUTPUT_DIR "${OUTPUT_DIR}" ABSOLUTE)
if(NOT BACKEND STREQUAL "posix" AND NOT BACKEND STREQUAL "windows")
    message(FATAL_ERROR "Set BACKEND to posix or windows")
endif()
file(MAKE_DIRECTORY "${OUTPUT_DIR}")

function(read_without_module relative result)
    file(READ "${root}/${relative}" contents)
    string(REPLACE "\r\n" "\n" contents "${contents}")
    string(REGEX REPLACE "(^|\n)(export )?module[^\n;]*;" "\n" contents "${contents}")
    string(REGEX REPLACE "(^|\n)(export )?import cxxproc[^\n;]*;" "\n" contents "${contents}")
    string(REPLACE "export namespace cxxproc" "namespace cxxproc" contents "${contents}")
    set(${result} "${contents}\n" PARENT_SCOPE)
endfunction()

read_without_module("src/cxxproc.cppm" api)
read_without_module("src/cxxproc_${BACKEND}.cpp" native)
read_without_module("src/cxxproc_common.cpp" common)
read_without_module("src/cxxproc.iostream.cppm" adapter)
read_without_module("src/cxxproc_iostream.cpp" adapter_impl)
file(WRITE "${OUTPUT_DIR}/native.cpp" "${api}${native}${common}")

read_without_module("tests/process_tests.cpp" test)
file(WRITE "${OUTPUT_DIR}/process-tests.cpp" "${api}${native}${common}${test}")
read_without_module("tests/iostream_tests.cpp" test)
file(WRITE "${OUTPUT_DIR}/iostream-tests.cpp" "${api}${native}${common}${adapter}${adapter_impl}${test}")
if(BACKEND STREQUAL "posix")
    read_without_module("tests/posix_edge_tests.cpp" test)
    file(WRITE "${OUTPUT_DIR}/posix-edge-tests.cpp" "${api}${native}${common}${test}")
endif()
message(STATUS "Generated validation-only translation units in ${OUTPUT_DIR}")
