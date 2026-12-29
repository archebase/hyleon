add_library(
  hyleon_pgwire
  STATIC
  binary.cpp
  catalog_compat.cpp
  catalog_display.cpp
  catalog_display_source.cpp
  compatibility_settings.cpp
  copy.cpp
  copy_binary.cpp
  copy_options.cpp
  copy_out.cpp
  errors.cpp
  explain_compat.cpp
  fragment_cache_metrics.cpp
  json_compat.cpp
  md5.cpp
  numeric_compat.cpp
  numeric_cast.cpp
  numeric_quotient.cpp
  numeric_quotient_sql.cpp
  pg_compat.cpp
  pg_setting_value.cpp
  pg_settings_catalog.cpp
  pg_system_views.cpp
  protocol.cpp
  scram.cpp
  security_observability.cpp
  server.cpp
  session.cpp
  session_copy.cpp
  session_extended.cpp
  session_settings.cpp
  session_settings_validation.cpp
  statement_text.cpp
  temp_file.cpp
  types.cpp
  values.cpp)

# The SDK links this static library into libhyleon.so, so it has to be position independent
# even when nothing in the default build makes a shared object out of it.
set_target_properties(hyleon_pgwire PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(hyleon_pgwire PUBLIC "${CMAKE_CURRENT_LIST_DIR}/include")
target_include_directories(hyleon_pgwire PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
target_include_directories(hyleon_pgwire PRIVATE
                           "${PROJECT_SOURCE_DIR}/src/metadata/include"
                           "${PROJECT_SOURCE_DIR}/src/physical_ai/include"
                           "${PROJECT_SOURCE_DIR}/src/physical_ai/lance/include"
                           "${PROJECT_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include"
                           "${PROJECT_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include")
target_include_directories(hyleon_pgwire SYSTEM PUBLIC
                           "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src/physical_ai/include>")

target_link_libraries(hyleon_pgwire PUBLIC hyleon_duckdb_headers)
target_link_libraries(hyleon_pgwire PRIVATE OpenSSL::Crypto)
hyleon_instrument(hyleon_pgwire)
hyleon_require_clean_compile(hyleon_pgwire)

hyleon_add_cxx_test_group(
  pgwire
  LIBRARIES hyleon_pgwire
  LABELS integration
  INCLUDE_DIRECTORIES
    "${CMAKE_CURRENT_LIST_DIR}"
    "${PROJECT_SOURCE_DIR}/src/metadata/include")
