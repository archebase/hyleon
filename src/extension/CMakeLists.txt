include("${HYLEON_CMAKE_DIR}/hyleon_rust.cmake")

set(EXTENSION_NAME "hyleon")
set(EXTENSION_TARGET "${EXTENSION_NAME}_extension")

find_package(FFMPEG REQUIRED)
find_package(ZLIB REQUIRED)

function(hyleon_add_domain_library target)
  add_library(${target} STATIC ${ARGN})
  target_include_directories(
    ${target}
    PUBLIC "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    PRIVATE "${CMAKE_SOURCE_DIR}/src"
            "${CMAKE_SOURCE_DIR}/src/extension/registration"
            "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include")
  target_link_libraries(${target} PUBLIC hyleon_common hyleon_duckdb_headers)
  target_compile_definitions(${target} PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
  set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  hyleon_instrument(${target})
  hyleon_require_clean_compile(${target})
endfunction()

hyleon_add_domain_library(hyleon_types
    "${CMAKE_SOURCE_DIR}/src/types/hyleon_types.cpp"
    "${CMAKE_SOURCE_DIR}/src/types/hyleon_types_columns.cpp")

hyleon_add_domain_library(hyleon_media
    "${CMAKE_SOURCE_DIR}/src/media/frame_rate.cpp")
target_compile_definitions(hyleon_media PUBLIC __STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS __STDC_LIMIT_MACROS)
target_include_directories(hyleon_media SYSTEM PUBLIC "$<BUILD_INTERFACE:${FFMPEG_INCLUDE_DIRS}>")
target_link_libraries(hyleon_media PUBLIC hyleon_types)
target_link_libraries(hyleon_media PRIVATE ${FFMPEG_LIBRARIES} ZLIB::ZLIB)

hyleon_add_domain_library(hyleon_sql_parser_core
    "${CMAKE_SOURCE_DIR}/src/sql/parser/parser_extension_plan.cpp")

hyleon_add_domain_library(hyleon_auth
    "${CMAKE_SOURCE_DIR}/src/auth/access_control.cpp"
    "${CMAKE_SOURCE_DIR}/src/auth/access_control_plan.cpp"
    "${CMAKE_SOURCE_DIR}/src/auth/auth_functions.cpp"
    "${CMAKE_SOURCE_DIR}/src/auth/statements/membership.cpp"
    "${CMAKE_SOURCE_DIR}/src/auth/statements/privilege.cpp"
    "${CMAKE_SOURCE_DIR}/src/auth/statements/role.cpp")
target_link_libraries(hyleon_auth PUBLIC hyleon_metadata hyleon_sql_parser_core)

hyleon_add_domain_library(hyleon_sql_pushdown
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/pushdown_guard.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_filter_ir.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_expr_ir.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_expr_ir_complex.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_expr_ir_update.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_exec_ir.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_exec_ir_expr.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_filter_pushdown.cpp")
target_link_libraries(hyleon_sql_pushdown PUBLIC hyleon_common hyleon_duckdb_headers)

hyleon_add_domain_library(hyleon_storage
    "${CMAKE_SOURCE_DIR}/src/storage/cache/cache_eviction.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/cache/dataset_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_attach.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_ddl.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_gc.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_helpers.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/display_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/display_dataset.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/display_relation.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/namespace.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/registry.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/schema_entry.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_ddl_database.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_ddl_index.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_ddl_schema.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/catalog_ddl_table.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/catalog/table_entry.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/dataset/handle.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/dataset/json_arrow.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/dataset/mem_wal.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/dataset/stream_filters.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/ffi/arrow_compat.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/ffi/error.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/index.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/index_apply.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/index_incremental.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/index_list.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/index_metadata.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/search.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/search_fts.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/index/search_vector.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/io/http_byte_count.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/io/object_store.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/location/options.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/location/secrets.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/maintenance/maintenance.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/sql/analyze.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/sql/metadata_store.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/sql/replacement.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/sql/resolver.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/sql/session_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_scan.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_scan_bind.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_scan_init.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_scan_execute.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_scan_explain.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/scan/lance_exec.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/insert.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/mem_wal_migration.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/merge.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/transaction.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/transaction_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/storage/transaction/write.cpp"
    # Flat operator sources owned by the storage target.
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_insert.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_update.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_delete.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_delete_by_row_ids.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_create_table_as.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_merge.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/lance_merge_compaction_projection.cpp")
target_link_libraries(hyleon_storage PUBLIC hyleon_metadata hyleon_pgwire hyleon_types hyleon_sql_parser_core hyleon_sql_pushdown OpenSSL::SSL OpenSSL::Crypto)

hyleon_add_domain_library(hyleon_sql_functions
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_image_arguments.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_openai.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_options.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_provider_config.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_provider_config_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_provider_gate.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/ai/ai_provider_secrets.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/algorithm/algorithm_framing.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/algorithm/algorithm_gateway.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/algorithm/algorithm_identity.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/algorithm/algorithm_jobs.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/algorithm/algorithm_options.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/depth/depth_compression.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/depth/depth_image.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/export/export_copy.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/export/lerobot_copy.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/export/zarr_copy.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/image/image_decode.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/image/image_format.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/library/function_statements.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/library/library_path.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_blob.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_channel_plan.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_chunk_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_chunk_windows.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_codec.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_container.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_copy.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_episode.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_family_functions.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_family_reader.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_function_common.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_functions.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_h264.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_image_fmp4.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_options.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_pushdown.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_records.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_row_writer.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_segment_sampler.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_source.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_writer.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/mcap/mcap_writer_records.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/perception/blob_codec.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/perception/perception_math.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/perception/reproject_3d.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/perception/stamp_sync.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/quality/quality_aggregate.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/quality/quality_metrics.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/quality/series_aggregates.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/quality/series_metrics.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/quality/video_probe.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/video/fmp4_encode.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/video/mp4_copy.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/video/video_decode.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/functions/video/video_gop_split.cpp")
target_link_libraries(hyleon_sql_functions PUBLIC hyleon_storage hyleon_types hyleon_media hyleon_sql_parser_core hyleon_auth)

hyleon_add_domain_library(hyleon_sql_operators
    "${CMAKE_SOURCE_DIR}/src/sql/operators/physical_ai_filter.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/physical_ai_projection.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/logical_ai_filter.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/logical_ai_projection.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/operators/logical_lance_exec.cpp")
target_link_libraries(hyleon_sql_operators PUBLIC hyleon_storage hyleon_types hyleon_media hyleon_sql_parser_core hyleon_sql_pushdown)

hyleon_add_domain_library(hyleon_sql_optimizer
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/ai_optimizer_extension.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_exec_pushdown.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/optimizer/lance_scan_pushdown.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/explain_tree_renderer.cpp")
target_link_libraries(hyleon_sql_optimizer PUBLIC hyleon_sql_operators hyleon_sql_functions hyleon_storage hyleon_sql_pushdown hyleon_types hyleon_sql_parser_core)

hyleon_add_domain_library(hyleon_sql_parser
    "${CMAKE_SOURCE_DIR}/src/sql/parser/analyze_grammar.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/catalog_grammar.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/function_statements.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/function_grammar.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/role_statements.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/index_parser.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/maintenance_parser.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/role_grammar.cpp"
    "${CMAKE_SOURCE_DIR}/src/sql/parser/show_grammar.cpp")
target_link_libraries(hyleon_sql_parser PUBLIC hyleon_sql_parser_core hyleon_auth hyleon_sql_functions hyleon_storage hyleon_sql_operators)

set(HYLEON_EXTENSION_SOURCES
    "${CMAKE_SOURCE_DIR}/src/extension/hyleon_extension.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/ai_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/algorithm_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/blob_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/depth_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/explain_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/export_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/image_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/lance_grammar.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/lance_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/perception_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/quality_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/stereo_loader.cpp"
    "${CMAKE_SOURCE_DIR}/src/extension/registration/video_loader.cpp")

set(HYLEON_DOMAIN_LIBRARIES
  hyleon_types hyleon_media hyleon_auth hyleon_storage
  hyleon_sql_pushdown
  hyleon_sql_parser_core hyleon_sql_functions hyleon_sql_operators
  hyleon_sql_optimizer hyleon_sql_parser)

build_static_extension(${EXTENSION_NAME} ${HYLEON_EXTENSION_SOURCES})

target_include_directories(
  ${EXTENSION_TARGET}
  PRIVATE "${CMAKE_SOURCE_DIR}/include"
          "${CMAKE_SOURCE_DIR}/src"
          "${CMAKE_SOURCE_DIR}/src/extension/registration"
          "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include")

target_compile_definitions(${EXTENSION_TARGET} PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)

target_link_libraries(${EXTENSION_TARGET}
  hyleon_common hyleon_metadata hyleon_pgwire
  hyleon_types hyleon_media hyleon_auth hyleon_storage
  hyleon_sql_pushdown
  hyleon_sql_parser_core hyleon_sql_functions hyleon_sql_operators
  hyleon_sql_optimizer hyleon_sql_parser
  OpenSSL::SSL OpenSSL::Crypto ${FFMPEG_LIBRARIES} ZLIB::ZLIB)

target_precompile_headers(
  ${EXTENSION_TARGET} PRIVATE
  "$<$<COMPILE_LANGUAGE:CXX>:${HYLEON_DUCKDB_INCLUDE_DIR}/duckdb.hpp>")

hyleon_instrument(${EXTENSION_TARGET})
hyleon_require_clean_compile(${EXTENSION_TARGET})

hyleon_rust_staticlib(${EXTENSION_TARGET} "${CMAKE_SOURCE_DIR}/src/storage")

install(
  TARGETS ${EXTENSION_TARGET} ${HYLEON_DOMAIN_LIBRARIES}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

install(
  TARGETS hyleon_metadata hyleon_common hyleon_pgwire hyleon_duckdb_headers
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
