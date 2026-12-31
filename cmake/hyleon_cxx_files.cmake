set(HYLEON_CXX_SOURCE_PATTERNS "${CMAKE_SOURCE_DIR}/src/*.cc" "${CMAKE_SOURCE_DIR}/src/*.cpp"
                              "${CMAKE_SOURCE_DIR}/src/*.cxx" "${CMAKE_SOURCE_DIR}/tests/*.cpp"
                              "${CMAKE_SOURCE_DIR}/tests/*.cc" "${CMAKE_SOURCE_DIR}/tests/*.cxx")
set(HYLEON_CXX_HEADER_PATTERNS "${CMAKE_SOURCE_DIR}/include/*.h" "${CMAKE_SOURCE_DIR}/include/*.hpp"
                              "${CMAKE_SOURCE_DIR}/include/*.hxx" "${CMAKE_SOURCE_DIR}/src/*.h"
                              "${CMAKE_SOURCE_DIR}/src/*.hpp" "${CMAKE_SOURCE_DIR}/src/*.hxx"
                              "${CMAKE_SOURCE_DIR}/tests/*.hpp" "${CMAKE_SOURCE_DIR}/tests/*.h"
                              "${CMAKE_SOURCE_DIR}/tests/*.hxx")

function(hyleon_is_cxx_file out_var path)
  if(path MATCHES "\\.(cc|cpp|cxx|h|hpp|hxx)$")
    set(${out_var} ON PARENT_SCOPE)
  else()
    set(${out_var} OFF PARENT_SCOPE)
  endif()
endfunction()

function(hyleon_is_cxx_test_file out_var path)
  hyleon_is_cxx_file(cxx_file "${path}")
  if(cxx_file AND (path MATCHES "/test/" OR path MATCHES "/tests/"))
    set(${out_var} ON PARENT_SCOPE)
  else()
    set(${out_var} OFF PARENT_SCOPE)
  endif()
endfunction()
