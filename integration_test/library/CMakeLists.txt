cmake_minimum_required(VERSION 3.28)
project(hyleon_test_udf LANGUAGES C)

if(NOT HYLEON_UDF_SDK_DIR)
  message(FATAL_ERROR "set HYLEON_UDF_SDK_DIR to the repository's sdk directory")
endif()

list(APPEND CMAKE_MODULE_PATH "${HYLEON_UDF_SDK_DIR}")
include(hyleon_udf)

hyleon_add_function_library(hyleon_test_udf SOURCES hyleon_test_udf.c)

hyleon_add_function_library(hyleon_test_udf_twin SOURCES hyleon_test_udf_twin.c)

if(HYLEON_UDF_TEST_OFFSET)
  target_compile_definitions(hyleon_test_udf PRIVATE HYLEON_UDF_ADD_OFFSET=${HYLEON_UDF_TEST_OFFSET})
endif()
