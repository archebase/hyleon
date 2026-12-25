# Targets are the single entry point for build, check, test, package and publish.
# CI calls cmake --build ... --target <name> or ctest; it does not call the underlying tools.

add_custom_target(hyleon_build_server DEPENDS hyleon_server)
add_custom_target(hyleon_build_tests DEPENDS hyleon_tests)
if(TARGET hyleon)
  add_custom_target(hyleon_build_python_sdk DEPENDS hyleon)
endif()

get_property(hyleon_check_targets GLOBAL PROPERTY HYLEON_CHECK_TARGETS)
list(REMOVE_DUPLICATES hyleon_check_targets)
if(hyleon_check_targets)
  add_custom_target(hyleon_check DEPENDS ${hyleon_check_targets})
endif()

function(hyleon_test_target name label)
  add_custom_target(
    ${name}
    COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure --test-dir "${CMAKE_BINARY_DIR}" -L ${label}
    DEPENDS hyleon_server hyleon_tests
    COMMENT "Running the ${label} tests"
    USES_TERMINAL)
endfunction()

hyleon_test_target(hyleon_test_unit unit)
hyleon_test_target(hyleon_test_integration integration)
hyleon_test_target(hyleon_test_deploy deploy)

add_custom_target(
  hyleon_check_tidy_diff
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" tidy --configure-build
  COMMENT "Running clang-tidy over the changed translation units"
  USES_TERMINAL)

add_custom_target(
  hyleon_test_asan
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" sanitize asan
  COMMENT "Building and running the ASan gate"
  USES_TERMINAL)

add_custom_target(
  hyleon_test_ubsan
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" sanitize ubsan
  COMMENT "Building and running the UBSan gate"
  USES_TERMINAL)

add_custom_target(
  hyleon_check_include_cleaner
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" include-cleaner --configure-build
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Checking include hygiene with the clang-tidy include cleaner"
  USES_TERMINAL)

add_custom_target(
  hyleon_test_leaks
  COMMAND "${CMAKE_SOURCE_DIR}/scripts/check.sh" leaks
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  COMMENT "Running the test suites with LeakSanitizer enabled"
  USES_TERMINAL)

