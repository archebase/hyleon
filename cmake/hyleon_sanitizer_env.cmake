cmake_policy(PUSH)
cmake_policy(VERSION 3.28)

set(HYLEON_SANITIZER_PROFILES address ubsan)

set(HYLEON_SANITIZER_ENV_address
    "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1:print_stacktrace=1"
    "LSAN_OPTIONS=report_objects=1:max_leaks=10"
    "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
set(HYLEON_SANITIZER_ENV_ubsan "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

function(hyleon_sanitizer_profile out)
  set(profile none)
  if(CMAKE_C_FLAGS MATCHES "-fsanitize=address" OR CMAKE_CXX_FLAGS MATCHES "-fsanitize=address"
     OR CMAKE_C_FLAGS_DEBUG MATCHES "-fsanitize=address"
     OR CMAKE_CXX_FLAGS_DEBUG MATCHES "-fsanitize=address")
    set(profile address)
  elseif(CMAKE_C_FLAGS MATCHES "-fsanitize=undefined" OR CMAKE_CXX_FLAGS MATCHES "-fsanitize=undefined"
         OR CMAKE_C_FLAGS_DEBUG MATCHES "-fsanitize=undefined"
         OR CMAKE_CXX_FLAGS_DEBUG MATCHES "-fsanitize=undefined")
    set(profile ubsan)
  endif()
  set(${out}
      "${profile}"
      PARENT_SCOPE)
endfunction()

function(hyleon_sanitizer_env out profile)
  if(NOT profile IN_LIST HYLEON_SANITIZER_PROFILES)
    message(FATAL_ERROR "unknown sanitizer profile '${profile}'; known profiles: "
                        "${HYLEON_SANITIZER_PROFILES}")
  endif()
  set(${out}
      ${HYLEON_SANITIZER_ENV_${profile}}
      PARENT_SCOPE)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE)
  if(CMAKE_ARGC EQUAL 5 AND CMAKE_ARGV3 STREQUAL "--get")
    hyleon_sanitizer_env(env "${CMAKE_ARGV4}")
    foreach(entry IN LISTS env)
      message("${entry}")
    endforeach()
  elseif(CMAKE_ARGC EQUAL 4 AND CMAKE_ARGV3 STREQUAL "--profiles")
    foreach(profile IN LISTS HYLEON_SANITIZER_PROFILES)
      message("${profile}")
    endforeach()
  else()
    message(FATAL_ERROR "usage: cmake -P cmake/hyleon_sanitizer_env.cmake --get <profile> | "
                        "--profiles")
  endif()
endif()
cmake_policy(POP)
