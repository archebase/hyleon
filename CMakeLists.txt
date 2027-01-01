cmake_minimum_required(VERSION 3.28)

if(POLICY CMP0174)
  cmake_policy(SET CMP0174 NEW)
endif()

project(hyleon-build LANGUAGES C CXX)

set(HYLEON_CMAKE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include("${HYLEON_CMAKE_DIR}/hyleon_cxx_files.cmake")
include("${HYLEON_CMAKE_DIR}/hyleon_project.cmake")
include("${HYLEON_CMAKE_DIR}/hyleon_engine.cmake")
include("${HYLEON_CMAKE_DIR}/hyleon_coverage.cmake")
include("${HYLEON_CMAKE_DIR}/hyleon_tests.cmake")

set(DUCKDB_EXTENSION_CONFIGS
    "${HYLEON_CMAKE_DIR}/hyleon_extensions.cmake"
    CACHE FILEPATH "DuckDB extension config entrypoint for hyleon")

set(DUCKDB_OPTIMIZATION_PROFILE "NONE" CACHE STRING "DuckDB architecture optimization profile")

set(BUILD_SHELL OFF CACHE BOOL "Build the DuckDB shell and SQLite API wrappers" FORCE)
set(BUILD_UNITTESTS OFF CACHE BOOL "Build the DuckDB unittest runner" FORCE)

set(ENABLE_SANITIZER OFF CACHE BOOL "Instrument DuckDB's Debug build with the address sanitizer" FORCE)
set(ENABLE_UBSAN OFF CACHE BOOL "Instrument DuckDB's Debug build with the undefined behavior sanitizer" FORCE)

set(z_vcpkg_curl_libraries_warning_issued
    1
    CACHE INTERNAL "Suppress the vcpkg curl wrapper advisory")

# These suites register several CTest cases through hyleon_add_cxx_split_test.
set_property(GLOBAL PROPERTY HYLEON_CXX_SPLIT_SUITES metadata_store pgwire_catalog_compat)

add_subdirectory(src/common)
add_subdirectory(src/metadata)
add_subdirectory(src/pgwire)

add_subdirectory(vendor/duckdb)

if(TARGET duckdb)
  set_target_properties(duckdb PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()

function(hyleon_quiet_vendored_warnings target)
  if(TARGET ${target})
    target_compile_options(${target} PRIVATE ${ARGN})
  endif()
endfunction()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  hyleon_quiet_vendored_warnings(duckdb_core_functions_date -Wno-stringop-overflow
                                -Wno-unused-function)
  hyleon_quiet_vendored_warnings(duckdb_aggr_distr -Wno-class-memaccess)
  hyleon_quiet_vendored_warnings(duckdb_core_functions_distributive -Wno-class-memaccess)
endif()

hyleon_quiet_vendored_warnings(duckdb_planner_filter -Wno-sign-compare)
hyleon_quiet_vendored_warnings(duckdb_utf8proc -Wno-sign-compare)
hyleon_quiet_vendored_warnings(httpfs_library -Wno-sign-compare)

if(TARGET duckdb_zstd)
  get_target_property(hyleon_zstd_interface_dirs duckdb_zstd INTERFACE_INCLUDE_DIRECTORIES)
  if(hyleon_zstd_interface_dirs)
    set_property(TARGET duckdb_zstd APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
                 ${hyleon_zstd_interface_dirs})
  endif()
endif()

if(UNIX AND NOT APPLE AND TARGET duckdb)
  target_link_options(duckdb PRIVATE "LINKER:-Bsymbolic")
endif()

add_subdirectory(src/server)

option(HYLEON_BUILD_PYTHON_SDK "Build the hyleon embedding library for the Python SDK" OFF)
if(HYLEON_BUILD_PYTHON_SDK)
  add_subdirectory(src/c_api)
endif()

set(HYLEON_TEST_PUBLIC_INCLUDE_DIRS
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/tests/include")

hyleon_add_cxx_test_group(sql_domains
  DIRECTORY tests/sql
  LIBRARIES hyleon_extension
  INTEGRATION_SUITES
    ai_assertions execute_job blob_functions depth_null_guard export_zarr export_lerobot
    export_merged_mcap image_null_guard function_text mcap_copy mcap_export mcap_functions
    mcap_image_fmp4 mcap_records_emit mcap_segment_sampler mcap_udf_contract blob_codec perception_null_guard
    stamp_sync quality_aggregates video_probe stereo_characterization stereo_null_guard stereo_rectification
    stereo_rectify mp4_copy video_frame_index video_null_guard explain_assertions explain_tree
    index_assertions search_assertions)
hyleon_add_cxx_test_group(storage_domains
  DIRECTORY tests/storage
  LIBRARIES hyleon_extension
  INTEGRATION_SUITES
    alter_table authorization_boundary catalog_snapshot_cache composite_primary_key deletion_marker filter_ir_rejection incremental_index
    index_fragment_ids lance_write lance_ir_depth_guard lance_maintenance lance_mem_wal_status lance_stats_list mem_wal_index_update
    lance_table_name metadata_backend_message metadata_write_outcome session_prepared_visibility search_mem_wal lance_search_options
    secret_redaction session_assertions session_option lance_parse_entry)
hyleon_add_cxx_test_group(types_domains DIRECTORY tests/types LIBRARIES hyleon_extension)
hyleon_add_cxx_test_group(media_domains DIRECTORY tests/media LIBRARIES hyleon_extension)
hyleon_add_cxx_test_group(extension_domain_tests DIRECTORY tests/extension LIBRARIES hyleon_extension)
hyleon_add_cxx_test_group(support_tests SOURCES tests/support/test_helpers_test.cpp LIBRARIES hyleon_test_main)

hyleon_add_cxx_tests_target()
hyleon_add_cxx_split_test(metadata_store_contract_duckdb metadata_store metadata_store_contract_duckdb unit)
hyleon_add_cxx_split_test(metadata_store_contract_postgres metadata_store metadata_store_contract_postgres integration)
hyleon_add_cxx_split_test(metadata_store_registry metadata_store metadata_store_registry integration)
hyleon_add_cxx_split_test(metadata_store_misc metadata_store metadata_store_misc unit)
set_tests_properties(metadata_store_contract_postgres PROPERTIES RESOURCE_LOCK hyleon-postgres)
hyleon_add_cxx_split_test(pgwire_catalog_compat_numeric pgwire_catalog_compat pgwire_catalog_compat_numeric integration)
hyleon_add_cxx_split_test(pgwire_catalog_compat_fragments pgwire_catalog_compat pgwire_catalog_compat_fragments integration)
hyleon_add_cxx_split_test(pgwire_catalog_compat_rewrite pgwire_catalog_compat pgwire_catalog_compat_rewrite unit)
hyleon_add_cxx_split_test(pgwire_catalog_compat_catalog pgwire_catalog_compat pgwire_catalog_compat_catalog integration)
hyleon_add_cxx_split_test(pgwire_catalog_compat_json pgwire_catalog_compat pgwire_catalog_compat_json integration)
hyleon_add_cxx_split_test(pgwire_catalog_compat_explain pgwire_catalog_compat pgwire_catalog_compat_explain integration)
hyleon_add_cxx_split_test(pgwire_catalog_compat_tokens pgwire_catalog_compat pgwire_catalog_compat_tokens unit)
hyleon_write_coverage_manifest()

set(HYLEON_VERSION_FACTS_FILE "${CMAKE_BINARY_DIR}/hyleon-version.txt")
file(GENERATE
     OUTPUT "${HYLEON_VERSION_FACTS_FILE}"
     CONTENT "hyleon=${HYLEON_VERSION_STRING}\nduckdb=${HYLEON_DUCKDB_VERSION}\n")

include("${HYLEON_CMAKE_DIR}/dev_tools.cmake")
include("${HYLEON_CMAKE_DIR}/hyleon_targets.cmake")
