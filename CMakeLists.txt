cmake_minimum_required(VERSION 3.24)

# Apple Clang's ASan runtime deadlocks at startup on macOS 26.
# Select Homebrew LLVM for sanitizer builds before project().
set(DUCKDB_X12_HOMEBREW_LLVM /opt/homebrew/opt/llvm)
if(APPLE AND DUCKDB_X12_USE_HOMEBREW_LLVM
   AND NOT CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX}
   AND EXISTS ${DUCKDB_X12_HOMEBREW_LLVM}/bin/clang++)
    set(CMAKE_CXX_COMPILER ${DUCKDB_X12_HOMEBREW_LLVM}/bin/clang++)
endif()

project(duckdb_x12 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# The stable C API version the extension asks for: the oldest that has the file system calls.
set(DUCKDB_X12_API_VERSION "v1.5.6")
set(DUCKDB_X12_LIBDUCKDB "${CMAKE_SOURCE_DIR}/third_party/libduckdb"
    CACHE PATH "libduckdb for the extension tests (scripts/download_duckdb.sh)")

find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_library(x12_warnings INTERFACE)
if(MSVC)
    target_compile_options(x12_warnings INTERFACE /W4 /WX /permissive- /utf-8)
else()
    target_compile_options(x12_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)
endif()

# The reader knows nothing of DuckDB.
add_library(x12_core STATIC src/x12/reader.cpp src/x12/text.cpp)
target_include_directories(x12_core PUBLIC src)
target_link_libraries(x12_core PRIVATE x12_warnings)

add_library(x12_extension MODULE
    src/duckdb/extension.cpp
    src/duckdb/functions.cpp)
target_include_directories(x12_extension PRIVATE src third_party/duckdb)
target_compile_definitions(x12_extension PRIVATE
    DUCKDB_EXTENSION_API_VERSION_MAJOR=1
    DUCKDB_EXTENSION_API_VERSION_MINOR=5
    DUCKDB_EXTENSION_API_VERSION_PATCH=6)
target_link_libraries(x12_extension PRIVATE x12_core x12_warnings)
set_target_properties(x12_extension PROPERTIES OUTPUT_NAME x12 PREFIX "")
if(NOT MSVC)
    # DUCKDB_EXTENSION_GLOBAL zero-initializes the API table with `= {0}`.
    set_source_files_properties(src/duckdb/extension.cpp PROPERTIES
        COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()

if(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(DUCKDB_X12_PLATFORM osx_arm64)
    else()
        set(DUCKDB_X12_PLATFORM osx_amd64)
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(DUCKDB_X12_PLATFORM linux_arm64)
    else()
        set(DUCKDB_X12_PLATFORM linux_amd64)
    endif()
elseif(WIN32)
    set(DUCKDB_X12_PLATFORM windows_amd64)
else()
    message(FATAL_ERROR "unsupported platform: ${CMAKE_SYSTEM_NAME}")
endif()
set(DUCKDB_X12_PLATFORM "${DUCKDB_X12_PLATFORM}" CACHE STRING "DuckDB platform name")

set(DUCKDB_X12_VERSION "" CACHE STRING "Extension version (default: git describe --tags --always)")
if(NOT DUCKDB_X12_VERSION)
    execute_process(
        COMMAND git describe --tags --always
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE DUCKDB_X12_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE DUCKDB_X12_GIT_RESULT)
    if(NOT DUCKDB_X12_GIT_RESULT EQUAL 0 OR NOT DUCKDB_X12_VERSION)
        set(DUCKDB_X12_VERSION "dev")
    endif()
endif()

set(DUCKDB_X12_EXTENSION "${CMAKE_BINARY_DIR}/x12.duckdb_extension")
add_custom_command(TARGET x12_extension POST_BUILD
    COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/scripts/append_metadata.py
        $<TARGET_FILE:x12_extension> ${DUCKDB_X12_EXTENSION}
        --platform ${DUCKDB_X12_PLATFORM}
        --api-version ${DUCKDB_X12_API_VERSION}
        --extension-version ${DUCKDB_X12_VERSION}
    COMMENT "Appending DuckDB extension metadata")

enable_testing()

add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE x12_core x12_warnings)
add_test(NAME core COMMAND core_tests ${CMAKE_SOURCE_DIR}/tests/fixtures)

find_library(LIBDUCKDB duckdb PATHS ${DUCKDB_X12_LIBDUCKDB} NO_DEFAULT_PATH)
if(LIBDUCKDB)
    add_executable(extension_tests tests/extension_tests.cpp)
    target_include_directories(extension_tests PRIVATE ${DUCKDB_X12_LIBDUCKDB})
    target_compile_definitions(extension_tests PRIVATE
        DUCKDB_X12_EXTENSION_VERSION="${DUCKDB_X12_VERSION}")
    target_link_libraries(extension_tests PRIVATE ${LIBDUCKDB} x12_warnings)
    set_target_properties(extension_tests PROPERTIES BUILD_RPATH ${DUCKDB_X12_LIBDUCKDB})
    add_dependencies(extension_tests x12_extension)
    add_test(NAME extension
        COMMAND extension_tests ${DUCKDB_X12_EXTENSION} ${CMAKE_SOURCE_DIR}/tests/fixtures)
    # libduckdb is not instrumented and keeps some allocations until exit.
    set_tests_properties(extension PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
    if(WIN32)
        # Windows finds duckdb.dll on PATH rather than through an rpath.
        set_tests_properties(extension PROPERTIES
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${DUCKDB_X12_LIBDUCKDB}")
    endif()

    add_executable(x12_bench bench/x12_bench.cpp)
    target_include_directories(x12_bench PRIVATE ${DUCKDB_X12_LIBDUCKDB})
    target_link_libraries(x12_bench PRIVATE ${LIBDUCKDB} x12_warnings)
    set_target_properties(x12_bench PROPERTIES BUILD_RPATH ${DUCKDB_X12_LIBDUCKDB})
    add_dependencies(x12_bench x12_extension)
else()
    message(STATUS "libduckdb not found in ${DUCKDB_X12_LIBDUCKDB}: skipping extension tests and bench "
                   "(run scripts/download_duckdb.sh 2.0.1)")
endif()
