enable_testing()

include("${HYLEON_CMAKE_DIR}/hyleon_sanitizer_env.cmake")

set(HYLEON_TEST_ENV_COMMAND "${CMAKE_COMMAND}" -E env)

set_property(GLOBAL PROPERTY HYLEON_TEST_TARGETS "")
set_property(GLOBAL PROPERTY HYLEON_CHECK_TARGETS "")
set_property(GLOBAL PROPERTY HYLEON_FIX_TARGETS "")

function(hyleon_record_targets property)
  set_property(GLOBAL APPEND PROPERTY ${property} ${ARGN})
endfunction()

function(hyleon_add_test name)
  cmake_parse_arguments(ARG "BENCH;CATCH" "TIMEOUT;JUNIT" "COMMAND;DEPENDS;LABELS" ${ARGN})
  if(NOT DEFINED ARG_TIMEOUT)
    set(ARG_TIMEOUT 600)
  endif()
  if(NOT DEFINED ARG_JUNIT)
    set(ARG_JUNIT ON)
  endif()
  set(junit_path "${CMAKE_BINARY_DIR}/test-results/${name}.xml")
  set(junit_args "")
  if(ARG_JUNIT AND ARG_CATCH)
    set(junit_args -r junit -o "${junit_path}")
    message(VERBOSE "Suite ${name} reports JUnit to ${junit_path}")
  endif()
  set(test_timeout "${ARG_TIMEOUT}")
  hyleon_sanitizer_profile(sanitizer_profile)
  if(NOT sanitizer_profile STREQUAL "none")
    math(EXPR test_timeout "${ARG_TIMEOUT} * 6")
  endif()
  set(sanitizer_env "")
  if(NOT sanitizer_profile STREQUAL "none")
    hyleon_sanitizer_env(sanitizer_env "${sanitizer_profile}")
  endif()
  add_test(NAME ${name} COMMAND ${HYLEON_TEST_ENV_COMMAND} ${sanitizer_env} ${ARG_COMMAND})
  set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                                                   TIMEOUT "${test_timeout}")
  if(sanitizer_env)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${sanitizer_env}")
  endif()
  if(ARG_LABELS)
    set_tests_properties(${name} PROPERTIES LABELS "${ARG_LABELS}")
  endif()
  if(ARG_BENCH)
    return()
  endif()
  add_custom_target(
    hyleon_test_${name}
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/test-results"
    COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure -R "^${name}\$"
    DEPENDS ${ARG_DEPENDS}
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    VERBATIM)
  hyleon_record_targets(HYLEON_TEST_TARGETS hyleon_test_${name})
endfunction()

function(hyleon_add_cxx_split_test name suite tag labels)
  hyleon_add_test(
    ${name}
    COMMAND $<TARGET_FILE:hyleon_tests> "[${suite}][${tag}]"
    CATCH
    DEPENDS hyleon_tests
    TIMEOUT 300
    LABELS ${labels})
endfunction()

set(HYLEON_CATCH_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/catch")
if(NOT EXISTS "${HYLEON_CATCH_INCLUDE_DIR}/catch.hpp")
  message(FATAL_ERROR "Catch2 is missing at ${HYLEON_CATCH_INCLUDE_DIR}; the DuckDB submodule "
                      "carries it and the tests link against it")
endif()
add_library(hyleon_test_main STATIC "${CMAKE_SOURCE_DIR}/tests/support/catch_main.cpp")
target_include_directories(hyleon_test_main SYSTEM PUBLIC "${HYLEON_CATCH_INCLUDE_DIR}")
hyleon_require_clean_compile(hyleon_test_main)

set_property(GLOBAL PROPERTY HYLEON_CXX_TEST_SOURCES "")
set_property(GLOBAL PROPERTY HYLEON_CXX_TEST_LIBRARIES "")
set_property(GLOBAL PROPERTY HYLEON_CXX_TEST_INCLUDE_DIRS "")
set_property(GLOBAL PROPERTY HYLEON_CXX_TEST_SUITES "")
function(hyleon_add_cxx_test_group name)
  cmake_parse_arguments(ARG "" "DIRECTORY" "SOURCES;LIBRARIES;INCLUDE_DIRECTORIES;LABELS;INTEGRATION_SUITES" ${ARGN})
  if(NOT ARG_LABELS)
    set(ARG_LABELS unit)
  endif()
  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "hyleon_add_cxx_test_group(${name}) got unknown arguments: "
                        "${ARG_UNPARSED_ARGUMENTS}")
  endif()
  set(sources "")
  if(DEFINED ARG_DIRECTORY)
    if(IS_ABSOLUTE "${ARG_DIRECTORY}")
      set(hyleon_test_scan_dir "${ARG_DIRECTORY}")
    else()
      set(hyleon_test_scan_dir "${CMAKE_CURRENT_SOURCE_DIR}/${ARG_DIRECTORY}")
    endif()
    file(GLOB_RECURSE candidates CONFIGURE_DEPENDS "${hyleon_test_scan_dir}/*.cpp")
    foreach(candidate IN LISTS candidates)
      hyleon_is_cxx_test_file(is_test_file "${candidate}")
      if(is_test_file)
        list(APPEND sources "${candidate}")
      endif()
    endforeach()
  endif()
  foreach(source IN LISTS ARG_SOURCES)
    if(IS_ABSOLUTE "${source}")
      list(APPEND sources "${source}")
    else()
      list(APPEND sources "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES sources)
  set(suite_less_sources "")
  if(NOT sources)
    message(FATAL_ERROR "hyleon_add_cxx_test_group(${name}) found no test source under "
                        "${hyleon_test_scan_dir}")
  endif()
  foreach(source IN LISTS sources)
    set(suite "")
    file(READ "${source}" source_text)
    string(REGEX REPLACE "[\r\n]+" " " source_text "${source_text}")
    string(REGEX MATCHALL
           "TEST_CASE[ \\t]*\\([ \\t]*(\"[^\"]*\"|[A-Za-z_][A-Za-z0-9_]*)[ \\t]*,[ \\t]*\"\\[([A-Za-z0-9_!.-]+)\\]"
           case_matches "${source_text}")
    string(REGEX MATCHALL "TEST_CASE[ \\t]*\\(" case_openings "${source_text}")
    list(LENGTH case_openings case_count)
    list(LENGTH case_matches tagged_count)
    if(NOT case_count EQUAL tagged_count)
      message(FATAL_ERROR "${source} has ${case_count} TEST_CASE() and only ${tagged_count} of them "
                          "open with a [suite] tag; every case has to name the suite it belongs to")
    endif()
    foreach(case_match IN LISTS case_matches)
      string(REGEX REPLACE ".*\"\\[([A-Za-z0-9_!.-]+)\\]" "\\1" case_suite "${case_match}")
      if(suite STREQUAL "")
        set(suite "${case_suite}")
      elseif(NOT suite STREQUAL case_suite)
        message(FATAL_ERROR "${source} opens one case with [${suite}] and another with [${case_suite}]; "
                            "every TEST_CASE in a test source has to name the one suite it belongs to")
      endif()
    endforeach()
    if(suite STREQUAL "")
      list(APPEND suite_less_sources "${source}")
      continue()
    endif()
    get_property(known_suites GLOBAL PROPERTY HYLEON_CXX_TEST_SUITES)
    list(FIND known_suites "${suite}" suite_index)
    if(suite_index EQUAL -1)
      set_property(GLOBAL APPEND PROPERTY HYLEON_CXX_TEST_SUITES "${suite}")
      get_property(split_suites GLOBAL PROPERTY HYLEON_CXX_SPLIT_SUITES)
      list(FIND split_suites "${suite}" split_index)
      if(split_index EQUAL -1)
        set(suite_labels "${ARG_LABELS}")
        if(suite IN_LIST ARG_INTEGRATION_SUITES)
          set(suite_labels integration)
        endif()
        hyleon_add_test(
          ${suite}
          COMMAND $<TARGET_FILE:hyleon_tests> "[${suite}]"
          CATCH
          DEPENDS hyleon_tests
          COMMENT "Running the ${suite} suite"
          TIMEOUT 300
          LABELS ${suite_labels})
      endif()
    endif()
  endforeach()
  if(suite_less_sources)
    list(JOIN suite_less_sources " " joined_suite_less)
    message(STATUS "hyleon_add_cxx_test_group(${name}): these test sources name no [suite] and register "
                   "no CTest case: ${joined_suite_less}")
  endif()
  set(includes "")
  foreach(dir IN LISTS ARG_INCLUDE_DIRECTORIES)
    if(IS_ABSOLUTE "${dir}")
      list(APPEND includes "${dir}")
    else()
      list(APPEND includes "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
    endif()
  endforeach()
  set_property(GLOBAL APPEND PROPERTY HYLEON_CXX_TEST_SOURCES ${sources})
  set_property(GLOBAL APPEND PROPERTY HYLEON_CXX_TEST_INCLUDE_DIRS ${includes})
  add_library(hyleon_test_group_${name}_libs INTERFACE)
  target_link_libraries(hyleon_test_group_${name}_libs INTERFACE ${ARG_LIBRARIES})
  set_property(GLOBAL APPEND PROPERTY HYLEON_CXX_TEST_LIBRARIES hyleon_test_group_${name}_libs)
endfunction()

function(hyleon_add_cxx_tests_target)
  get_property(sources GLOBAL PROPERTY HYLEON_CXX_TEST_SOURCES)
  if(NOT sources)
    return()
  endif()
  get_property(libraries GLOBAL PROPERTY HYLEON_CXX_TEST_LIBRARIES)
  get_property(includes GLOBAL PROPERTY HYLEON_CXX_TEST_INCLUDE_DIRS)
  list(REMOVE_DUPLICATES libraries)
  list(REMOVE_DUPLICATES includes)
  add_executable(hyleon_tests ${sources})
  target_include_directories(hyleon_tests PRIVATE "${HYLEON_SOURCE_INCLUDE_DIR}" "${CMAKE_SOURCE_DIR}/src" ${HYLEON_TEST_PUBLIC_INCLUDE_DIRS} ${includes})
  target_compile_definitions(hyleon_tests PRIVATE HYLEON_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
  target_precompile_headers(
    hyleon_tests PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:${HYLEON_DUCKDB_INCLUDE_DIR}/duckdb.hpp>"
    "$<$<COMPILE_LANGUAGE:CXX>:${HYLEON_CATCH_INCLUDE_DIR}/catch.hpp>")
  target_link_libraries(hyleon_tests PRIVATE ${libraries} hyleon_test_main)
  hyleon_link_engine(hyleon_tests)
  hyleon_instrument(hyleon_tests)
  if(HYLEON_ENABLE_COVERAGE)
    target_compile_definitions(hyleon_tests PRIVATE HYLEON_COVERAGE_ENABLED=1)
  endif()
  hyleon_require_clean_compile(hyleon_tests)
  hyleon_register_suite_baseline()
endfunction()

function(hyleon_register_suite_baseline)
  get_property(suites GLOBAL PROPERTY HYLEON_CXX_TEST_SUITES)
  list(LENGTH suites registered_suites)
  set(baseline_file "${CMAKE_SOURCE_DIR}/cmake/hyleon_cxx_suite_baseline.txt")
  hyleon_add_test(
    cxx_suite_baseline
    COMMAND "${CMAKE_COMMAND}" -DHYLEON_REGISTERED_SUITES=${registered_suites}
            -DHYLEON_BASELINE_FILE=${baseline_file}
            -P "${CMAKE_SOURCE_DIR}/cmake/check_cxx_suite_baseline.cmake"
    DEPENDS hyleon_tests
    TIMEOUT 120
    LABELS unit)
endfunction()
