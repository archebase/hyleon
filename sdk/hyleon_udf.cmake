include_guard(GLOBAL)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

function(hyleon_add_function_library name)
  cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "hyleon_add_function_library(${name}) needs SOURCES")
  endif()
  if(NOT HYLEON_UDF_INCLUDE_DIR)
    message(FATAL_ERROR "set HYLEON_UDF_INCLUDE_DIR to the Hyleon SDK include directory")
  endif()
  set(sdk_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")

  add_library(${name} MODULE ${ARG_SOURCES})
  set_target_properties(${name} PROPERTIES PREFIX "" SUFFIX ".duckdb_extension"
                                         OUTPUT_NAME "${name}")
  target_compile_definitions(${name} PRIVATE DUCKDB_EXTENSION_NAME=${name})
  target_include_directories(${name} PRIVATE "${sdk_dir}" "${HYLEON_UDF_INCLUDE_DIR}")

  add_custom_command(
    TARGET ${name}
    POST_BUILD
    COMMAND "${Python3_EXECUTABLE}" "${sdk_dir}/append_metadata.py" "$<TARGET_FILE:${name}>"
    VERBATIM
    COMMENT "Giving ${name} the metadata an Hyleon function library carries")
endfunction()
