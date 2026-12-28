file(GLOB_RECURSE HYLEON_FORMAT_FILES CONFIGURE_DEPENDS ${HYLEON_CXX_HEADER_PATTERNS}
     ${HYLEON_CXX_SOURCE_PATTERNS})
file(GLOB_RECURSE HYLEON_TIDY_FILES CONFIGURE_DEPENDS ${HYLEON_CXX_SOURCE_PATTERNS})
list(SORT HYLEON_FORMAT_FILES)
list(SORT HYLEON_TIDY_FILES)

find_program(CLANG_FORMAT_BIN NAMES clang-format clang-format-20 clang-format-19 clang-format-18)
find_program(CLANG_TIDY_BIN NAMES clang-tidy clang-tidy-20 clang-tidy-19 clang-tidy-18)
find_program(RUN_CLANG_TIDY_BIN
             NAMES run-clang-tidy run-clang-tidy-20 run-clang-tidy-19 run-clang-tidy-18)

if(NOT DEFINED HYLEON_TIDY_JOBS)
  cmake_host_system_information(RESULT hyleon_tidy_cpus QUERY NUMBER_OF_LOGICAL_CORES)
  set(HYLEON_TIDY_JOBS "${hyleon_tidy_cpus}" CACHE STRING "run-clang-tidy parallel jobs")
endif()
set(hyleon_dev_tools_available TRUE)
if(NOT CLANG_FORMAT_BIN OR NOT CLANG_TIDY_BIN OR NOT RUN_CLANG_TIDY_BIN)
  message(STATUS "Clang format and tidy tools are not installed; the format and tidy targets are not created")
  set(hyleon_dev_tools_available FALSE)
endif()

set(HYLEON_TIDY_JOBS 8 CACHE STRING "The -j value of run-clang-tidy")
if(DEFINED ENV{HYLEON_TIDY_JOBS} AND NOT "$ENV{HYLEON_TIDY_JOBS}" STREQUAL "")
  set(HYLEON_TIDY_JOBS "$ENV{HYLEON_TIDY_JOBS}" CACHE STRING "The -j value of run-clang-tidy" FORCE)
endif()
if(NOT HYLEON_TIDY_JOBS MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "HYLEON_TIDY_JOBS is `${HYLEON_TIDY_JOBS}`, which is not a positive integer")
endif()

if(hyleon_dev_tools_available)

add_custom_target(
  hyleon_check_format
  COMMAND "${CLANG_FORMAT_BIN}" --dry-run --Werror
          "--style=file:${CMAKE_SOURCE_DIR}/scripts/lint/clang-format" ${HYLEON_FORMAT_FILES}
  COMMENT "Checking Hyleon source formatting"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_format)

add_custom_target(
  hyleon_fix_format
  COMMAND "${CLANG_FORMAT_BIN}" -i
          "--style=file:${CMAKE_SOURCE_DIR}/scripts/lint/clang-format" ${HYLEON_FORMAT_FILES}
  COMMENT "Formatting Hyleon sources"
  VERBATIM)
hyleon_record_targets(HYLEON_FIX_TARGETS hyleon_fix_format)

add_custom_target(
  hyleon_check_tidy
  COMMAND "${RUN_CLANG_TIDY_BIN}" -p "${CMAKE_BINARY_DIR}" -j "${HYLEON_TIDY_JOBS}" -quiet
          -clang-tidy-binary "${CLANG_TIDY_BIN}"
          "-config-file=${CMAKE_SOURCE_DIR}/scripts/lint/clang-tidy" -warnings-as-errors=*
          ${HYLEON_TIDY_FILES}
  COMMENT "Running clang-tidy on Hyleon sources"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_tidy)

add_custom_target(
  hyleon_fix_tidy
  COMMAND "${RUN_CLANG_TIDY_BIN}" -p "${CMAKE_BINARY_DIR}" -j "${HYLEON_TIDY_JOBS}" -quiet
          -clang-tidy-binary "${CLANG_TIDY_BIN}"
          "-config-file=${CMAKE_SOURCE_DIR}/scripts/lint/clang-tidy" -warnings-as-errors=*
          -fix -format ${HYLEON_TIDY_FILES}
  COMMENT "Applying clang-tidy fixes to Hyleon sources"
  VERBATIM)
hyleon_record_targets(HYLEON_FIX_TARGETS hyleon_fix_tidy)

endif()

find_program(HYLEON_RUFF_BIN NAMES ruff)
find_program(HYLEON_UVX_BIN NAMES uvx)
find_program(HYLEON_GIT_BIN NAMES git)
set(hyleon_py_files "")
if(HYLEON_GIT_BIN)
  execute_process(
    COMMAND "${HYLEON_GIT_BIN}" ls-files "*.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE hyleon_py_files
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  string(REPLACE "\n" ";" hyleon_py_files "${hyleon_py_files}")
endif()
set(hyleon_shared_py_files "")
set(hyleon_driver_py_files "")
foreach(hyleon_py_file IN LISTS hyleon_py_files)
  if(hyleon_py_file MATCHES "^integration_test/driver/")
    list(APPEND hyleon_driver_py_files "${hyleon_py_file}")
  else()
    list(APPEND hyleon_shared_py_files "${hyleon_py_file}")
  endif()
endforeach()
if(NOT hyleon_py_files)
  message(STATUS "no Python file is tracked; the hyleon_check_python_sdk target is not created")
elseif(HYLEON_RUFF_BIN OR HYLEON_UVX_BIN)
  if(HYLEON_RUFF_BIN)
    set(hyleon_ruff_prefix "${HYLEON_RUFF_BIN}")
    set(hyleon_ruff_comment "Checking the Python SDK with ruff")
  else()
    set(hyleon_ruff_prefix "${HYLEON_UVX_BIN}" --from "ruff==0.17.6" ruff)
    set(hyleon_ruff_comment "Checking the Python SDK with ruff through uvx")
  endif()
  set(hyleon_ruff_config "${CMAKE_SOURCE_DIR}/scripts/lint/ruff.toml")
  set(hyleon_ruff_commands
      COMMAND ${hyleon_ruff_prefix} check --config "${hyleon_ruff_config}" ${hyleon_shared_py_files}
      COMMAND ${hyleon_ruff_prefix} format --check --config "${hyleon_ruff_config}" ${hyleon_shared_py_files})
  if(hyleon_driver_py_files)
    list(APPEND hyleon_ruff_commands
        COMMAND ${hyleon_ruff_prefix} check ${hyleon_driver_py_files}
        COMMAND ${hyleon_ruff_prefix} format --check ${hyleon_driver_py_files})
  endif()
  add_custom_target(
    hyleon_check_python_sdk
    ${hyleon_ruff_commands}
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "${hyleon_ruff_comment}"
    VERBATIM)
  hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_python_sdk)
else()
  message(STATUS "ruff is not installed; the hyleon_check_python_sdk target is not created")
endif()

file(GLOB_RECURSE HYLEON_SCRIPT_TEST_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/scripts/tests/test_*.py")
list(SORT HYLEON_SCRIPT_TEST_FILES)

add_custom_target(
  hyleon_check_scripts
  COMMAND python3 -m unittest discover -s scripts/tests -t scripts/tests -v
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Running the regression tests of the scripts/ gates"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_scripts)

add_custom_target(
  hyleon_check_rust_ffi
  COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/check_rust_ffi_contract.py"
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Checking the Rust FFI exports against the header"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_rust_ffi)

add_custom_target(
  hyleon_check_nolint
  COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/check_suppressions.py" nolint
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Checking the registered NOLINT suppressions"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_nolint)

add_custom_target(
  hyleon_check_tidy_options
  COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/check_tidy.py" options
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Checking the scripts/lint/clang-tidy CheckOptions values"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_tidy_options)

add_custom_target(
  hyleon_check_cppcheck
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" cppcheck
  COMMENT "Running incremental cppcheck"
  VERBATIM)
hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_check_cppcheck)

find_program(HYLEON_PG_REGRESS_BIN NAMES pg_regress
             PATHS /usr/lib/postgresql/16/lib/pgxs/src/test/regress)
set(hyleon_pg_regress_env "")
if(HYLEON_PG_REGRESS_BIN)
  set(hyleon_pg_regress_env "HYLEON_PG_REGRESS=${HYLEON_PG_REGRESS_BIN}")
endif()
hyleon_add_test(
  pg_regress
  LABELS integration
  COMMAND
    ${CMAKE_COMMAND} -E env ${hyleon_pg_regress_env}
    "${CMAKE_SOURCE_DIR}/scripts/run_integration.sh" pg_regress "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 600
  COMMENT "Running the PostgreSQL regression corpus")

hyleon_add_test(
  pgwire
  LABELS integration
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_integration.sh" pgwire "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 600
  COMMENT "Running the pgwire driver suite")

hyleon_add_test(
  udf_library
  LABELS integration
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_integration.sh" udf_library "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 600
  COMMENT "Running the shared library function journey")

hyleon_add_test(
  sql_surface
  LABELS integration
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_integration.sh" sql_surface "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 600
  COMMENT "Running the SQL surface checks")

hyleon_add_test(
  server_cli
  LABELS integration
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_integration.sh" server_cli "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 300)

hyleon_add_test(
  plan
  LABELS "integration;plan"
  COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/plan_baseline.py" --server "$<TARGET_FILE:hyleon_server>"
  DEPENDS hyleon_server
  TIMEOUT 900
  COMMENT "Comparing physical plans against the baseline")

hyleon_add_test(
  gate_ctest_hyleon
  LABELS unit
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/test_ctest_hyleon.sh"
  TIMEOUT 300
  COMMENT "Checking that every test gate refuses an empty selection")
