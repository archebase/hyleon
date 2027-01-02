add_library(hyleon_common STATIC errors.cpp dag_submit.cpp dag_ids.cpp)
target_include_directories(hyleon_common PUBLIC
                           "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
                           "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include>")
target_link_libraries(hyleon_common PUBLIC hyleon_duckdb_headers)
set_target_properties(hyleon_common PROPERTIES POSITION_INDEPENDENT_CODE ON)
hyleon_instrument(hyleon_common)
hyleon_require_clean_compile(hyleon_common)

hyleon_add_cxx_test_group(common DIRECTORY "${CMAKE_SOURCE_DIR}/tests/common" LIBRARIES hyleon_common)
