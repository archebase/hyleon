include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

add_library(hyleon_metadata STATIC
  backend/duckdb/read.cpp
  backend/duckdb/write.cpp
  backend/duckdb/transaction.cpp
  backend/duckdb/roles.cpp
  backend/postgres/read.cpp
  backend/postgres/write.cpp
  backend/postgres/transaction.cpp
  backend/postgres/roles.cpp
  metadata_shared.cpp
  metadata_store.cpp
  metadata_write_policy.cpp)
target_include_directories(
  hyleon_metadata PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/detail")
target_link_libraries(hyleon_metadata PUBLIC hyleon_common)
target_include_directories(hyleon_metadata SYSTEM PRIVATE "${HYLEON_DUCKDB_INCLUDE_DIR}")
hyleon_instrument(hyleon_metadata)
hyleon_require_clean_compile(hyleon_metadata)

hyleon_link_static_libpq(hyleon_metadata)

set_target_properties(hyleon_metadata PROPERTIES POSITION_INDEPENDENT_CODE ON)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/hyleon/metadata/metadata_names.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/hyleon/metadata/metadata_store.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/hyleon/metadata/metadata_types.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/hyleon/metadata/metadata_counters.hpp"
              "${CMAKE_CURRENT_SOURCE_DIR}/include/hyleon/metadata/partition_bounds.hpp"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/hyleon/metadata")

hyleon_add_cxx_test_group(
  metadata
  LIBRARIES hyleon_metadata
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/detail")
