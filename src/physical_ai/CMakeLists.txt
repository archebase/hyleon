include("${HYLEON_CMAKE_DIR}/hyleon_rust.cmake")

set(EXTENSION_NAME "physical_ai")
set(EXTENSION_TARGET "${EXTENSION_NAME}_extension")

set(CACHE_SOURCES cache_eviction.cpp frame_rate.cpp parser_extension_plan.cpp)

set(LANCE_SOURCES
    lance/lance_analyze.cpp
    lance/lance_arrow_compat.cpp
    lance/lance_metadata_store.cpp
    lance/lance_catalog_registry.cpp
    lance/lance_catalog_statements.cpp
    lance/lance_common.cpp
    lance/http_byte_count.cpp
    lance/lance_dataset_cache.cpp
    lance/lance_delete.cpp
    lance/lance_exec_ir.cpp
    lance/lance_expr_ir_complex.cpp
    lance/lance_expr_ir.cpp
    lance/lance_filter_ir.cpp
    lance/lance_grammar.cpp
    lance/lance_index.cpp
    lance/lance_index_incremental.cpp
    lance/lance_index_metadata.cpp
    lance/lance_insert.cpp
    lance/lance_loader.cpp
    lance/lance_json_arrow.cpp
    lance/lance_logical_exec.cpp
    lance/lance_maintenance.cpp
    lance/lance_mem_wal_migration.cpp
    lance/lance_merge.cpp
    lance/lance_pushdown_guard.cpp
    lance/lance_replacement.cpp
    lance/lance_resolver.cpp
    lance/lance_scan.cpp
    lance/lance_search.cpp
    lance/lance_show_grammar.cpp
    lance/lance_secrets.cpp
    lance/lance_session_state.cpp
    lance/lance_storage.cpp
    lance/lance_update.cpp
    lance/lance_write.cpp)

set(BLOB_SOURCES blob/blob_loader.cpp)

set(AUTH_SOURCES
    auth/access_control.cpp
    auth/auth_functions.cpp
    auth/role_grammar.cpp
    auth/role_statements.cpp)

set(FUNCTION_LIBRARY_SOURCES
    function_library/function_grammar.cpp
    function_library/function_statements.cpp
    function_library/library_path.cpp)

set(AI_SOURCES
    ai/ai_image_arguments.cpp
    ai/ai_loader.cpp
    ai/ai_openai.cpp
    ai/ai_options.cpp
    ai/ai_optimizer_extension.cpp
    ai/ai_provider_config_cache.cpp
    ai/ai_provider_gate.cpp
    ai/ai_provider_secrets.cpp
    ai/logical_ai_filter.cpp
    ai/logical_ai_projection.cpp
    ai/physical_ai_filter.cpp
    ai/physical_ai_projection.cpp)

set(TYPES_SOURCES types/physical_ai_types.cpp)

set(IMAGE_SOURCES image/image_decode.cpp image/image_loader.cpp image/image_format.cpp)

set(PERCEPTION_SOURCES perception/blob_codec.cpp perception/perception_loader.cpp perception/stamp_sync.cpp
    perception/perception_math.cpp
    perception/reproject_3d.cpp)

set(MCAP_SOURCES mcap/mcap_channel_plan.cpp mcap/mcap_codec.cpp mcap/mcap_container.cpp
    mcap/mcap_copy.cpp mcap/mcap_episode.cpp mcap/mcap_functions.cpp mcap/mcap_h264.cpp
    mcap/mcap_blob.cpp mcap/mcap_chunk_cache.cpp mcap/mcap_chunk_windows.cpp
    mcap/mcap_family_functions.cpp
    mcap/mcap_family_reader.cpp mcap/mcap_function_common.cpp mcap/mcap_pushdown.cpp
    mcap/mcap_image_fmp4.cpp
    mcap/mcap_options.cpp mcap/mcap_records.cpp
    mcap/mcap_row_writer.cpp
    mcap/mcap_segment_sampler.cpp
    mcap/mcap_source.cpp mcap/mcap_writer.cpp)

set(VIDEO_SOURCES video/fmp4_encode.cpp video/mp4_copy.cpp video/video_decode.cpp
    video/video_gop_split.cpp
    video/video_loader.cpp)

set(EXPLAIN_SOURCES explain/explain_loader.cpp explain/explain_tree_renderer.cpp)

set(DEPTH_SOURCES depth/depth_compression.cpp depth/depth_image.cpp depth/depth_loader.cpp)

set(QUALITY_SOURCES quality/quality_metrics.cpp quality/quality_aggregate.cpp
    quality/series_metrics.cpp quality/series_aggregates.cpp quality/video_probe.cpp
    quality/quality_loader.cpp)

set(STEREO_SOURCES stereo/stereo_loader.cpp)

add_subdirectory(algorithm)

build_static_extension(${EXTENSION_NAME} physical_ai_extension.cpp ${CACHE_SOURCES}
                       ${LANCE_SOURCES}
                       ${BLOB_SOURCES} ${AUTH_SOURCES} ${TYPES_SOURCES} ${IMAGE_SOURCES}
                       ${PERCEPTION_SOURCES} ${MCAP_SOURCES}
                       ${FUNCTION_LIBRARY_SOURCES}
                       ${AI_SOURCES}
                       ${VIDEO_SOURCES}
                       ${EXPLAIN_SOURCES} ${DEPTH_SOURCES} ${QUALITY_SOURCES} ${STEREO_SOURCES}
                       ${ALGORITHM_SOURCES})

target_include_directories(
  ${EXTENSION_TARGET}
  PRIVATE "${CMAKE_CURRENT_LIST_DIR}/include" "${CMAKE_CURRENT_LIST_DIR}/lance/include"
          "${CMAKE_CURRENT_LIST_DIR}"
          "${CMAKE_CURRENT_LIST_DIR}/ai/include" "${CMAKE_CURRENT_LIST_DIR}/video/include"
          "${CMAKE_CURRENT_LIST_DIR}/explain/include" "${CMAKE_CURRENT_LIST_DIR}/depth/include"
          "${CMAKE_CURRENT_LIST_DIR}/blob/include"
          "${CMAKE_CURRENT_LIST_DIR}/types/include" "${CMAKE_CURRENT_LIST_DIR}/image/include" "${CMAKE_CURRENT_LIST_DIR}/perception/include" "${CMAKE_CURRENT_LIST_DIR}/mcap/include"
          "${CMAKE_CURRENT_LIST_DIR}/quality/include"
          "${CMAKE_CURRENT_LIST_DIR}/stereo/include"
          "${CMAKE_CURRENT_LIST_DIR}/algorithm/include"
          "${CMAKE_CURRENT_SOURCE_DIR}/../pgwire/include")

target_compile_definitions(${EXTENSION_TARGET} PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)

target_link_libraries(${EXTENSION_TARGET} OpenSSL::SSL OpenSSL::Crypto)

find_package(FFMPEG REQUIRED)
set(HYLEON_EXPORT_WARNING_GATE_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/export/include"
    "${CMAKE_CURRENT_LIST_DIR}/include" ${HYLEON_SOURCE_INCLUDE_DIR} ${HYLEON_DUCKDB_INCLUDE_DIR}
    "${CMAKE_CURRENT_SOURCE_DIR}/../pgwire/include" ${FFMPEG_INCLUDE_DIRS})
set(HYLEON_EXPORT_WARNING_GATE_COMPILE_DEFINITIONS CPPHTTPLIB_OPENSSL_SUPPORT)
find_package(ZLIB REQUIRED)
target_link_libraries(${EXTENSION_TARGET} ${FFMPEG_LIBRARIES} ZLIB::ZLIB)

target_link_libraries(${EXTENSION_TARGET} hyleon_metadata hyleon_env)

target_precompile_headers(
  ${EXTENSION_TARGET} PRIVATE
  "$<$<COMPILE_LANGUAGE:CXX>:${HYLEON_DUCKDB_INCLUDE_DIR}/duckdb.hpp>")

hyleon_instrument(${EXTENSION_TARGET})
hyleon_require_clean_compile(${EXTENSION_TARGET})

add_subdirectory(export)

hyleon_rust_staticlib(${EXTENSION_TARGET} "${CMAKE_CURRENT_LIST_DIR}/lance")

install(
  TARGETS ${EXTENSION_TARGET}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

install(
  TARGETS hyleon_metadata hyleon_env
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

hyleon_add_cxx_test_group(
  physical_ai
  LIBRARIES ${EXTENSION_TARGET}
  INCLUDE_DIRECTORIES
    "${CMAKE_CURRENT_LIST_DIR}/include" "${CMAKE_CURRENT_LIST_DIR}/lance/include"
    "${CMAKE_CURRENT_LIST_DIR}/mcap/include" "${CMAKE_CURRENT_LIST_DIR}/export/include"
    "${CMAKE_CURRENT_LIST_DIR}/ai/include"
    "${CMAKE_CURRENT_LIST_DIR}/depth/include" "${CMAKE_CURRENT_LIST_DIR}/image/include"
    "${CMAKE_CURRENT_LIST_DIR}/perception/include" "${CMAKE_CURRENT_LIST_DIR}/quality/include"
    "${CMAKE_CURRENT_LIST_DIR}/stereo/include" "${CMAKE_CURRENT_LIST_DIR}/types/include"
    "${CMAKE_CURRENT_LIST_DIR}/video/include" "${CMAKE_CURRENT_LIST_DIR}/algorithm/include"
    "${CMAKE_CURRENT_LIST_DIR}/algorithm/test" "${CMAKE_CURRENT_LIST_DIR}/explain/include"
    "${CMAKE_CURRENT_LIST_DIR}/lance/include" "${HYLEON_SOURCE_INCLUDE_DIR}/metadata/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../pgwire/include"
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/auth"
    "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/yyjson/include")
