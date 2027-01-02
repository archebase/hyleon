#pragma once

#include "duckdb/common/arrow/arrow.hpp"

#include <cstddef>
#include <cstdint>

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_DATASET_NOT_FOUND = 55;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_FILTER_IR_REJECTED = 58;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_OBJECT_STORE_WRITE_UNSUPPORTED = 59;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_INIT = 60;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_WRITER_OPEN = 61;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_WRITER_PUT = 62;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_WRITER_DELETE = 63;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_WRITER_FLUSH = 64;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_MEM_WAL_WRITER_CLOSE = 65;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_DATASET_OPTIMIZE = 66;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_ERROR_DATASET_VACUUM = 67;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_STATUS_DONE = 0;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_STATUS_EMPTY = 1;

// NOLINTNEXTLINE(readability-identifier-naming)
static constexpr int32_t LANCE_STATUS_FAILED = -1;

extern "C" {
struct LanceSessionStats {
  uint64_t size_bytes;
  uint64_t approx_num_items;
};

void* lance_create_session(uint64_t index_cache_size_bytes, uint64_t metadata_cache_size_bytes);
void lance_close_session(void* session);
int32_t lance_session_get_stats(void* session, LanceSessionStats* out_stats);

void* lance_open_dataset(const char* path);
void* lance_open_dataset_with_session(const char* path, void* session);
void* lance_open_dataset_with_storage_options(const char* path, const char** option_keys,
                                              const char** option_values, size_t options_len);
void* lance_open_dataset_with_storage_options_and_session(const char* path,
                                                          const char** option_keys,
                                                          const char** option_values,
                                                          size_t options_len, void* session);
void* lance_open_dataset_at_version_with_storage_options_and_session(
    const char* path, uint64_t version, const char** option_keys, const char** option_values,
    size_t options_len, void* session);
int32_t lance_dataset_restore_version(const char* path, const char** option_keys,
                                      const char** option_values, size_t options_len, void* session,
                                      uint64_t target_version);
const char* lance_dir_namespace_list_tables(const char* root, const char** option_keys,
                                            const char** option_values, size_t options_len);
int32_t lance_dir_namespace_drop_table(const char* root, const char* table_name,
                                       const char** option_keys, const char** option_values,
                                       size_t options_len);
void* lance_open_dataset_in_dir_namespace(const char* root, const char* table_name,
                                          const char** option_keys, const char** option_values,
                                          size_t options_len, char** out_table_uri);
void* lance_open_dataset_in_dir_namespace_with_session(const char* root, const char* table_name,
                                                       const char** option_keys,
                                                       const char** option_values,
                                                       size_t options_len, void* session,
                                                       char** out_table_uri);
const char* lance_object_store_list(const char* uri, const char** option_keys,
                                    const char** option_values, size_t options_len);
int32_t lance_object_store_prefix_size(const char* uri, const char** option_keys,
                                       const char** option_values, size_t options_len,
                                       uint64_t* out_bytes);
int32_t lance_object_store_exists(const char* uri, const char** option_keys,
                                  const char** option_values, size_t options_len);
const char* lance_object_store_read_text(const char* uri, const char** option_keys,
                                         const char** option_values, size_t options_len);
int32_t lance_object_store_size(const char* uri, const char** option_keys,
                                const char** option_values, size_t options_len, uint64_t* out_size);
uint8_t* lance_object_store_read_bytes(const char* uri, const char** option_keys,
                                       const char** option_values, size_t options_len,
                                       size_t* out_len);
uint8_t* lance_object_store_read_range(const char* uri, uint64_t offset, uint64_t length,
                                       const char** option_keys, const char** option_values,
                                       size_t options_len, size_t* out_len);
void lance_free_bytes(uint8_t* ptr, size_t len);
int32_t lance_object_store_write_if_absent(const char* uri, const char* data, size_t data_len,
                                           const char** option_keys, const char** option_values,
                                           size_t options_len);
int32_t lance_object_store_write(const char* uri, const char* data, size_t data_len,
                                 const char** option_keys, const char** option_values,
                                 size_t options_len);
int32_t lance_object_store_delete(const char* uri, const char** option_keys,
                                  const char** option_values, size_t options_len);
int32_t lance_object_store_remove_tree(const char* uri, const char** option_keys,
                                       const char** option_values, size_t options_len);

const char* lance_namespace_list_tables(const char* endpoint, const char* namespace_id,
                                        const char* bearer_token, const char* api_key,
                                        const char* delimiter, const char* headers_tsv);
int32_t lance_json_arrow_schema_to_c(const char* json_schema, ArrowSchema* out_schema);
int32_t lance_namespace_describe_table_with_schema(const char* endpoint, const char* table_id,
                                                   const char* bearer_token, const char* api_key,
                                                   const char* delimiter, const char* headers_tsv,
                                                   char** out_schema_json);
int32_t lance_namespace_describe_table(const char* endpoint, const char* table_id,
                                       const char* bearer_token, const char* api_key,
                                       const char* delimiter, const char* headers_tsv,
                                       char** out_location, char** out_storage_options_tsv);
int32_t lance_namespace_create_empty_table(const char* endpoint, const char* table_id,
                                           const char* bearer_token, const char* api_key,
                                           const char* delimiter, const char* headers_tsv,
                                           char** out_location, char** out_storage_options_tsv);
int32_t lance_namespace_drop_table(const char* endpoint, const char* table_id,
                                   const char* bearer_token, const char* api_key,
                                   const char* delimiter, const char* headers_tsv);
void* lance_open_dataset_in_namespace_with_session(const char* endpoint, const char* table_id,
                                                   const char* bearer_token, const char* api_key,
                                                   const char* delimiter, const char* headers_tsv,
                                                   void* session, char** out_table_uri);
void lance_close_dataset(void* dataset);

void* lance_get_schema_for_scan(void* dataset);
void lance_free_schema(void* schema);
int32_t lance_schema_to_arrow(void* schema, ArrowSchema* out_schema);

int32_t lance_stream_next(void* stream, void** out_batch);
void lance_close_stream(void* stream);

void* lance_get_exec_schema(void* dataset, const uint8_t* exec_ir, size_t exec_ir_len);
void* lance_create_dataset_exec_stream_ir(void* dataset, const uint8_t* exec_ir, size_t exec_ir_len,
                                          int64_t threads);

int32_t lance_last_error_code();
const char* lance_last_error_message();
const char* lance_last_error_raw();
void lance_free_string(const char* s);

int64_t lance_dataset_count_rows(void* dataset);
int64_t lance_dataset_mem_wal_count_rows(void* dataset);
int64_t lance_dataset_mem_wal_fragment_count(void* dataset);
int64_t lance_dataset_mem_wal_live_bytes(void* dataset);
int64_t lance_dataset_version(void* dataset);
int64_t lance_dataset_latest_version_with_storage_options(const char* uri, const char** option_keys,
                                                          const char** option_values,
                                                          size_t option_count);
int32_t lance_delete_transaction_with_storage_options(const char* path, const char** option_keys,
                                                      const char** option_values,
                                                      size_t options_len, const uint8_t* filter_ir,
                                                      size_t filter_ir_len, void* session,
                                                      void** out_transaction,
                                                      int64_t* out_deleted_rows);

int32_t lance_dataset_add_columns(void* dataset, const ArrowSchema* new_columns_schema,
                                  const char** expressions, size_t expressions_len,
                                  uint32_t batch_size);
int32_t lance_dataset_drop_columns(void* dataset, const char** columns, size_t columns_len);
int32_t lance_dataset_alter_columns_rename(void* dataset, const char* path, const char* new_name);
int32_t lance_dataset_alter_columns_set_nullable(void* dataset, const char* path, uint8_t nullable);
int32_t lance_dataset_alter_columns_cast(void* dataset, const char* path,
                                         const ArrowSchema* new_type_schema);

int32_t lance_dataset_update_table_metadata(void* dataset, const char* key, const char* value);
int32_t lance_dataset_update_schema_metadata(void* dataset, const char* key, const char* value);
int32_t lance_dataset_update_field_metadata(void* dataset, const char* field_path, const char* key,
                                            const char* value);

int32_t lance_dataset_compact_files_with_options(void* dataset, const char* options_json,
                                                 char** out_metrics_json);
int32_t lance_dataset_cleanup_old_versions(void* dataset, int64_t older_than_seconds,
                                           uint8_t delete_unverified);
int32_t lance_dataset_cleanup_old_versions_with_options(void* dataset, const char* options_json,
                                                        char** out_metrics_json);

int32_t lance_dataset_mem_wal_status(void* dataset, char** out_json);
int32_t lance_dataset_mem_wal_initialize(void* dataset, const char* options_json);
int32_t lance_dataset_mem_wal_detach(void* dataset);
int32_t lance_read_caches_invalidate(const char* path);
int32_t lance_configure_caches(uint8_t writer_enabled, uint64_t writer_max_entries);
void* lance_mem_wal_writer_open(void* dataset, const char* options_json);
int32_t lance_mem_wal_writer_put(void* writer, ArrowArray* array);
int32_t lance_mem_wal_writer_delete(void* writer, ArrowArray* keys);
int32_t lance_mem_wal_writer_flush(void* writer);
int32_t lance_mem_wal_writer_close(void* writer);
int32_t lance_mem_wal_remove_sstables(const char* path, const char** option_keys,
                                      const char** option_values, size_t options_len, void* session,
                                      const char* artifacts);
int32_t lance_mem_wal_remove_compacted_sstables(const char* path, const char** option_keys,
                                                const char** option_values, size_t options_len,
                                                void* session, const char* artifacts);
int32_t lance_dataset_optimize_with_options(void* dataset, const char* options_json,
                                            char** out_metrics_json);
int32_t lance_dataset_vacuum_with_options(void* dataset, const char* options_json,
                                          char** out_metrics_json);

const char* lance_dataset_list_table_metadata(void* dataset);
const char* lance_dataset_list_schema_metadata(void* dataset);
const char* lance_dataset_list_field_metadata(void* dataset, const char* field_path);

uint64_t* lance_dataset_list_fragments(void* dataset, size_t* out_len);
void lance_free_fragment_list(uint64_t* ptr, size_t len);
struct LanceFragmentStats {
  uint64_t fragment_id;
  int64_t num_rows;
  uint64_t disk_bytes;
  uint8_t disk_bytes_complete;
};

LanceFragmentStats* lance_dataset_list_fragment_stats(void* dataset, size_t* out_len);
void lance_free_fragment_stats_list(LanceFragmentStats* ptr, size_t len);

struct LanceNamedFieldStats {
  const char* name;
  uint64_t bytes_on_disk;
};

LanceNamedFieldStats* lance_dataset_list_named_field_stats(void* dataset, size_t* out_len);
void lance_free_named_field_stats_list(LanceNamedFieldStats* ptr, size_t len);
struct LanceScanReadahead {
  int64_t fragment;
  int64_t batch;
};

struct LanceDatasetScanOptions {
  int64_t limit;
  int64_t offset;
  LanceScanReadahead readahead;
};

void* lance_create_fragment_stream_ir(void* dataset, uint64_t fragment_id, const char** columns,
                                      size_t columns_len, const uint8_t* filter_ir,
                                      size_t filter_ir_len, const LanceScanReadahead* readahead);
void* lance_create_dataset_stream_ir(void* dataset, const char** columns, size_t columns_len,
                                     const uint8_t* filter_ir, size_t filter_ir_len,
                                     const LanceDatasetScanOptions* options);
void* lance_create_dataset_sample_stream_ir(void* dataset, const char** columns, size_t columns_len,
                                            double sample_percentage, int64_t seed,
                                            uint8_t repeatable);
void* lance_create_dataset_take_stream(void* dataset, const uint64_t* row_ids, size_t row_ids_len,
                                       const char** columns, size_t columns_len,
                                       bool ignore_unaddressable_row_ids);

void* lance_open_writer_with_storage_options(
    const char* path, const char* mode, const char** option_keys, const char** option_values,
    size_t options_len, uint64_t max_rows_per_file, uint64_t max_rows_per_group,
    uint64_t max_bytes_per_file, const char* data_storage_version, bool normalize_vectors,
    void* session, const ArrowSchema* schema);
void* lance_open_uncommitted_writer_with_storage_options(
    const char* path, const char* mode, const char** option_keys, const char** option_values,
    size_t options_len, uint64_t max_rows_per_file, uint64_t max_rows_per_group,
    uint64_t max_bytes_per_file, const char* data_storage_version, bool normalize_vectors,
    void* session, const ArrowSchema* schema);
static_assert(sizeof(void*) != 8 ||
                  (offsetof(ArrowArray, length) == 0 && offsetof(ArrowArray, null_count) == 8 &&
                   offsetof(ArrowArray, offset) == 16 && offsetof(ArrowArray, n_buffers) == 24 &&
                   offsetof(ArrowArray, n_children) == 32 && offsetof(ArrowArray, buffers) == 40 &&
                   offsetof(ArrowArray, children) == 48 && offsetof(ArrowArray, dictionary) == 56 &&
                   offsetof(ArrowArray, release) == 64 && offsetof(ArrowArray, private_data) == 72),
              "ArrowArray must keep the Arrow C data interface layout the Rust side reads");
int32_t lance_writer_write_batch(void* writer, ArrowArray* array);
int32_t lance_writer_finish(void* writer);
int32_t lance_writer_finish_uncommitted(void* writer, void** out_transaction);
void lance_close_writer(void* writer);

int32_t lance_commit_transaction_with_storage_options(const char* path, const char** option_keys,
                                                      const char** option_values,
                                                      size_t options_len, void* session,
                                                      void* transaction);
int32_t lance_commit_transaction_with_storage_options_txid(
    const char* path, const char** option_keys, const char** option_values, size_t options_len,
    void* session, void* transaction, const char* txid, char** out_ranges_json);
void lance_free_transaction(void* transaction);
int32_t lance_transaction_is_mem_wal_pending(void* transaction);
int64_t lance_transaction_read_version(void* transaction);

int32_t lance_overwrite_update_transaction_with_irs_and_storage_options(
    const char* path, const char** option_keys, const char** option_values, size_t options_len,
    const uint8_t* predicate_ir, size_t predicate_ir_len, const char** set_columns,
    const uint8_t** set_expr_irs, const size_t* set_expr_ir_lens, size_t set_len,
    uint64_t max_rows_per_file, uint64_t max_rows_per_group, uint64_t max_bytes_per_file,
    void* session, void** out_transaction, uint64_t* out_rows_updated);

int32_t lance_merge_begin_with_storage_options(const char* path, const char** option_keys,
                                               const char** option_values, size_t options_len,
                                               uint64_t max_rows_per_file,
                                               uint64_t max_rows_per_group,
                                               uint64_t max_bytes_per_file, void* session,
                                               void** out_merge_handle);
int32_t lance_merge_add_delete_rowids(void* merge_handle, const uint64_t* row_ids,
                                      size_t row_ids_len);
int32_t lance_merge_deleted_rowids_count(void* merge_handle, uint64_t* out_count);
int32_t lance_merge_add_insert_batch(void* merge_handle, void* array);
int32_t lance_merge_finish_uncommitted(void* merge_handle, void** out_transaction);
void lance_merge_abort(void* merge_handle);

const char* lance_explain_dataset_scan_ir(void* dataset, const char** columns, size_t columns_len,
                                          const uint8_t* filter_ir, size_t filter_ir_len,
                                          int64_t limit, int64_t offset, uint8_t verbose);

void* lance_get_knn_schema(void* dataset, const char* vector_column, const float* query_values,
                           size_t query_len, uint64_t k, uint64_t nprobes, uint64_t refine_factor,
                           uint8_t prefilter, uint8_t use_index);
void* lance_create_knn_stream_ir(void* dataset, const char* vector_column,
                                 const float* query_values, size_t query_len, uint64_t k,
                                 uint64_t nprobes, uint64_t refine_factor, const uint8_t* filter_ir,
                                 size_t filter_ir_len, uint8_t prefilter, uint8_t use_index);

const char* lance_explain_knn_scan_ir(void* dataset, const char* vector_column,
                                      const float* query_values, size_t query_len, uint64_t k,
                                      uint64_t nprobes, uint64_t refine_factor,
                                      const uint8_t* filter_ir, size_t filter_ir_len,
                                      uint8_t prefilter, uint8_t use_index, uint8_t verbose);

void* lance_get_fts_schema(void* dataset, const char* text_column, const char* query, uint64_t k,
                           uint8_t prefilter);
const char* lance_get_fts_index_name(void* dataset, const char* text_column);
void* lance_create_fts_stream_ir(void* dataset, const char* text_column, const char* query,
                                 uint64_t k, const uint8_t* filter_ir, size_t filter_ir_len,
                                 uint8_t prefilter);

enum LanceNamespaceKind : uint8_t {
  LanceNamespaceKindDirectory = 0,
  LanceNamespaceKindRest = 1,
};

struct LanceNamespaceSearchConfig {
  LanceNamespaceKind namespace_kind;
  const char* root;
  const char** option_keys;
  const char** option_values;
  size_t options_len;
  const char* endpoint;
  const char* table_id;
  const char* bearer_token;
  const char* api_key;
  const char* delimiter;
  const char* headers_tsv;
  const char** columns;
  size_t columns_len;
  const char* filter;
  uint64_t k;
  uint8_t prefilter;
};

static_assert(sizeof(LanceNamespaceSearchConfig::namespace_kind) == 1,
              "namespace_kind is one byte, which is what the Rust side reads");

struct LanceNamespaceVectorSearchOptions {
  const char* vector_column;
  const float* query_values;
  size_t query_len;
  uint64_t nprobes;
  uint64_t refine_factor;
  uint8_t use_index;
};

struct LanceNamespaceFtsSearchOptions {
  const char* text_column;
  const char* query;
};

void* lance_create_namespace_vector_search_stream(const LanceNamespaceSearchConfig* config,
                                                  const LanceNamespaceVectorSearchOptions* options);
void* lance_create_namespace_fts_search_stream(const LanceNamespaceSearchConfig* config,
                                               const LanceNamespaceFtsSearchOptions* options);

void* lance_get_hybrid_schema(void* dataset);
void* lance_create_hybrid_stream_ir(void* dataset, const char* vector_column,
                                    const float* query_values, size_t query_len,
                                    const char* text_column, const char* text_query, uint64_t k,
                                    uint64_t nprobes, uint64_t refine_factor,
                                    const uint8_t* filter_ir, size_t filter_ir_len,
                                    uint8_t prefilter, uint8_t use_index, float alpha,
                                    uint32_t oversample_factor);

int32_t lance_dataset_create_index(void* dataset, const char* index_name, const char** columns,
                                   size_t columns_len, const char* index_type,
                                   const char* params_json, uint8_t replace, uint8_t train);
int32_t lance_dataset_drop_index(void* dataset, const char* index_name);
int32_t lance_dataset_optimize_index_with_options(void* dataset, const char* index_name,
                                                  const char* options_json,
                                                  char** out_metrics_json);
void* lance_get_index_list_schema(void* dataset);
void* lance_create_index_list_stream(void* dataset);
char** lance_dataset_list_scalar_indexed_columns(void* dataset, size_t* out_len);
void lance_free_scalar_indexed_columns(char** ptr, size_t len);

struct LanceIndexMetadataRow {
  const char* name;
  const char* metadata_json;
  const char* covered_fragments_json;
  const char* uncovered_fragments_json;
  int64_t rows_indexed;
  int64_t size_bytes;
};

struct LanceTableMetadataSnapshot {
  int64_t dataset_version;
  const char* fragments_json;
  LanceIndexMetadataRow* indices;
  size_t indices_len;
};

int32_t lance_dataset_export_index_metadata(void* dataset,
                                            LanceTableMetadataSnapshot** out_snapshot);
void lance_free_index_metadata_snapshot(LanceTableMetadataSnapshot* snapshot);
int32_t lance_dataset_apply_index_change(void* dataset, const char* index_name, const char* column,
                                         const char* index_type, const char* params_json,
                                         const char* options_json, const uint64_t* fragment_ids,
                                         size_t fragment_ids_len, char** out_metrics_json);

int32_t lance_dataset_fragment_ids_json(void* dataset, char** out_json);
int32_t lance_dataset_build_index_fragment(void* dataset, const char* index_name,
                                           const char* column, const char* index_type,
                                           const char* params_json, uint64_t fragment_id,
                                           uint8_t replace, uint8_t train,
                                           char** out_result_json);
int32_t lance_dataset_commit_index_fragments(void* dataset, const char* index_name,
                                             const char* column, const char* index_type,
                                             const char* params_json, uint8_t replace,
                                             const char* fragments_json,
                                             char** out_metrics_json);
int32_t lance_arrow_ipc_encode_binary_batch(const uint8_t* const* values,
                                            const int64_t* lengths, int64_t count,
                                            char** out_json);
int32_t lance_arrow_ipc_decode_binary_batch(const char* schema_b64, const char* header_b64,
                                            const char* body_b64, char** out_json);

void lance_free_batch(void* batch);
int32_t lance_batch_to_arrow(void* batch, ArrowArray* out_array, ArrowSchema* out_schema);
}
