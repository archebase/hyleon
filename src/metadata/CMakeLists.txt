include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

add_library(hyleon_metadata STATIC metadata_duckdb.cpp metadata_postgres.cpp
                               metadata_shared.cpp metadata_store.cpp metadata_write_policy.cpp)
target_include_directories(
  hyleon_metadata PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

target_include_directories(hyleon_metadata SYSTEM PRIVATE "${HYLEON_DUCKDB_INCLUDE_DIR}")
target_include_directories(hyleon_metadata PRIVATE "${PROJECT_SOURCE_DIR}/src/pgwire/include")
target_link_libraries(hyleon_metadata PRIVATE hyleon_env)
hyleon_instrument(hyleon_metadata)
hyleon_require_clean_compile(hyleon_metadata)

hyleon_link_static_libpq(hyleon_metadata)

set_target_properties(hyleon_metadata PROPERTIES POSITION_INDEPENDENT_CODE ON)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/metadata/metadata_names.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/metadata/metadata_store.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/metadata/partition_bounds.hpp"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/metadata")

hyleon_add_cxx_test_group(
  metadata
  LIBRARIES hyleon_metadata hyleon_env
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}")
