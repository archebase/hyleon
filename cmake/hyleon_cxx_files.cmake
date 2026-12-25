set(HYLEON_CXX_SOURCE_PATTERNS "${CMAKE_SOURCE_DIR}/src/*.cc" "${CMAKE_SOURCE_DIR}/src/*.cpp"
                              "${CMAKE_SOURCE_DIR}/src/*.cxx")
set(HYLEON_CXX_HEADER_PATTERNS "${CMAKE_SOURCE_DIR}/src/*.h" "${CMAKE_SOURCE_DIR}/src/*.hpp"
                              "${CMAKE_SOURCE_DIR}/src/*.hxx")

function(hyleon_is_cxx_file out_var path)
  if(path MATCHES "\\.(cc|cpp|cxx|h|hpp|hxx)$")
    set(${out_var} ON PARENT_SCOPE)
  else()
    set(${out_var} OFF PARENT_SCOPE)
  endif()
endfunction()

function(hyleon_is_cxx_test_file out_var path)
  hyleon_is_cxx_file(cxx_file "${path}")
  if(cxx_file AND path MATCHES "/test/")
    set(${out_var} ON PARENT_SCOPE)
  else()
    set(${out_var} OFF PARENT_SCOPE)
  endif()
endfunction()
