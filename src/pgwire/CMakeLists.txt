add_library(hyleon_pgwire STATIC
  binary.cpp
  binary_numeric.cpp
  pg_catalog/catalog.cpp
  pg_catalog/functions.cpp
  pg_catalog/views.cpp
  catalog_display/databases.cpp
  catalog_display/indexes.cpp
  catalog_display/schemas.cpp
  catalog_display/tables.cpp
  sql_compat/catalog_functions.cpp
  sql_compat/settings.cpp
  sql_compat/views.cpp
  compatibility_settings.cpp
  copy.cpp
  copy_binary.cpp
  copy_header_rewrite.cpp
  copy_load.cpp
  copy_options.cpp
  copy_out.cpp
  explain_compat.cpp
  json_compat.cpp
  md5.cpp
  numeric_cast.cpp
  numeric_compat.cpp
  numeric_decimal.cpp
  numeric_quotient.cpp
  numeric_quotient_sql.cpp
  pg_setting_value.cpp
  pg_settings_catalog.cpp
  pg_system_views.cpp
  protocol.cpp
  scram.cpp
  security_observability.cpp
  net/connection.cpp
  net/listener.cpp
  net/startup.cpp
  session/auth.cpp
  session/copy.cpp
  session/extended.cpp
  session/settings.cpp
  session/settings_restore.cpp
  session/settings_validation.cpp
  session/statement_sql.cpp
  session/execute.cpp
  session/lifecycle.cpp
  statement_text.cpp
  temp_file.cpp
  types.cpp
  values.cpp
)

set_target_properties(hyleon_pgwire PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(hyleon_pgwire PUBLIC
                           "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>")
target_include_directories(hyleon_pgwire PRIVATE
                           "${CMAKE_CURRENT_LIST_DIR}"
                           "${CMAKE_CURRENT_LIST_DIR}/detail"
    "${CMAKE_SOURCE_DIR}/src"
                           "${PROJECT_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include"
                           "${PROJECT_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include")
target_link_libraries(hyleon_pgwire PUBLIC hyleon_duckdb_headers hyleon_common)
target_link_libraries(hyleon_pgwire PRIVATE OpenSSL::Crypto)
hyleon_instrument(hyleon_pgwire)
hyleon_require_clean_compile(hyleon_pgwire)

hyleon_add_cxx_test_group(
  pgwire
  DIRECTORY "${CMAKE_SOURCE_DIR}/tests/pgwire"
  LIBRARIES hyleon_pgwire
  LABELS integration
  INCLUDE_DIRECTORIES
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/detail")
