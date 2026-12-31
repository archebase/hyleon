file(READ "${CMAKE_SOURCE_DIR}/vcpkg.json" HYLEON_VCPKG_MANIFEST)
string(JSON HYLEON_VERSION
       ERROR_VARIABLE HYLEON_VERSION_ERROR
       GET "${HYLEON_VCPKG_MANIFEST}" version-string)
if(HYLEON_VERSION_ERROR)
  message(FATAL_ERROR "Cannot read version-string from vcpkg.json: ${HYLEON_VERSION_ERROR}")
endif()

set(CMAKE_CXX_STANDARD 20 CACHE STRING "C++ standard for Hyleon and vendored DuckDB")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Git QUIET)
set(hyleon_git_commit "")
if(Git_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short=10 HEAD
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE hyleon_git_commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
endif()
if(NOT DEFINED OVERRIDE_GIT_DESCRIBE)
  if(hyleon_git_commit)
    set(OVERRIDE_GIT_DESCRIBE
        "v${HYLEON_VERSION}-${hyleon_git_commit}"
        CACHE STRING "DuckDB git describe override")
  else()
    set(OVERRIDE_GIT_DESCRIBE
        "v${HYLEON_VERSION}"
        CACHE STRING "DuckDB git describe override")
  endif()
endif()
set(HYLEON_VERSION_STRING "${OVERRIDE_GIT_DESCRIBE}")

file(READ "${CMAKE_SOURCE_DIR}/vendor/duckdb/scripts/ci/release_version.txt" HYLEON_DUCKDB_RELEASE)
string(STRIP "${HYLEON_DUCKDB_RELEASE}" HYLEON_DUCKDB_RELEASE)
set(HYLEON_DUCKDB_VERSION "v${HYLEON_DUCKDB_RELEASE}.0")

set(HYLEON_SOURCE_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/src")
set(HYLEON_DUCKDB_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/vendor/duckdb/src/include")

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  # A fully static DuckDB/Lance server exceeds the compact-unwind and repeated-library limits that
  # Apple ld warns about. Both warnings are expected for this link shape and do not affect output.
  add_link_options("-Wl,-no_warn_duplicate_libraries" "-Wl,-no_warn_eh_frame_too_large")
endif()

set(HYLEON_LINKER "" CACHE STRING "Linker driver to use (lld, gold, bfd); empty picks gold if it exists")
if(HYLEON_LINKER)
  add_link_options("-fuse-ld=${HYLEON_LINKER}")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
       AND NOT CMAKE_EXE_LINKER_FLAGS MATCHES "-fuse-ld"
       AND NOT CMAKE_SHARED_LINKER_FLAGS MATCHES "-fuse-ld"
       AND NOT CMAKE_MODULE_LINKER_FLAGS MATCHES "-fuse-ld")
  find_program(HYLEON_GOLD_LD NAMES ld.gold)
  if(HYLEON_GOLD_LD)
    add_link_options(-fuse-ld=gold)
    message(STATUS "Linker: ld.gold (${HYLEON_GOLD_LD})")
  endif()
endif()

set(HYLEON_WARNING_GATE_COMMON -Wall -Wextra -Werror)
set(HYLEON_WARNING_GATE_SUPPRESSIONS -Wno-array-bounds)

set(HYLEON_WARNING_GATE_GNU
    -Wno-maybe-uninitialized
    -Wunused-const-variable=1
    -Wstringop-overflow
    -Wstringop-overread
    -Wstringop-truncation
    -Wformat-overflow
    -Wformat-truncation
    -Wclass-memaccess
    -Wredundant-move
    -Wpessimizing-move
    -Wmismatched-new-delete
    -Wduplicated-cond
    -Wduplicated-branches
    -Wlogical-op
    -Wcast-function-type
    -Wshift-overflow=2)

set(HYLEON_WARNING_GATE_CLANG
    -Wunused-const-variable
    -Wunused-private-field
    -Wunused-lambda-capture
    -Wimplicit-int-conversion
    -Wimplicit-float-conversion
    -Wshorten-64-to-32
    -Wshadow-field-in-constructor
    -Wcomma
    -Wconditional-uninitialized
    -Wdocumentation
    -Wnull-dereference
    -Wobjc-missing-super-calls
    -Wtautological-constant-in-range-compare)

function(hyleon_warning_gate_options out)
  set(options ${HYLEON_WARNING_GATE_COMMON} ${HYLEON_WARNING_GATE_SUPPRESSIONS})
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(gnu_warnings ${HYLEON_WARNING_GATE_GNU})
    # GCC 12 crashes in its duplicated-condition warning pass on some DuckDB
    # template instantiations (warn_duplicated_cond_add_or_warn). The release
    # image still uses GCC 12; keep the gate on newer compilers only.
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
      list(REMOVE_ITEM gnu_warnings -Wduplicated-cond -Wduplicated-branches)
    endif()
    list(APPEND options ${gnu_warnings})
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    list(APPEND options ${HYLEON_WARNING_GATE_CLANG})
  endif()
  set(${out} ${options} PARENT_SCOPE)
endfunction()

function(hyleon_require_clean_compile target)
  if(NOT TARGET ${target})
    return()
  endif()
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$")
    return()
  endif()
  hyleon_include_vendored_headers_as_system(${target})
  hyleon_warning_gate_options(gate_options)
  target_compile_options(${target} PRIVATE
                         "$<$<COMPILE_LANGUAGE:CXX>:${gate_options}>")
endfunction()

function(hyleon_include_vendored_headers_as_system target)
  if(NOT TARGET ${target})
    return()
  endif()
  get_target_property(include_dirs ${target} INCLUDE_DIRECTORIES)
  if(NOT include_dirs)
    return()
  endif()
  set(vendored_dirs "")
  foreach(include_dir IN LISTS include_dirs)
    if(include_dir MATCHES "\\$<")
      continue()
    endif()
    string(FIND "${include_dir}" "${CMAKE_SOURCE_DIR}/vendor/" vendor_prefix)
    string(FIND "${include_dir}" "${VCPKG_INSTALLED_DIR}/" vcpkg_prefix)
    if(vendor_prefix EQUAL 0 OR vcpkg_prefix EQUAL 0)
      list(APPEND vendored_dirs "${include_dir}")
    endif()
  endforeach()
  if(vendored_dirs)
    target_include_directories(${target} SYSTEM PRIVATE ${vendored_dirs})
  endif()
endfunction()
