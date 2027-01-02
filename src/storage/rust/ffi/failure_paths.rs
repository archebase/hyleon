use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::path::{Path, PathBuf};
use std::ptr;
use std::sync::Arc;

use arrow::ffi::{FFI_ArrowArray, FFI_ArrowSchema};
use arrow_array::builder::{Float64Builder, ListBuilder};
use arrow_array::{
    Array, ArrayRef, FixedSizeListArray, Float32Array, Int64Array, RecordBatch,
    RecordBatchIterator, StringArray, StructArray,
};
use arrow_schema::{DataType, Field, Fields, Schema};
use lance::dataset::{WriteMode, WriteParams};
use lance::Dataset;
use lance_core::datatypes::Schema as LanceSchema;
use lance_core::Error as LanceError;
use lance_namespace::NamespaceError;
use serde::{Deserialize, Serialize};

use crate::error::{
    clear_last_error, lance_free_string, lance_last_error_code, lance_last_error_message, ErrorCode,
};
use crate::expr_ir::parse_expr_ir;
use crate::filter_ir::parse_filter_ir;
use crate::ir_encode::push_len;
use crate::runtime;

use super::arrow_export::{
    lance_batch_to_arrow, lance_free_batch, lance_free_schema, lance_schema_to_arrow,
};
use super::dataset::{
    lance_close_dataset, lance_dataset_count_rows, lance_dataset_list_fragment_stats,
    lance_dataset_list_fragments, lance_dataset_list_named_field_stats, lance_dataset_version,
    lance_delete_transaction_with_storage_options, lance_free_fragment_list,
    lance_free_fragment_stats_list, lance_free_named_field_stats_list, lance_get_schema_for_scan,
    lance_open_dataset, lance_open_dataset_with_session, lance_open_dataset_with_storage_options,
    lance_open_dataset_with_storage_options_and_session, LanceFragmentStats, LanceNamedFieldStats,
};
use super::dataset_take::lance_create_dataset_take_stream;
use super::dir_namespace::{
    lance_dir_namespace_drop_table, lance_open_dataset_in_dir_namespace,
    lance_open_dataset_in_dir_namespace_with_session,
};
use super::exec::{lance_create_dataset_exec_stream_ir, lance_get_exec_schema};
use super::index::INDEX_LIST_COLUMNS;
use super::index::{
    lance_create_index_list_stream, lance_dataset_create_index, lance_dataset_drop_index,
    lance_dataset_list_scalar_indexed_columns, lance_dataset_optimize_index_with_options,
    lance_free_scalar_indexed_columns, lance_get_index_list_schema,
};
use super::knn::{lance_create_knn_stream_ir, lance_explain_knn_scan_ir, lance_get_knn_schema};
use super::mem_wal_txn::lance_mem_wal_remove_compacted_sstables;
use super::merge::{
    lance_merge_abort, lance_merge_add_delete_rowids, lance_merge_add_insert_batch,
    lance_merge_begin_with_storage_options, lance_merge_deleted_rowids_count,
    lance_merge_finish_uncommitted,
};
use super::metadata_export::{
    lance_dataset_list_field_metadata, lance_dataset_list_schema_metadata,
    lance_dataset_list_table_metadata,
};
use super::namespace::{
    lance_json_arrow_schema_to_c, lance_namespace_create_empty_table,
    lance_namespace_describe_table, lance_namespace_describe_table_with_schema,
    lance_namespace_drop_table, lance_namespace_list_tables,
    lance_open_dataset_in_namespace_with_session,
};
use super::object_store::{
    lance_object_store_read_bytes, lance_object_store_read_range, lance_object_store_size,
};
use super::output::{init_string_out, write_metrics_json};
use super::query_table::{
    lance_create_namespace_fts_search_stream, lance_create_namespace_vector_search_stream,
    LanceNamespaceFtsSearchOptions, LanceNamespaceSearchConfig, LanceNamespaceVectorSearchOptions,
};
use super::scan::{
    lance_create_dataset_sample_stream_ir, lance_create_dataset_stream_ir,
    lance_create_fragment_stream_ir, lance_explain_dataset_scan_ir, DatasetScanOptions,
    ScanReadahead,
};
use super::schema_evolution::{
    lance_dataset_add_columns, lance_dataset_alter_columns_cast,
    lance_dataset_alter_columns_rename, lance_dataset_alter_columns_set_nullable,
    lance_dataset_cleanup_old_versions_with_options, lance_dataset_compact_files_with_options,
    lance_dataset_drop_columns, lance_dataset_update_field_metadata,
    lance_dataset_update_table_metadata,
};
use super::search::{
    lance_create_fts_stream_ir, lance_create_hybrid_stream_ir, lance_get_fts_index_name,
    lance_get_fts_schema, lance_get_hybrid_schema,
};
use super::session::{
    lance_close_session, lance_create_session, lance_session_get_stats, LanceSessionStats,
};
use super::stream::{lance_close_stream, lance_stream_next};
use super::test_support::{
    assert_last_error, assert_last_error_is, assert_schema_fields, close_dataset,
    equality_filter_ir, last_error_message, open_dataset_over_a_deleted_store, take_last_error,
    take_string, temp_dir, write_id_tag_dataset, write_json_metadata_dataset,
    write_numbered_rows_dataset, FIELD_METADATA_KEY, FIELD_METADATA_VALUE, SCHEMA_METADATA_KEY,
    SCHEMA_METADATA_VALUE,
};
use super::types::{DatasetHandle, SchemaHandle};
use super::update::{
    collect_fields_for_preserving_frag_bitmap,
    lance_overwrite_update_transaction_with_irs_and_storage_options,
};
use super::util::{
    commit_dataset_error, dataset_error_code, options_json_text, parse_options_json, runtime_error,
    to_c_pointer_with_len_tracked, FfiError, ListProducer, OwnedList,
};

use super::write::{
    lance_close_writer, lance_free_transaction, lance_open_uncommitted_writer_with_storage_options,
    lance_open_writer_with_storage_options, lance_writer_finish, lance_writer_finish_uncommitted,
    lance_writer_write_batch,
};

fn assert_no_last_error() {
    assert_eq!(lance_last_error_code(), 0, "unexpected last error");
}

fn assert_capacity_mismatch(len: usize, capacity: usize) {
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    let message = lance_last_error_message();
    assert!(!message.is_null(), "missing last error message");
    let text = unsafe { CStr::from_ptr(message) }
        .to_str()
        .expect("utf8")
        .to_string();
    unsafe { lance_free_string(message) };
    assert!(
        text.contains(&format!(
            "list length {len} does not match the {capacity} items its producer recorded"
        )),
        "unexpected message: {text}"
    );
    assert!(text.contains("released"), "unexpected message: {text}");
    assert!(
        text.contains("lance_free_") || text.contains("lance list"),
        "unexpected message: {text}"
    );
}

fn exported_fragment_ids(count: usize) -> (*mut u64, usize) {
    let mut len = 0usize;
    let ptr = to_c_pointer_with_len_tracked(
        &raw mut len,
        "dataset fragments",
        ListProducer::new("lance_free_fragment_list"),
        || Ok((0..count as u64).collect::<Vec<u64>>()),
        OwnedList::new,
    );
    (ptr, len)
}

fn exported_fragment_stats(count: usize) -> (*mut LanceFragmentStats, usize) {
    let mut len = 0usize;
    let ptr = to_c_pointer_with_len_tracked(
        &raw mut len,
        "fragment stats",
        ListProducer::new("lance_free_fragment_stats_list"),
        || {
            Ok((0..count)
                .map(|index| fragment_stats(index as u64))
                .collect())
        },
        OwnedList::new,
    );
    (ptr, len)
}

fn exported_named_field_stats(count: usize) -> (*mut LanceNamedFieldStats, usize) {
    let mut len = 0usize;
    let ptr = to_c_pointer_with_len_tracked(
        &raw mut len,
        "named field stats",
        ListProducer::new("lance_free_named_field_stats_list"),
        || {
            Ok((0..count)
                .map(|index| {
                    (
                        CString::new(format!("column_{index}")).expect("utf8"),
                        index as u64,
                    )
                })
                .collect::<Vec<(CString, u64)>>())
        },
        |items| {
            OwnedList::new(
                items
                    .into_iter()
                    .map(|(name, bytes_on_disk)| LanceNamedFieldStats {
                        name: name.into_raw(),
                        bytes_on_disk,
                    })
                    .collect(),
            )
        },
    );
    (ptr, len)
}

fn exported_indexed_columns(count: usize) -> (*mut *mut c_char, usize) {
    let mut len = 0usize;
    let ptr = to_c_pointer_with_len_tracked(
        &raw mut len,
        "indexed columns",
        ListProducer::new("lance_free_scalar_indexed_columns"),
        || {
            Ok((0..count)
                .map(|index| CString::new(format!("column_{index}")).expect("utf8"))
                .collect::<Vec<CString>>())
        },
        |columns| OwnedList::new(columns.into_iter().map(CString::into_raw).collect()),
    );
    (ptr, len)
}

fn fragment_stats(fragment_id: u64) -> LanceFragmentStats {
    LanceFragmentStats {
        fragment_id,
        num_rows: 1,
        disk_bytes: 8,
        disk_bytes_complete: 1,
    }
}

fn assert_out_array_is_default(array: &FFI_ArrowArray) {
    assert_eq!(array.length, 0);
    assert_eq!(array.n_buffers, 0);
    assert!(array.private_data.is_null());
    assert!(array.release.is_none());
}

fn assert_out_schema_is_default(schema: &FFI_ArrowSchema) {
    assert!(schema.format.is_null());
    assert!(schema.private_data.is_null());
    assert!(schema.release.is_none());
}

const MISALIGNED_ARRAY_SLOTS: usize = 8;

fn store_misaligned_arrow_array(
    slots: &mut [u128; MISALIGNED_ARRAY_SLOTS],
    array: FFI_ArrowArray,
) -> *mut c_void {
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "the fixture is deliberately misaligned so the FFI entry points can be shown to \
                  reject a misaligned array; the reads/writes below go through read_unaligned / \
                  write_unaligned"
    )]
    let pointer = unsafe { slots.as_mut_ptr().cast::<u8>().add(1) }.cast::<FFI_ArrowArray>();
    assert!(!(pointer as usize).is_multiple_of(std::mem::align_of::<FFI_ArrowArray>()));
    unsafe { ptr::write_unaligned(pointer, array) };
    pointer.cast::<c_void>()
}

fn stored_misaligned_arrow_array(slots: &[u128; MISALIGNED_ARRAY_SLOTS]) -> FFI_ArrowArray {
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "same deliberately misaligned fixture; the read goes through read_unaligned"
    )]
    let pointer = unsafe { slots.as_ptr().cast::<u8>().add(1) }.cast::<FFI_ArrowArray>();
    unsafe { ptr::read_unaligned(pointer) }
}

fn free_stored_arrow_array(array: FFI_ArrowArray) {
    let _ = unsafe { arrow_array::ffi::from_ffi_and_data_type(array, DataType::Int64) }.unwrap();
}

fn invalid_utf8() -> CString {
    CString::new(vec![0xffu8]).unwrap()
}

fn schema_handle_to_arrow(schema: *mut c_void) -> Arc<Schema> {
    let mut out_schema = FFI_ArrowSchema::empty();
    let rc = unsafe { lance_schema_to_arrow(schema, &raw mut out_schema) };
    assert_eq!(rc, 0, "{}", last_error_message());
    Arc::new(Schema::try_from(&out_schema).unwrap())
}

#[derive(Debug, Default, Deserialize, Serialize)]
#[serde(default, deny_unknown_fields)]
struct OptionsJsonProbe {
    count: u64,
}

#[test]
fn options_json_text_treats_null_and_blank_as_absent() {
    assert_eq!(unsafe { options_json_text(ptr::null()) }.unwrap(), None);

    let blank = CString::new(" \t\n").unwrap();
    assert_eq!(unsafe { options_json_text(blank.as_ptr()) }.unwrap(), None);

    let text = CString::new("{\"count\":3}").unwrap();
    assert_eq!(
        unsafe { options_json_text(text.as_ptr()) }.unwrap(),
        Some("{\"count\":3}")
    );
}

#[test]
fn options_json_text_rejects_invalid_utf8_with_utf8_code() {
    let text = invalid_utf8();
    let err = unsafe { options_json_text(text.as_ptr()) }.unwrap_err();
    let expected = unsafe { CStr::from_ptr(text.as_ptr()) }
        .to_str()
        .unwrap_err();

    assert_eq!(err.code as i32, ErrorCode::Utf8 as i32);
    assert_eq!(err.message, format!("options_json utf8: {expected}"));
}

#[test]
fn parse_options_json_returns_type_default_when_absent_or_blank() {
    let absent = unsafe { parse_options_json::<OptionsJsonProbe>(ptr::null(), "probe") }.unwrap();
    assert_eq!(absent.count, 0);

    let blank = CString::new("  ").unwrap();
    let blank_default =
        unsafe { parse_options_json::<OptionsJsonProbe>(blank.as_ptr(), "probe") }.unwrap();
    assert_eq!(blank_default.count, 0);

    let text = CString::new("{\"count\":3}").unwrap();
    let parsed = unsafe { parse_options_json::<OptionsJsonProbe>(text.as_ptr(), "probe") }.unwrap();
    assert_eq!(parsed.count, 3);
}

#[test]
fn parse_options_json_rejects_malformed_json_with_invalid_argument() {
    let text = CString::new("{\"count\":").unwrap();
    let err =
        unsafe { parse_options_json::<OptionsJsonProbe>(text.as_ptr(), "probe") }.unwrap_err();
    let expected = serde_json::from_str::<OptionsJsonProbe>("{\"count\":").unwrap_err();

    assert_eq!(err.code as i32, ErrorCode::InvalidArgument as i32);
    assert_eq!(err.message, format!("probe options_json parse: {expected}"));
}

#[test]
fn init_string_out_clears_non_null_out_pointer() {
    let mut out: *mut c_char = std::ptr::NonNull::<c_char>::dangling().as_ptr();

    unsafe { init_string_out(&raw mut out) }.unwrap();
    assert!(out.is_null());

    unsafe { init_string_out(ptr::null_mut()) }.unwrap();
}

fn misaligned_string_out(storage: &mut [u8; 16]) -> *mut *mut c_char {
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "the fixture is deliberately misaligned so init_string_out can be shown to \
                  reject it; align the cast and the test would stop testing alignment"
    )]
    let misaligned = unsafe { storage.as_mut_ptr().add(1) }.cast::<*mut c_char>();
    misaligned
}

#[test]
fn init_string_out_rejects_a_misaligned_out_pointer() {
    let mut storage = [0u8; 16];

    let err = unsafe { init_string_out(misaligned_string_out(&mut storage)) }.unwrap_err();

    assert_eq!(err.code as i32, ErrorCode::InvalidArgument as i32);
    assert!(
        err.message.starts_with("string out pointer "),
        "{}",
        err.message
    );
    assert!(
        err.message.ends_with(" is not aligned to 8 bytes"),
        "{}",
        err.message
    );
}

#[test]
fn metrics_entry_points_reject_a_misaligned_out_metrics_json() {
    let mut storage = [0u8; 16];

    clear_last_error();
    let compact = unsafe {
        lance_dataset_compact_files_with_options(
            ptr::null_mut(),
            ptr::null(),
            misaligned_string_out(&mut storage),
        )
    };
    let compact_code = lance_last_error_code();
    let compact_message = last_error_message();
    assert_eq!(compact, -1);
    assert_eq!(compact_code, ErrorCode::InvalidArgument as i32);
    assert!(
        compact_message.ends_with(" is not aligned to 8 bytes"),
        "{}",
        compact_message
    );

    clear_last_error();
    let cleanup = unsafe {
        lance_dataset_cleanup_old_versions_with_options(
            ptr::null_mut(),
            ptr::null(),
            misaligned_string_out(&mut storage),
        )
    };
    let cleanup_code = lance_last_error_code();
    let cleanup_message = last_error_message();
    assert_eq!(cleanup, -1);
    assert_eq!(cleanup_code, ErrorCode::InvalidArgument as i32);
    assert!(
        cleanup_message.ends_with(" is not aligned to 8 bytes"),
        "{}",
        cleanup_message
    );

    clear_last_error();
    let index_name = CString::new("idx").unwrap();
    let optimize = unsafe {
        lance_dataset_optimize_index_with_options(
            ptr::null_mut(),
            index_name.as_ptr(),
            ptr::null(),
            misaligned_string_out(&mut storage),
        )
    };
    let optimize_code = lance_last_error_code();
    let optimize_message = last_error_message();
    assert_eq!(optimize, -1);
    assert_eq!(optimize_code, ErrorCode::InvalidArgument as i32);
    assert!(
        optimize_message.ends_with(" is not aligned to 8 bytes"),
        "{}",
        optimize_message
    );
}

#[test]
fn write_metrics_json_skips_null_out_pointer_and_writes_payload() {
    let probe = OptionsJsonProbe { count: 3 };

    assert!(write_metrics_json(
        &probe,
        ptr::null_mut(),
        "probe metrics_json",
        ErrorCode::Runtime
    )
    .is_ok());

    let mut out: *mut c_char = ptr::null_mut();
    write_metrics_json(
        &probe,
        &raw mut out,
        "probe metrics_json",
        ErrorCode::Runtime,
    )
    .unwrap();
    assert!(!out.is_null());
    let payload = unsafe { CStr::from_ptr(out) }
        .to_string_lossy()
        .into_owned();
    unsafe { lance_free_string(out) };

    assert_eq!(payload, "{\"count\":3}");
}

#[test]
fn dataset_count_rows_rejects_null_handle() {
    clear_last_error();
    let rows = unsafe { lance_dataset_count_rows(ptr::null_mut()) };

    assert_eq!(rows, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn dataset_version_rejects_null_handle() {
    clear_last_error();
    let version = unsafe { lance_dataset_version(ptr::null_mut()) };

    assert_eq!(version, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn get_schema_for_scan_rejects_null_handle() {
    clear_last_error();
    let schema = unsafe { lance_get_schema_for_scan(ptr::null_mut()) };

    assert!(schema.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn dataset_list_fragments_rejects_null_handle_with_zeroed_out_len() {
    clear_last_error();
    let mut len = 7usize;
    let ids = unsafe { lance_dataset_list_fragments(ptr::null_mut(), &raw mut len) };

    assert!(ids.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_create_index_rejects_null_handle() {
    clear_last_error();
    let index_name = CString::new("idx").unwrap();
    let columns = [CString::new("id").unwrap()];
    let column_ptrs = [columns[0].as_ptr()];
    let index_type = CString::new("BTREE").unwrap();
    let rc = unsafe {
        lance_dataset_create_index(
            ptr::null_mut(),
            index_name.as_ptr(),
            column_ptrs.as_ptr(),
            column_ptrs.len(),
            index_type.as_ptr(),
            ptr::null(),
            0,
            0,
        )
    };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

fn create_index_with_params(
    dataset: *mut c_void,
    index_type: &str,
    params_json: Option<&str>,
) -> i32 {
    let index_type = CString::new(index_type).unwrap();
    let columns = [CString::new("id").unwrap()];
    let column_ptrs = [columns[0].as_ptr()];
    let params_json = params_json.map(|json| CString::new(json).unwrap());
    unsafe {
        lance_dataset_create_index(
            dataset,
            ptr::null(),
            column_ptrs.as_ptr(),
            column_ptrs.len(),
            index_type.as_ptr(),
            params_json
                .as_ref()
                .map_or(ptr::null(), |params| params.as_ptr()),
            0,
            1,
        )
    }
}

fn scalar_index_params_dataset() -> (PathBuf, *mut c_void) {
    write_id_tag_dataset(
        "hyleon-ffi-scalar-index-params",
        &[1, 2, 3, 4],
        &["a", "b", "c", "d"],
        false,
    )
}

fn assert_scalar_index_params_rejected(
    index_type: &str,
    params_json: &str,
    message_fragments: &[&str],
) {
    let (dir, dataset) = scalar_index_params_dataset();
    clear_last_error();
    let rc = create_index_with_params(dataset, index_type, Some(params_json));

    assert_eq!(rc, -1, "{index_type} accepted params {params_json}");
    assert_last_error(ErrorCode::DatasetCreateIndex);
    let message = last_error_message();
    for fragment in message_fragments {
        assert!(
            message.contains(fragment),
            "{index_type} params {params_json}: {message}"
        );
    }

    close_dataset(dataset, &dir);
}

fn assert_scalar_index_params_accepted(index_type: &str, params_json: Option<&str>) {
    let (dir, dataset) = scalar_index_params_dataset();
    clear_last_error();
    let rc = create_index_with_params(dataset, index_type, params_json);

    assert_eq!(
        rc,
        0,
        "{index_type} rejected params {params_json:?}: {}",
        last_error_message()
    );
    assert_no_last_error();

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_create_index_rejects_unknown_btree_param() {
    assert_scalar_index_params_rejected(
        "BTREE",
        r#"{"zone_sizes":1024}"#,
        &["BTREE", "zone_sizes"],
    );
}

#[test]
fn dataset_create_index_rejects_unknown_bitmap_param() {
    assert_scalar_index_params_rejected("BITMAP", r#"{"shards":4}"#, &["BITMAP", "shards"]);
}

#[test]
fn dataset_create_index_rejects_unknown_zonemap_param() {
    assert_scalar_index_params_rejected(
        "ZONEMAP",
        r#"{"rows_per_zone_size":1024}"#,
        &["ZONEMAP", "rows_per_zone_size"],
    );
}

#[test]
fn dataset_create_index_rejects_misspelled_bloomfilter_param() {
    assert_scalar_index_params_rejected(
        "BLOOMFILTER",
        r#"{"number_of_items":1000,"probabilty":0.01}"#,
        &["BLOOMFILTER", "probabilty"],
    );
}

#[test]
fn dataset_create_index_rejects_ngram_params() {
    assert_scalar_index_params_rejected("NGRAM", r#"{"num_grams":3}"#, &["NGRAM", "num_grams"]);
}

#[test]
fn dataset_create_index_rejects_labellist_params() {
    assert_scalar_index_params_rejected(
        "LABELLIST",
        r#"{"label_column":"tag"}"#,
        &["LABELLIST", "label_column"],
    );
}

#[test]
fn dataset_create_index_rejects_non_object_params_json() {
    assert_scalar_index_params_rejected("BTREE", r#"["zone_size"]"#, &["BTREE", "JSON object"]);
}

#[test]
fn dataset_create_index_rejects_malformed_params_json() {
    assert_scalar_index_params_rejected("BITMAP", r#"{"shard_id":"#, &["BITMAP", "json"]);
}

#[test]
fn dataset_create_index_accepts_btree_params() {
    assert_scalar_index_params_accepted("BTREE", Some(r#"{"zone_size":1024}"#));
}

#[test]
fn dataset_create_index_accepts_bitmap_shard_id_and_defers_to_upstream() {
    let (dir, dataset) = scalar_index_params_dataset();
    clear_last_error();
    let rc = create_index_with_params(dataset, "BITMAP", Some(r#"{"shard_id":0}"#));
    let message = last_error_message();

    assert_eq!(rc, -1);
    assert!(
        !message.contains("scalar index param"),
        "shard_id was rejected by the key table: {message}"
    );

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_create_index_accepts_zonemap_params() {
    assert_scalar_index_params_accepted(
        "ZONEMAP",
        Some(r#"{"rows_per_zone":1024,"use_seeds":false}"#),
    );
}

#[test]
fn dataset_create_index_accepts_bloomfilter_params() {
    assert_scalar_index_params_accepted(
        "BLOOMFILTER",
        Some(r#"{"number_of_items":1000,"probability":0.01}"#),
    );
}

#[test]
fn dataset_create_index_accepts_raw_params_json_string() {
    assert_scalar_index_params_accepted(
        "ZONEMAP",
        Some(
            r#"{
  "rows_per_zone": 512
}"#,
        ),
    );
}

#[test]
fn index_list_schema_rejects_null_handle() {
    clear_last_error();
    let schema = unsafe { lance_get_index_list_schema(ptr::null_mut()) };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn index_list_stream_rejects_null_handle() {
    clear_last_error();
    let stream = unsafe { lance_create_index_list_stream(ptr::null_mut()) };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn merge_begin_zeroes_the_out_merge_handle_on_failure() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let mut merge_handle = 7usize as *mut c_void;
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };

    assert_eq!(rc, -1);
    assert!(merge_handle.is_null());
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn merge_finish_uncommitted_rejects_null_handle() {
    clear_last_error();
    let mut transaction: *mut c_void = ptr::null_mut();
    let rc = unsafe { lance_merge_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn merge_finish_uncommitted_zeroes_the_out_transaction_on_failure() {
    clear_last_error();
    let mut transaction = 7usize as *mut c_void;
    let rc = unsafe { lance_merge_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
}

#[test]
fn writer_write_batch_rejects_null_handles() {
    clear_last_error();
    let rc = unsafe { lance_writer_write_batch(ptr::null_mut(), ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn writer_finish_uncommitted_zeroes_the_out_transaction_on_failure() {
    clear_last_error();
    let mut transaction = 7usize as *mut c_void;
    let rc = unsafe { lance_writer_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "writer is null");
}

#[test]
fn open_dataset_in_dir_namespace_rejects_null_root() {
    clear_last_error();
    let table = CString::new("events").unwrap();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_dir_namespace(
            ptr::null(),
            table.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn stream_next_rejects_null_stream() {
    clear_last_error();
    let mut batch: *mut c_void = ptr::null_mut();
    let rc = unsafe { lance_stream_next(ptr::null_mut(), &raw mut batch) };

    assert_eq!(rc, -1);
    assert!(batch.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn stream_next_zeroes_the_out_batch_on_failure() {
    clear_last_error();
    let mut batch = 7usize as *mut c_void;
    let rc = unsafe { lance_stream_next(ptr::null_mut(), &raw mut batch) };

    assert_eq!(rc, -1);
    assert!(batch.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn session_get_stats_rejects_null_session() {
    clear_last_error();
    let mut stats = LanceSessionStats::default();
    let rc = unsafe { lance_session_get_stats(ptr::null_mut(), &raw mut stats) };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn session_get_stats_rejects_null_out_stats() {
    clear_last_error();
    let rc = unsafe { lance_session_get_stats(ptr::null_mut(), ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_stats is null");
}

#[test]
fn session_get_stats_zeroes_the_out_stats_on_failure() {
    clear_last_error();
    let mut stats = LanceSessionStats {
        size_bytes: 7,
        approx_num_items: 9,
    };
    let rc = unsafe { lance_session_get_stats(ptr::null_mut(), &raw mut stats) };

    assert_eq!(rc, -1);
    assert_eq!(stats.size_bytes, 0);
    assert_eq!(stats.approx_num_items, 0);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn close_session_releases_a_live_session() {
    let session = unsafe { lance_create_session(0, 0) };
    assert!(!session.is_null(), "{}", last_error_message());
    assert_no_last_error();

    clear_last_error();
    unsafe { lance_close_session(session) };

    assert_no_last_error();
}

#[test]
fn dataset_list_fragments_rejects_null_out_len() {
    clear_last_error();
    let ids = unsafe { lance_dataset_list_fragments(ptr::null_mut(), ptr::null_mut()) };

    assert!(ids.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
}

#[test]
fn dataset_list_fragment_stats_rejects_null_out_len() {
    clear_last_error();
    let stats = unsafe { lance_dataset_list_fragment_stats(ptr::null_mut(), ptr::null_mut()) };

    assert!(stats.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
}

#[test]
fn dataset_list_fragment_stats_rejects_null_dataset_with_zeroed_out_len() {
    clear_last_error();
    let mut len = 7usize;
    let stats = unsafe { lance_dataset_list_fragment_stats(ptr::null_mut(), &raw mut len) };

    assert!(stats.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_list_named_field_stats_rejects_null_out_len() {
    clear_last_error();
    let stats = unsafe { lance_dataset_list_named_field_stats(ptr::null_mut(), ptr::null_mut()) };

    assert!(stats.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
}

#[test]
fn dataset_list_named_field_stats_rejects_null_out_len_with_a_live_dataset() {
    let (dir, dataset) = write_failure_dataset("named-field-stats-null-out-len");

    clear_last_error();
    let stats = unsafe { lance_dataset_list_named_field_stats(dataset, ptr::null_mut()) };

    assert!(stats.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
    close_dataset(dataset, dir);
}

#[test]
fn dataset_list_scalar_indexed_columns_rejects_null_out_len() {
    clear_last_error();
    let columns =
        unsafe { lance_dataset_list_scalar_indexed_columns(ptr::null_mut(), ptr::null_mut()) };

    assert!(columns.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
}

#[test]
fn dataset_list_scalar_indexed_columns_rejects_null_out_len_with_a_live_dataset() {
    let (dir, dataset) = write_failure_dataset("scalar-indexed-columns-null-out-len");

    clear_last_error();
    let columns = unsafe { lance_dataset_list_scalar_indexed_columns(dataset, ptr::null_mut()) };

    assert!(columns.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len is null");
    close_dataset(dataset, dir);
}

#[test]
fn dataset_list_named_field_stats_returns_the_field_names() {
    let (dir, dataset) = write_failure_dataset("named-field-stats-round-trip");
    let mut len = 0usize;

    clear_last_error();
    let stats = unsafe { lance_dataset_list_named_field_stats(dataset, &raw mut len) };

    assert!(!stats.is_null());
    assert_eq!(len, 2);
    assert_no_last_error();
    let names: Vec<String> = unsafe { std::slice::from_raw_parts(stats, len) }
        .iter()
        .map(|item| {
            unsafe { CStr::from_ptr(item.name) }
                .to_string_lossy()
                .into_owned()
        })
        .collect();
    assert_eq!(names, vec!["id".to_string(), "tag".to_string()]);
    unsafe { lance_free_named_field_stats_list(stats, len) };
    close_dataset(dataset, dir);
}

#[test]
fn dataset_list_scalar_indexed_columns_rejects_null_dataset_with_zeroed_out_len() {
    clear_last_error();
    let mut len = 7usize;
    let columns =
        unsafe { lance_dataset_list_scalar_indexed_columns(ptr::null_mut(), &raw mut len) };

    assert!(columns.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_list_named_field_stats_zeroes_out_len_when_the_list_fails() {
    clear_last_error();
    let mut len = 7usize;
    let stats = unsafe { lance_dataset_list_named_field_stats(ptr::null_mut(), &raw mut len) };

    assert!(stats.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn object_store_read_bytes_zeroes_out_len_when_the_build_fails() {
    clear_last_error();
    let mut len = 7usize;
    let data = unsafe {
        lance_object_store_read_bytes(ptr::null(), ptr::null(), ptr::null(), 0, &raw mut len)
    };

    assert!(data.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "uri is null");
}

#[test]
fn object_store_read_range_zeroes_out_len_when_the_build_fails() {
    clear_last_error();
    let mut len = 7usize;
    let data = unsafe {
        lance_object_store_read_range(ptr::null(), 0, 0, ptr::null(), ptr::null(), 0, &raw mut len)
    };

    assert!(data.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "uri is null");
}

#[test]
fn dataset_list_scalar_indexed_columns_keeps_an_empty_list() {
    let (dir, dataset) = write_failure_dataset("scalar-indexed-columns-empty");
    let mut len = usize::MAX;

    clear_last_error();
    let columns = unsafe { lance_dataset_list_scalar_indexed_columns(dataset, &raw mut len) };

    assert!(!columns.is_null());
    assert_eq!(len, 0);
    assert_no_last_error();
    unsafe { lance_free_scalar_indexed_columns(columns, len) };
    close_dataset(dataset, dir);
}

#[test]
fn schema_to_arrow_rejects_null_out_schema() {
    clear_last_error();
    let rc = unsafe { lance_schema_to_arrow(ptr::null_mut(), ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn schema_to_arrow_rejects_null_schema() {
    clear_last_error();
    let mut out_schema = FFI_ArrowSchema::empty();
    let rc = unsafe { lance_schema_to_arrow(ptr::null_mut(), &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn schema_to_arrow_zeroes_the_out_schema_on_failure() {
    clear_last_error();
    let mut out_schema = FFI_ArrowSchema::try_from(&DataType::Int32).unwrap();
    let rc = unsafe { lance_schema_to_arrow(ptr::null_mut(), &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_out_schema_is_default(&out_schema);
    assert_last_error_is(ErrorCode::InvalidArgument, "schema is null");
}

#[test]
fn stream_next_rejects_null_out_batch() {
    clear_last_error();
    let rc = unsafe { lance_stream_next(ptr::null_mut(), ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn merge_begin_rejects_null_out_handle() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            ptr::null_mut(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn delete_transaction_rejects_null_out_transaction_and_zeroes_the_out_deleted_rows() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let mut deleted_rows = 7i64;
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null_mut(),
            ptr::null_mut(),
            &raw mut deleted_rows,
        )
    };

    assert_eq!(rc, -1);
    assert_eq!(deleted_rows, 0);
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn delete_transaction_zeroes_the_out_outputs_on_failure() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let mut transaction = 7usize as *mut c_void;
    let mut deleted_rows = 7i64;
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut deleted_rows,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(deleted_rows, 0);
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn object_store_size_rejects_null_out_size() {
    clear_last_error();
    let uri = CString::new("file:///hyleon-missing-object").unwrap();
    let rc = unsafe {
        lance_object_store_size(uri.as_ptr(), ptr::null(), ptr::null(), 0, ptr::null_mut())
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_size is null");
}

#[test]
fn object_store_size_zeroes_the_out_size_when_the_object_is_missing() {
    clear_last_error();
    let uri = CString::new("file:///hyleon-missing-object").unwrap();
    let mut size = 7u64;
    let rc = unsafe {
        lance_object_store_size(uri.as_ptr(), ptr::null(), ptr::null(), 0, &raw mut size)
    };

    assert_eq!(rc, -1);
    assert_eq!(size, 0);
    assert_last_error(ErrorCode::LocationStore);
}

#[test]
fn object_store_read_bytes_rejects_null_out_len() {
    clear_last_error();
    let uri = CString::new("file:///hyleon-missing-object").unwrap();
    let bytes = unsafe {
        lance_object_store_read_bytes(uri.as_ptr(), ptr::null(), ptr::null(), 0, ptr::null_mut())
    };

    assert!(bytes.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn object_store_read_range_rejects_null_out_len() {
    clear_last_error();
    let uri = CString::new("file:///hyleon-missing-object").unwrap();
    let bytes = unsafe {
        lance_object_store_read_range(
            uri.as_ptr(),
            0,
            0,
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
        )
    };

    assert!(bytes.is_null());
    assert_last_error(ErrorCode::InvalidArgument);
}

#[test]
fn open_dataset_rejects_invalid_utf8_path() {
    clear_last_error();
    let path = invalid_utf8();
    let dataset = unsafe { lance_open_dataset(path.as_ptr()) };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn open_dataset_with_storage_options_rejects_invalid_utf8_path() {
    clear_last_error();
    let path = invalid_utf8();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options(path.as_ptr(), ptr::null(), ptr::null(), 0)
    };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn open_dataset_with_storage_options_rejects_invalid_utf8_option_key() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let keys = [invalid_utf8()];
    let values = [CString::new("value").unwrap()];
    let key_ptrs = [keys[0].as_ptr()];
    let value_ptrs = [values[0].as_ptr()];
    let dataset = unsafe {
        lance_open_dataset_with_storage_options(
            path.as_ptr(),
            key_ptrs.as_ptr(),
            value_ptrs.as_ptr(),
            key_ptrs.len(),
        )
    };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn open_dataset_in_dir_namespace_rejects_invalid_utf8_root() {
    clear_last_error();
    let root = invalid_utf8();
    let table = CString::new("events").unwrap();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_dir_namespace(
            root.as_ptr(),
            table.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn object_store_size_rejects_invalid_utf8_uri() {
    clear_last_error();
    let uri = invalid_utf8();
    let mut size = 7u64;
    let rc = unsafe {
        lance_object_store_size(uri.as_ptr(), ptr::null(), ptr::null(), 0, &raw mut size)
    };

    assert_eq!(rc, -1);
    assert_eq!(size, 0);
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn object_store_read_bytes_rejects_invalid_utf8_uri() {
    clear_last_error();
    let uri = invalid_utf8();
    let mut len = 7usize;
    let bytes = unsafe {
        lance_object_store_read_bytes(uri.as_ptr(), ptr::null(), ptr::null(), 0, &raw mut len)
    };

    assert!(bytes.is_null());
    assert_eq!(len, 0);
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn dataset_stream_reports_filter_ir_rejected_on_a_truncated_magic() {
    let (dir, dataset) =
        write_numbered_rows_dataset("hyleon-ffi-filter-ir-rejected-magic", 4, false);
    let filter_ir = b"LFT";

    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_stream_ir(
            dataset,
            ptr::null(),
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            ptr::null(),
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::FilterIrRejected);
    let message = last_error_message();
    assert!(
        message.contains("is too short"),
        "unexpected message: {message}"
    );
    assert!(
        !message.contains("LanceError"),
        "unexpected message: {message}"
    );
    close_dataset(dataset, dir);
}

#[test]
fn dataset_stream_reports_filter_ir_rejected_on_a_truncated_payload() {
    let (dir, dataset) =
        write_numbered_rows_dataset("hyleon-ffi-filter-ir-rejected-payload", 4, false);
    let filter_ir = b"LFT1\x02";

    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_stream_ir(
            dataset,
            ptr::null(),
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            ptr::null(),
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::FilterIrRejected);
    close_dataset(dataset, dir);
}

#[test]
fn fragment_stream_reports_filter_ir_rejected_on_a_truncated_magic() {
    let (dir, dataset) =
        write_numbered_rows_dataset("hyleon-ffi-filter-ir-rejected-fragment", 4, false);
    let filter_ir = b"LFT";

    clear_last_error();
    let stream = unsafe {
        lance_create_fragment_stream_ir(
            dataset,
            0,
            ptr::null(),
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            ptr::null(),
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::FilterIrRejected);
    close_dataset(dataset, dir);
}

#[test]
fn filter_ir_rejects_truncated_magic() {
    assert!(parse_filter_ir(b"LFT").is_err());
}

#[test]
fn filter_ir_rejects_truncated_literal_payload() {
    let valid = b"LFT1\x02\x00";
    assert!(parse_filter_ir(valid).is_ok());

    let truncated = &valid[..valid.len() - 1];
    let err = parse_filter_ir(truncated).unwrap_err();
    assert!(err.to_string().contains("EOF"), "unexpected error: {err}");
}

#[test]
fn expr_ir_rejects_truncated_magic() {
    assert!(parse_expr_ir(b"LUE", None).is_err());
}

#[test]
fn expr_ir_rejects_truncated_literal_payload() {
    let valid = b"LUE1\x02\x00";
    assert!(parse_expr_ir(valid, None).is_ok());

    let truncated = &valid[..valid.len() - 1];
    let err = parse_expr_ir(truncated, None).unwrap_err();
    assert!(err.contains("EOF"), "unexpected error: {err}");
}

#[test]
fn delete_transaction_rejects_truncated_filter_ir() {
    clear_last_error();
    let path = CString::new("file:///hyleon-missing-table").unwrap();
    let filter_ir = b"LFT1\x02";
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut deleted_rows = 7i64;
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut deleted_rows,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(deleted_rows, 0);
    assert_last_error(ErrorCode::FilterIrRejected);
}

#[test]
fn free_transaction_accepts_null() {
    clear_last_error();
    unsafe { lance_free_transaction(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn free_fragment_list_accepts_null() {
    clear_last_error();
    unsafe {
        lance_free_fragment_list(ptr::null_mut(), 0);
        lance_free_fragment_list(ptr::null_mut(), 3);
    }

    assert_no_last_error();
}

#[test]
fn free_fragment_stats_list_accepts_null() {
    clear_last_error();
    unsafe {
        lance_free_fragment_stats_list(ptr::null_mut(), 0);
        lance_free_fragment_stats_list(ptr::null_mut(), 3);
    }

    assert_no_last_error();
}

#[test]
fn free_named_field_stats_list_accepts_null() {
    clear_last_error();
    unsafe {
        lance_free_named_field_stats_list(ptr::null_mut(), 0);
        lance_free_named_field_stats_list(ptr::null_mut(), 3);
    }

    assert_no_last_error();
}

#[test]
fn free_fragment_list_accepts_an_empty_list() {
    let mut capacity = usize::MAX;
    let fragments = to_c_pointer_with_len_tracked(
        &raw mut capacity,
        "dataset fragments",
        ListProducer::new("lance_free_fragment_list"),
        || Ok(Vec::<u64>::new()),
        OwnedList::new,
    );

    assert!(!fragments.is_null());
    assert_eq!(capacity, 0);
    clear_last_error();
    unsafe { lance_free_fragment_list(fragments, capacity) };
    assert_no_last_error();
}

#[test]
fn free_fragment_list_reports_a_len_below_the_capacity() {
    let (fragments, capacity) = exported_fragment_ids(3);
    clear_last_error();
    unsafe { lance_free_fragment_list(fragments, capacity - 1) };

    assert_capacity_mismatch(capacity - 1, capacity);
}

#[test]
fn free_fragment_list_reports_a_len_above_the_capacity() {
    let (fragments, capacity) = exported_fragment_ids(3);
    clear_last_error();
    unsafe { lance_free_fragment_list(fragments, capacity + 1) };

    assert_capacity_mismatch(capacity + 1, capacity);
}

#[test]
fn free_fragment_stats_list_reports_a_len_below_the_capacity() {
    let (stats, capacity) = exported_fragment_stats(3);
    clear_last_error();
    unsafe { lance_free_fragment_stats_list(stats, capacity - 1) };

    assert_capacity_mismatch(capacity - 1, capacity);
}

#[test]
fn free_fragment_stats_list_reports_a_len_above_the_capacity() {
    let (stats, capacity) = exported_fragment_stats(3);
    clear_last_error();
    unsafe { lance_free_fragment_stats_list(stats, capacity + 1) };

    assert_capacity_mismatch(capacity + 1, capacity);
}

#[test]
fn free_named_field_stats_list_reports_a_len_below_the_capacity() {
    let (stats, capacity) = exported_named_field_stats(3);
    clear_last_error();
    unsafe { lance_free_named_field_stats_list(stats, capacity - 1) };

    assert_capacity_mismatch(capacity - 1, capacity);
}

#[test]
fn free_named_field_stats_list_reports_a_len_above_the_capacity() {
    let (stats, capacity) = exported_named_field_stats(3);
    clear_last_error();
    unsafe { lance_free_named_field_stats_list(stats, capacity + 1) };

    assert_capacity_mismatch(capacity + 1, capacity);
}

#[test]
fn free_scalar_indexed_columns_reports_a_len_below_the_capacity() {
    let (columns, capacity) = exported_indexed_columns(3);
    clear_last_error();
    unsafe { lance_free_scalar_indexed_columns(columns, capacity - 1) };

    assert_capacity_mismatch(capacity - 1, capacity);
}

#[test]
fn free_scalar_indexed_columns_reports_a_len_above_the_capacity() {
    let (columns, capacity) = exported_indexed_columns(3);
    clear_last_error();
    unsafe { lance_free_scalar_indexed_columns(columns, capacity + 1) };

    assert_capacity_mismatch(capacity + 1, capacity);
}

#[test]
fn free_named_field_stats_list_accepts_an_empty_list() {
    let mut len = usize::MAX;
    let stats = to_c_pointer_with_len_tracked(
        &raw mut len,
        "named field stats",
        ListProducer::new("lance_free_named_field_stats_list"),
        || Ok(Vec::<(CString, u64)>::new()),
        |items| {
            OwnedList::new(
                items
                    .into_iter()
                    .map(|(name, bytes_on_disk)| LanceNamedFieldStats {
                        name: name.into_raw(),
                        bytes_on_disk,
                    })
                    .collect(),
            )
        },
    );

    assert!(!stats.is_null());
    assert_eq!(len, 0);
    clear_last_error();
    unsafe { lance_free_named_field_stats_list(stats, len) };
    assert_no_last_error();
}

#[test]
fn free_scalar_indexed_columns_accepts_null() {
    clear_last_error();
    unsafe {
        lance_free_scalar_indexed_columns(ptr::null_mut(), 0);
        lance_free_scalar_indexed_columns(ptr::null_mut(), 3);
    }

    assert_no_last_error();
}

#[test]
fn free_scalar_indexed_columns_accepts_an_empty_list() {
    let mut len = usize::MAX;
    let columns = to_c_pointer_with_len_tracked(
        &raw mut len,
        "indexed columns",
        ListProducer::new("lance_free_scalar_indexed_columns"),
        || Ok(Vec::<CString>::new()),
        |items| OwnedList::new(items.into_iter().map(CString::into_raw).collect()),
    );

    assert!(!columns.is_null());
    assert_eq!(len, 0);
    clear_last_error();
    unsafe { lance_free_scalar_indexed_columns(columns, len) };
    assert_no_last_error();
}

#[test]
fn free_scalar_indexed_columns_releases_each_name() {
    let names = vec![CString::new("id").unwrap(), CString::new("tag").unwrap()];
    let mut len = 0usize;
    let columns = to_c_pointer_with_len_tracked(
        &raw mut len,
        "indexed columns",
        ListProducer::new("lance_free_scalar_indexed_columns"),
        || Ok(names),
        |names| OwnedList::new(names.into_iter().map(CString::into_raw).collect()),
    );

    assert!(!columns.is_null());
    assert_eq!(len, 2);
    clear_last_error();
    unsafe { lance_free_scalar_indexed_columns(columns, len) };
    assert_no_last_error();
}

#[test]
fn batch_to_arrow_rejects_null_out_array() {
    clear_last_error();
    let mut out_schema = FFI_ArrowSchema::empty();
    let rc = unsafe { lance_batch_to_arrow(ptr::null_mut(), ptr::null_mut(), &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_array/out_schema is null");
}

#[test]
fn batch_to_arrow_rejects_null_out_schema() {
    clear_last_error();
    let mut out_array = FFI_ArrowArray::empty();
    let rc = unsafe { lance_batch_to_arrow(ptr::null_mut(), &raw mut out_array, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_array/out_schema is null");
}

#[test]
fn batch_to_arrow_rejects_null_batch_without_writing_outputs() {
    clear_last_error();
    let mut out_array = FFI_ArrowArray::empty();
    let mut out_schema = FFI_ArrowSchema::empty();
    let rc =
        unsafe { lance_batch_to_arrow(ptr::null_mut(), &raw mut out_array, &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_eq!(out_array.length, 0);
    assert!(out_array.private_data.is_null());
    assert!(out_array.release.is_none());
    assert!(out_schema.private_data.is_null());
    assert!(out_schema.release.is_none());
    assert_last_error_is(ErrorCode::InvalidArgument, "batch is null");
}

#[test]
fn batch_to_arrow_zeroes_the_out_array_and_schema_on_failure() {
    clear_last_error();
    let data = Int64Array::from(vec![1i64, 2]).to_data();
    let mut out_array = FFI_ArrowArray::new(&data);
    let mut out_schema = FFI_ArrowSchema::try_from(&DataType::Int64).unwrap();
    let rc =
        unsafe { lance_batch_to_arrow(ptr::null_mut(), &raw mut out_array, &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_out_array_is_default(&out_array);
    assert_out_schema_is_default(&out_schema);
    assert_last_error_is(ErrorCode::InvalidArgument, "batch is null");
}

#[test]
fn overwrite_update_zeroes_the_out_outputs_on_failure() {
    clear_last_error();
    let mut transaction = 7usize as *mut c_void;
    let mut rows_updated = 7u64;
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(rows_updated, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn overwrite_update_rejects_null_out_transaction() {
    clear_last_error();
    let mut rows_updated = 7u64;
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            ptr::null_mut(),
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert_eq!(rows_updated, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_transaction is null");
}

#[test]
fn overwrite_update_rejects_null_out_rows_updated() {
    clear_last_error();
    let mut transaction: *mut c_void = ptr::null_mut();
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            ptr::null_mut(),
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "out_rows_updated is null");
}

#[test]
fn overwrite_update_reports_the_position_of_a_null_set_column() {
    let dir = temp_dir("hyleon-ffi-update-null-set-column");
    let path = CString::new(dir.to_string_lossy().to_string()).unwrap();
    let first = CString::new("tag").unwrap();
    let set_columns = [first.as_ptr(), ptr::null()];
    let set_expr_irs = [b"LFT1".as_ptr()];
    let set_expr_ir_lens = [4usize];

    clear_last_error();
    let mut transaction: *mut c_void = 7usize as *mut c_void;
    let mut rows_updated = 9u64;
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            set_columns.as_ptr(),
            set_expr_irs.as_ptr(),
            set_expr_ir_lens.as_ptr(),
            set_columns.len(),
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(rows_updated, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "set_columns[1] is null");
}

#[test]
fn overwrite_update_reports_the_position_of_an_invalid_utf8_set_column() {
    let dir = temp_dir("hyleon-ffi-update-bad-utf8-set-column");
    let path = CString::new(dir.to_string_lossy().to_string()).unwrap();
    let first = CString::new("tag").unwrap();
    let broken = invalid_utf8();
    let set_columns = [first.as_ptr(), broken.as_ptr()];
    let set_expr_irs = [b"LFT1".as_ptr()];
    let set_expr_ir_lens = [4usize];

    clear_last_error();
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut rows_updated = 0u64;
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            set_columns.as_ptr(),
            set_expr_irs.as_ptr(),
            set_expr_ir_lens.as_ptr(),
            set_columns.len(),
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(rows_updated, 0);
    assert_last_error_is(ErrorCode::Utf8, "set_columns[1] utf8: ");
}

fn nested_profile_schema() -> LanceSchema {
    let arrow_schema = Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new(
            "profile",
            DataType::Struct(
                vec![
                    Arc::new(Field::new("name", DataType::Utf8, true)),
                    Arc::new(Field::new(
                        "address",
                        DataType::Struct(
                            vec![Arc::new(Field::new("city", DataType::Utf8, true))].into(),
                        ),
                        true,
                    )),
                ]
                .into(),
            ),
            true,
        ),
    ]);
    LanceSchema::try_from(&arrow_schema).expect("nested lance schema")
}

#[test]
fn collect_fields_for_preserving_frag_bitmap_covers_child_field_ids() {
    let schema = nested_profile_schema();
    let profile = schema.field("profile").expect("profile field");
    let name = schema.field("profile.name").expect("name field");
    let address = schema.field("profile.address").expect("address field");
    let city = schema.field("profile.address.city").expect("city field");

    let field_ids =
        collect_fields_for_preserving_frag_bitmap(&schema, &["profile".to_string()]).unwrap();

    assert_eq!(
        field_ids,
        vec![
            u32::try_from(profile.id).unwrap(),
            u32::try_from(name.id).unwrap(),
            u32::try_from(address.id).unwrap(),
            u32::try_from(city.id).unwrap(),
        ]
    );
}

fn write_nested_profile_dataset(prefix: &str) -> (PathBuf, *mut c_void) {
    let address_fields: Fields = vec![Arc::new(Field::new("city", DataType::Utf8, true))].into();
    let profile_fields: Fields = vec![
        Arc::new(Field::new("name", DataType::Utf8, true)),
        Arc::new(Field::new(
            "address",
            DataType::Struct(address_fields.clone()),
            true,
        )),
    ]
    .into();
    let mut id_metadata = HashMap::new();
    id_metadata.insert(
        FIELD_METADATA_KEY.to_string(),
        FIELD_METADATA_VALUE.to_string(),
    );
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false).with_metadata(id_metadata),
        Field::new("profile", DataType::Struct(profile_fields.clone()), true),
    ]));
    let ids = Int64Array::from(vec![1i64, 2, 3, 4]);
    let names = StringArray::from(vec![Some("eric"), Some("chen"), Some("li"), Some("wang")]);
    let cities = StringArray::from(vec![
        Some("beijing"),
        Some("shanghai"),
        Some("shenzhen"),
        Some("hangzhou"),
    ]);
    let address = StructArray::new(address_fields, vec![Arc::new(cities) as ArrayRef], None);
    let profile = StructArray::new(
        profile_fields,
        vec![Arc::new(names) as ArrayRef, Arc::new(address) as ArrayRef],
        None,
    );
    let batch =
        RecordBatch::try_new(schema.clone(), vec![Arc::new(ids), Arc::new(profile)]).unwrap();
    let params = WriteParams {
        mode: WriteMode::Create,
        ..WriteParams::default()
    };
    let dir = temp_dir(prefix);
    let uri = dir.to_string_lossy().to_string();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    let dataset = runtime::block_on(Dataset::write(reader, &uri, Some(params)))
        .unwrap()
        .unwrap();
    let handle = Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>();
    (dir, handle)
}

#[test]
fn collect_fields_for_preserving_frag_bitmap_resolves_case_and_dotted_paths() {
    let schema = nested_profile_schema();
    let city = schema.field("profile.address.city").expect("city field");

    let field_ids =
        collect_fields_for_preserving_frag_bitmap(&schema, &["PROFILE.Address.CITY".to_string()])
            .unwrap();

    assert_eq!(field_ids, vec![u32::try_from(city.id).unwrap()]);

    let err = collect_fields_for_preserving_frag_bitmap(&schema, &["missing".to_string()])
        .expect_err("an unknown column must fail");
    assert!(matches!(err.code, ErrorCode::DatasetUpdateOverwrite));
    assert!(err.message.contains("column not found"), "{}", err.message);
    assert!(err.message.contains("missing"), "{}", err.message);
}

fn literal_string_expr_ir(value: &str) -> Vec<u8> {
    let mut ir = Vec::with_capacity(6 + value.len());
    ir.extend_from_slice(b"LUE1");
    ir.push(2);
    ir.push(6);
    push_len(&mut ir, value.len());
    ir.extend_from_slice(value.as_bytes());
    ir
}

#[test]
fn overwrite_update_rejects_columns_missing_from_the_dataset_schema() {
    let dir = temp_dir("update-unresolved-column");
    let uri = dir.to_string_lossy().to_string();
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("weird`name", DataType::Utf8, false),
    ]));
    let ids = Int64Array::from(vec![1i64, 2, 3]);
    let tags = StringArray::from(vec!["a", "b", "c"]);
    let batch = RecordBatch::try_new(schema.clone(), vec![Arc::new(ids), Arc::new(tags)]).unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    runtime::block_on(Dataset::write(reader, &uri, Some(WriteParams::default())))
        .unwrap()
        .unwrap();

    let path = CString::new(uri).unwrap();
    let column = CString::new("weird`name").unwrap();
    let value_ir = literal_string_expr_ir("updated");
    let columns = [column.as_ptr()];
    let expr_irs = [value_ir.as_ptr()];
    let expr_ir_lens = [value_ir.len()];
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut rows_updated = 0u64;

    clear_last_error();
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            columns.as_ptr(),
            expr_irs.as_ptr(),
            expr_ir_lens.as_ptr(),
            1,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert_eq!(rows_updated, 0);
    assert!(transaction.is_null());
    assert_eq!(
        lance_last_error_code(),
        ErrorCode::DatasetUpdateOverwrite as i32
    );
    let message = lance_last_error_message();
    assert!(!message.is_null(), "no last error message");
    let text = unsafe { CStr::from_ptr(message) }
        .to_string_lossy()
        .into_owned();
    unsafe { lance_free_string(message) };
    assert!(
        text.contains("lance_overwrite_update_transaction_with_irs_and_storage_options"),
        "unexpected message: {text}"
    );
    assert!(text.contains("weird`name"), "unexpected message: {text}");

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn overwrite_update_resolves_a_case_insensitive_set_column() {
    let (dir, dataset) =
        write_id_tag_dataset("update-case-insensitive", &[1, 2], &["a", "b"], false);
    let path = CString::new(dir.to_string_lossy().to_string()).unwrap();
    let column = CString::new("TAG").unwrap();
    let value_ir = literal_string_expr_ir("updated");
    let columns = [column.as_ptr()];
    let expr_irs = [value_ir.as_ptr()];
    let expr_ir_lens = [value_ir.len()];
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut rows_updated = 0u64;

    clear_last_error();
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            columns.as_ptr(),
            expr_irs.as_ptr(),
            expr_ir_lens.as_ptr(),
            1,
            1024 * 1024,
            1024,
            90 * 1024 * 1024 * 1024,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, 0, "{}", last_error_message());
    assert_eq!(rows_updated, 2);
    assert!(!transaction.is_null());
    unsafe { lance_free_transaction(transaction) };
    close_dataset(dataset, &dir);
}

#[test]
fn dataset_list_field_metadata_resolves_case_insensitive_and_nested_field_paths() {
    let (dir, dataset) = write_nested_profile_dataset("field-metadata-resolve");

    let case_variant = CString::new("ID").unwrap();
    clear_last_error();
    let rows = unsafe { lance_dataset_list_field_metadata(dataset, case_variant.as_ptr()) };
    assert!(!rows.is_null());
    let text = take_string(rows);
    assert!(text.contains(FIELD_METADATA_KEY), "unexpected rows: {text}");
    assert!(
        text.contains(FIELD_METADATA_VALUE),
        "unexpected rows: {text}"
    );

    let nested = CString::new("PROFILE.ADDRESS.CITY").unwrap();
    clear_last_error();
    let rows = unsafe { lance_dataset_list_field_metadata(dataset, nested.as_ptr()) };
    assert!(!rows.is_null());
    assert_eq!(take_string(rows), "");

    let missing = CString::new("missing").unwrap();
    clear_last_error();
    let rows = unsafe { lance_dataset_list_field_metadata(dataset, missing.as_ptr()) };
    assert!(rows.is_null());
    assert_last_error_is(
        ErrorCode::DatasetListKeyValues,
        "field_path not found: 'missing'",
    );

    close_dataset(dataset, &dir);
}

#[test]
fn get_knn_schema_rejects_empty_query_vector() {
    clear_last_error();
    let vector_column = CString::new("vector").unwrap();
    let schema = unsafe {
        lance_get_knn_schema(
            ptr::null_mut(),
            vector_column.as_ptr(),
            ptr::null(),
            0,
            1,
            0,
            0,
            0,
            0,
        )
    };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "query vector must be non-empty");
}

#[test]
fn get_knn_schema_rejects_invalid_utf8_vector_column() {
    clear_last_error();
    let vector_column = invalid_utf8();
    let query_values = [0.0f32];
    let schema = unsafe {
        lance_get_knn_schema(
            ptr::null_mut(),
            vector_column.as_ptr(),
            query_values.as_ptr(),
            1,
            1,
            0,
            0,
            0,
            0,
        )
    };

    assert!(schema.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn get_knn_schema_rejects_a_variable_length_vector_column() {
    let dir = temp_dir("knn-variable-vector");
    let uri = dir.to_string_lossy().to_string();
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new(
            "v",
            DataType::List(Arc::new(Field::new("item", DataType::Float64, true))),
            true,
        ),
    ]));
    let ids = Int64Array::from(vec![1i64]);
    let mut values = ListBuilder::new(Float64Builder::new());
    values.values().append_value(1.5);
    values.values().append_value(2.5);
    values.append(true);
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![Arc::new(ids), Arc::new(values.finish())],
    )
    .unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    runtime::block_on(Dataset::write(reader, &uri, Some(WriteParams::default())))
        .unwrap()
        .unwrap();

    let path = CString::new(uri).unwrap();
    let dataset = unsafe { lance_open_dataset(path.as_ptr()) };
    assert!(!dataset.is_null(), "dataset opens");
    let vector_column = CString::new("v").unwrap();
    let query_values = [0.0f32];
    clear_last_error();
    let knn_schema = unsafe {
        lance_get_knn_schema(
            dataset,
            vector_column.as_ptr(),
            query_values.as_ptr(),
            1,
            1,
            0,
            0,
            0,
            0,
        )
    };

    assert!(knn_schema.is_null());
    assert_eq!(lance_last_error_code(), ErrorCode::KnnSchema as i32);
    let message = lance_last_error_message();
    assert!(!message.is_null(), "no last error message");
    let text = unsafe { CStr::from_ptr(message) }
        .to_string_lossy()
        .into_owned();
    unsafe { lance_free_string(message) };
    unsafe { lance_close_dataset(dataset) };
    assert!(
        text.contains("variable-length list"),
        "unexpected message: {text}"
    );
    assert!(
        text.contains("FLOAT[512]"),
        "the message suggests a fixed-size declaration: {text}"
    );

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn get_knn_schema_resolves_a_case_insensitive_vector_column_and_rejects_an_unknown_one() {
    let dir = temp_dir("knn-case-insensitive");
    let uri = dir.to_string_lossy().to_string();
    let vector_field = Arc::new(Field::new("item", DataType::Float32, true));
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new(
            "vector",
            DataType::FixedSizeList(vector_field.clone(), 2),
            false,
        ),
    ]));
    let ids = Int64Array::from(vec![1i64, 2]);
    let values = Float32Array::from(vec![1.0f32, 2.0, 3.0, 4.0]);
    let vectors = FixedSizeListArray::new(vector_field, 2, Arc::new(values), None);
    let batch =
        RecordBatch::try_new(schema.clone(), vec![Arc::new(ids), Arc::new(vectors)]).unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    runtime::block_on(Dataset::write(reader, &uri, Some(WriteParams::default())))
        .unwrap()
        .unwrap();

    let path = CString::new(uri).unwrap();
    let dataset = unsafe { lance_open_dataset(path.as_ptr()) };
    assert!(!dataset.is_null(), "dataset opens");
    let query_values = [0.5f32, 0.5];

    let case_variant = CString::new("VECTOR").unwrap();
    clear_last_error();
    let knn_schema = unsafe {
        lance_get_knn_schema(
            dataset,
            case_variant.as_ptr(),
            query_values.as_ptr(),
            query_values.len(),
            1,
            0,
            0,
            0,
            0,
        )
    };
    assert!(!knn_schema.is_null(), "{}", last_error_message());
    unsafe { lance_free_schema(knn_schema) };

    let missing = CString::new("missing").unwrap();
    clear_last_error();
    let knn_schema = unsafe {
        lance_get_knn_schema(
            dataset,
            missing.as_ptr(),
            query_values.as_ptr(),
            query_values.len(),
            1,
            0,
            0,
            0,
            0,
        )
    };
    assert!(knn_schema.is_null());
    let (code, text) = take_last_error();
    assert_eq!(code, ErrorCode::KnnSchema as i32);
    assert!(
        text.contains("vector column not found: 'missing'"),
        "unexpected message: {text}"
    );
    assert!(!text.contains("panic:"), "unexpected message: {text}");
    unsafe { lance_close_dataset(dataset) };

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn create_knn_stream_ir_rejects_empty_query_vector() {
    clear_last_error();
    let vector_column = CString::new("vector").unwrap();
    let stream = unsafe {
        lance_create_knn_stream_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            ptr::null(),
            0,
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
        )
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "query vector must be non-empty");
}

#[test]
fn create_knn_stream_ir_rejects_invalid_utf8_vector_column() {
    clear_last_error();
    let vector_column = invalid_utf8();
    let query_values = [0.0f32];
    let stream = unsafe {
        lance_create_knn_stream_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            query_values.as_ptr(),
            1,
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn explain_knn_scan_ir_rejects_empty_query_vector() {
    clear_last_error();
    let vector_column = CString::new("vector").unwrap();
    let plan = unsafe {
        lance_explain_knn_scan_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            ptr::null(),
            0,
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
            0,
        )
    };

    assert!(plan.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "query vector must be non-empty");
}

#[test]
fn explain_knn_scan_ir_rejects_invalid_utf8_vector_column() {
    clear_last_error();
    let vector_column = invalid_utf8();
    let query_values = [0.0f32];
    let plan = unsafe {
        lance_explain_knn_scan_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            query_values.as_ptr(),
            1,
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
            0,
        )
    };

    assert!(plan.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn create_hybrid_stream_ir_rejects_empty_query_vector() {
    clear_last_error();
    let vector_column = CString::new("vector").unwrap();
    let text_column = CString::new("text").unwrap();
    let text_query = CString::new("query").unwrap();
    let stream = unsafe {
        lance_create_hybrid_stream_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            ptr::null(),
            0,
            text_column.as_ptr(),
            text_query.as_ptr(),
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
            0.5,
            1,
        )
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "query vector must be non-empty");
}

#[test]
fn create_hybrid_stream_ir_rejects_invalid_utf8_text_query() {
    clear_last_error();
    let vector_column = CString::new("vector").unwrap();
    let text_column = CString::new("text").unwrap();
    let text_query = invalid_utf8();
    let query_values = [0.0f32];
    let stream = unsafe {
        lance_create_hybrid_stream_ir(
            ptr::null_mut(),
            vector_column.as_ptr(),
            query_values.as_ptr(),
            1,
            text_column.as_ptr(),
            text_query.as_ptr(),
            1,
            0,
            0,
            ptr::null(),
            0,
            0,
            0,
            0.5,
            1,
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn create_hybrid_stream_ir_rejects_non_finite_and_out_of_range_alpha() {
    let vector_column = CString::new("vector").unwrap();
    let text_column = CString::new("text").unwrap();
    let text_query = CString::new("query").unwrap();
    let query_values = [0.0f32];
    for alpha in [f32::NAN, f32::INFINITY, f32::NEG_INFINITY, -1.0, 2.0] {
        clear_last_error();
        let stream = unsafe {
            lance_create_hybrid_stream_ir(
                ptr::null_mut(),
                vector_column.as_ptr(),
                query_values.as_ptr(),
                1,
                text_column.as_ptr(),
                text_query.as_ptr(),
                1,
                0,
                0,
                ptr::null(),
                0,
                0,
                0,
                alpha,
                1,
            )
        };

        assert!(stream.is_null());
        assert_last_error_is(
            ErrorCode::InvalidArgument,
            "alpha must be finite and within [0, 1]",
        );
    }
}

#[test]
fn get_hybrid_schema_appends_the_three_hybrid_columns() {
    let (dir, dataset) =
        write_id_tag_dataset("hyleon-ffi-hybrid-schema", &[1, 2], &["a", "b"], false);

    let hybrid = unsafe { lance_get_hybrid_schema(dataset) };
    assert!(!hybrid.is_null());
    let hybrid_schema = unsafe { &*(hybrid as *const SchemaHandle) };
    let handle = unsafe { &*(dataset as *const DatasetHandle) };
    let base_schema = &handle.arrow_schema;

    assert_eq!(hybrid_schema.fields().len(), base_schema.fields().len() + 3);
    for (actual, expected) in hybrid_schema.fields().iter().zip(base_schema.fields()) {
        assert_eq!(actual, expected);
    }

    let appended = [
        (crate::constants::DISTANCE_COLUMN, DataType::Float32, true),
        (crate::constants::SCORE_COLUMN, DataType::Float32, true),
        (
            crate::constants::HYBRID_SCORE_COLUMN,
            DataType::Float32,
            true,
        ),
    ];
    let appended_schema = Schema::new_with_metadata(
        hybrid_schema.fields()[base_schema.fields().len()..]
            .iter()
            .map(|field| field.as_ref().clone())
            .collect::<Vec<_>>(),
        HashMap::default(),
    );
    assert_schema_fields(&appended_schema, &appended);

    unsafe { lance_free_schema(hybrid) };
    close_dataset(dataset, &dir);
}

#[test]
fn get_hybrid_schema_rejects_null_handle() {
    clear_last_error();
    let schema = unsafe { lance_get_hybrid_schema(ptr::null_mut()) };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn merge_add_delete_rowids_rejects_null_handle() {
    clear_last_error();
    let row_ids = [0u64];
    let rc = unsafe { lance_merge_add_delete_rowids(ptr::null_mut(), row_ids.as_ptr(), 1) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
}

#[test]
fn merge_add_insert_batch_rejects_null_handle() {
    clear_last_error();
    let rc = unsafe { lance_merge_add_insert_batch(ptr::null_mut(), ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
}

#[test]
fn dataset_list_named_field_stats_rejects_null_dataset_with_zeroed_out_len() {
    clear_last_error();
    let mut len = 7usize;
    let stats = unsafe { lance_dataset_list_named_field_stats(ptr::null_mut(), &raw mut len) };

    assert!(stats.is_null());
    assert_eq!(len, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_add_columns_rejects_null_handle() {
    clear_last_error();
    let rc = unsafe { lance_dataset_add_columns(ptr::null_mut(), ptr::null(), ptr::null(), 0, 0) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_drop_columns_rejects_empty_columns_without_touching_the_dataset() {
    clear_last_error();
    let rc = unsafe { lance_dataset_drop_columns(ptr::null_mut(), ptr::null(), 0) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "columns_len must be > 0");
}

#[test]
fn commit_dataset_error_refreshes_the_handle_and_returns_the_committed_value() {
    let (dir, dataset) =
        write_id_tag_dataset("commit-dataset-change-ok", &[1, 2], &["a", "b"], false);
    let handle = unsafe { &mut *dataset.cast::<DatasetHandle>() };
    let mut next = handle.dataset().clone();
    runtime::block_on(next.drop_columns(&["tag"]))
        .unwrap()
        .unwrap();

    let committed = commit_dataset_error(
        handle,
        next,
        Ok::<lance::Result<u64>, FfiError>(Ok(7)),
        ErrorCode::DatasetDropColumns,
        "dataset drop_columns",
    )
    .unwrap();

    assert_eq!(committed, 7);
    assert_eq!(handle.dataset().schema().fields.len(), 1);
    assert_eq!(handle.arrow_schema().fields().len(), 1);
    assert_eq!(handle.base_projection.to_vec(), vec!["id".to_string()]);

    close_dataset(dataset, &dir);
}

#[test]
fn commit_dataset_error_maps_dataset_errors_to_the_entry_code_and_message() {
    let (dir, dataset) = write_id_tag_dataset("commit-dataset-change-inner", &[1], &["a"], false);
    let handle = unsafe { &mut *dataset.cast::<DatasetHandle>() };
    let mut next = handle.dataset().clone();
    runtime::block_on(next.drop_columns(&["tag"]))
        .unwrap()
        .unwrap();

    let err = commit_dataset_error(
        handle,
        next,
        Ok::<lance::Result<()>, FfiError>(Err(lance::Error::invalid_input("boom"))),
        ErrorCode::DatasetDropColumns,
        "dataset drop_columns",
    )
    .unwrap_err();

    assert!(matches!(err.code, ErrorCode::DatasetDropColumns));
    assert!(err.message.starts_with("dataset drop_columns: "));
    assert!(err.message.contains("boom"));
    assert_eq!(handle.dataset().schema().fields.len(), 2);
    assert_eq!(handle.arrow_schema().fields().len(), 2);

    close_dataset(dataset, &dir);
}

#[test]
fn commit_dataset_error_maps_dataset_not_found_ahead_of_the_entry_code() {
    let (dir, dataset) = write_id_tag_dataset("commit-dataset-change-missing", &[1], &["a"], false);
    let handle = unsafe { &mut *dataset.cast::<DatasetHandle>() };
    let next = handle.dataset().clone();

    let err = commit_dataset_error(
        handle,
        next,
        Ok::<lance::Result<()>, FfiError>(Err(LanceError::not_found("gone"))),
        ErrorCode::DatasetDropColumns,
        "dataset drop_columns",
    )
    .unwrap_err();

    assert!(matches!(err.code, ErrorCode::DatasetNotFound));
    assert!(err.message.contains("gone"));

    close_dataset(dataset, &dir);
}

#[test]
fn commit_dataset_error_keeps_an_outer_runtime_error_as_runtime() {
    let (dir, dataset) = write_id_tag_dataset("commit-dataset-change-outer", &[1], &["a"], false);
    let handle = unsafe { &mut *dataset.cast::<DatasetHandle>() };
    let next = handle.dataset().clone();

    let err = commit_dataset_error(
        handle,
        next,
        Err::<lance::Result<()>, FfiError>(runtime_error("threads unavailable")),
        ErrorCode::DatasetDropColumns,
        "dataset drop_columns",
    )
    .unwrap_err();

    assert!(matches!(err.code, ErrorCode::Runtime));
    assert_eq!(err.message, "runtime: threads unavailable");
    assert_eq!(handle.dataset().schema().fields.len(), 2);
    assert_eq!(handle.arrow_schema().fields().len(), 2);

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_alter_columns_set_nullable_resolves_case_insensitive_and_nested_paths() {
    let (dir, dataset) = write_nested_profile_dataset("alter-columns-resolve");

    let case_variant = CString::new("ID").unwrap();
    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_set_nullable(dataset, case_variant.as_ptr(), 1) };
    assert_eq!(rc, 0);

    let nested = CString::new("PROFILE.Address.CITY").unwrap();
    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_set_nullable(dataset, nested.as_ptr(), 0) };
    assert_eq!(rc, 0);

    let missing = CString::new("missing").unwrap();
    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_set_nullable(dataset, missing.as_ptr(), 1) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path not found: 'missing'");

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_alter_columns_rename_rejects_null_dataset_and_arguments() {
    let path = CString::new("tag").unwrap();
    let new_name = CString::new("label").unwrap();

    clear_last_error();
    let rc = unsafe {
        lance_dataset_alter_columns_rename(ptr::null_mut(), path.as_ptr(), new_name.as_ptr())
    };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    let (dir, dataset) = write_id_tag_dataset("hyleon-ffi-rename-null-args", &[1], &["a"], false);

    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_rename(dataset, ptr::null(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");

    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_rename(dataset, path.as_ptr(), ptr::null()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "new_name is null");

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_alter_columns_rename_rejects_empty_missing_and_non_utf8_paths() {
    let (dir, dataset) = write_id_tag_dataset("hyleon-ffi-rename-path", &[1], &["a"], false);
    let new_name = CString::new("label").unwrap();

    clear_last_error();
    let empty = CString::new("").unwrap();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, empty.as_ptr(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path cannot be empty");

    clear_last_error();
    let blank = CString::new("   ").unwrap();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, blank.as_ptr(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path cannot be empty");

    clear_last_error();
    let missing = CString::new("missing").unwrap();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, missing.as_ptr(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path not found: 'missing'");

    clear_last_error();
    let non_utf8 = invalid_utf8();
    let rc = unsafe {
        lance_dataset_alter_columns_rename(dataset, non_utf8.as_ptr(), new_name.as_ptr())
    };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::Utf8, "path utf8: ");

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_alter_columns_rename_rejects_a_non_utf8_new_name() {
    let (dir, dataset) = write_id_tag_dataset("hyleon-ffi-rename-new-name", &[1], &["a"], false);
    let path = CString::new("tag").unwrap();

    clear_last_error();
    let non_utf8 = invalid_utf8();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, path.as_ptr(), non_utf8.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::Utf8, "new_name utf8: ");

    close_dataset(dataset, &dir);
}

#[test]
fn dataset_compact_files_with_options_rejects_null_handle_without_writing_out_metrics() {
    clear_last_error();
    let mut metrics: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_dataset_compact_files_with_options(ptr::null_mut(), ptr::null(), &raw mut metrics)
    };

    assert_eq!(rc, -1);
    assert!(metrics.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_cleanup_old_versions_with_options_rejects_null_handle_without_writing_out_metrics() {
    clear_last_error();
    let mut metrics: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_dataset_cleanup_old_versions_with_options(
            ptr::null_mut(),
            ptr::null(),
            &raw mut metrics,
        )
    };

    assert_eq!(rc, -1);
    assert!(metrics.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_list_table_metadata_rejects_null_handle() {
    clear_last_error();
    let metadata = unsafe { lance_dataset_list_table_metadata(ptr::null_mut()) };

    assert!(metadata.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn json_arrow_schema_to_c_zeroes_the_out_schema_on_failure() {
    clear_last_error();
    let json_schema = CString::new("not a schema").unwrap();
    let mut out_schema = FFI_ArrowSchema::try_from(&DataType::Int32).unwrap();
    let rc = unsafe { lance_json_arrow_schema_to_c(json_schema.as_ptr(), &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_out_schema_is_default(&out_schema);
    assert_last_error(ErrorCode::SchemaExport);
}

#[test]
fn namespace_list_tables_rejects_null_endpoint() {
    clear_last_error();
    let namespace_id = CString::new("ns").unwrap();
    let tables = unsafe {
        lance_namespace_list_tables(
            ptr::null(),
            namespace_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
        )
    };

    assert!(tables.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn namespace_list_tables_rejects_null_namespace_id() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let tables = unsafe {
        lance_namespace_list_tables(
            endpoint.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
        )
    };

    assert!(tables.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "namespace_id is null");
}

#[test]
fn namespace_list_tables_rejects_invalid_utf8_endpoint() {
    clear_last_error();
    let endpoint = invalid_utf8();
    let namespace_id = CString::new("ns").unwrap();
    let tables = unsafe {
        lance_namespace_list_tables(
            endpoint.as_ptr(),
            namespace_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
        )
    };

    assert!(tables.is_null());
    assert_last_error_is(ErrorCode::Utf8, "endpoint utf8");
}

#[test]
fn namespace_list_tables_rejects_a_malformed_headers_tsv() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let namespace_id = CString::new("ns").unwrap();
    let headers = CString::new("x-one\t1\nno-tab\n").unwrap();
    let tables = unsafe {
        lance_namespace_list_tables(
            endpoint.as_ptr(),
            namespace_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            headers.as_ptr(),
        )
    };

    assert!(tables.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "no tab separator");
}

#[test]
fn namespace_describe_table_rejects_null_endpoint_without_writing_outputs() {
    clear_last_error();
    let table_id = CString::new("events").unwrap();
    let sentinel = CString::new("sentinel").unwrap();
    let mut location: *mut c_char = sentinel.as_ptr().cast_mut();
    let mut storage_options_tsv: *mut c_char = sentinel.as_ptr().cast_mut();
    let rc = unsafe {
        lance_namespace_describe_table(
            ptr::null(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut location,
            &raw mut storage_options_tsv,
        )
    };

    assert_eq!(rc, -1);
    assert!(location.is_null());
    assert!(storage_options_tsv.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn namespace_describe_table_rejects_null_table_id_without_writing_outputs() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let mut location: *mut c_char = ptr::null_mut();
    let mut storage_options_tsv: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_namespace_describe_table(
            endpoint.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut location,
            &raw mut storage_options_tsv,
        )
    };

    assert_eq!(rc, -1);
    assert!(location.is_null());
    assert!(storage_options_tsv.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "table_id is null");
}

#[test]
fn namespace_describe_table_rejects_invalid_utf8_table_id() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let table_id = invalid_utf8();
    let mut location: *mut c_char = ptr::null_mut();
    let mut storage_options_tsv: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_namespace_describe_table(
            endpoint.as_ptr(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut location,
            &raw mut storage_options_tsv,
        )
    };

    assert_eq!(rc, -1);
    assert!(location.is_null());
    assert!(storage_options_tsv.is_null());
    assert_last_error_is(ErrorCode::Utf8, "table_id utf8");
}

#[test]
fn namespace_create_empty_table_rejects_null_endpoint_without_writing_outputs() {
    clear_last_error();
    let table_id = CString::new("events").unwrap();
    let sentinel = CString::new("sentinel").unwrap();
    let mut location: *mut c_char = sentinel.as_ptr().cast_mut();
    let mut storage_options_tsv: *mut c_char = sentinel.as_ptr().cast_mut();
    let rc = unsafe {
        lance_namespace_create_empty_table(
            ptr::null(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut location,
            &raw mut storage_options_tsv,
        )
    };

    assert_eq!(rc, -1);
    assert!(location.is_null());
    assert!(storage_options_tsv.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn namespace_drop_table_rejects_null_endpoint() {
    clear_last_error();
    let table_id = CString::new("events").unwrap();
    let rc = unsafe {
        lance_namespace_drop_table(
            ptr::null(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn namespace_drop_table_rejects_null_table_id() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let rc = unsafe {
        lance_namespace_drop_table(
            endpoint.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "table_id is null");
}

#[test]
fn namespace_describe_table_with_schema_rejects_null_endpoint_without_writing_output() {
    clear_last_error();
    let table_id = CString::new("events").unwrap();
    let sentinel = CString::new("sentinel").unwrap();
    let mut schema_json: *mut c_char = sentinel.as_ptr().cast_mut();
    let rc = unsafe {
        lance_namespace_describe_table_with_schema(
            ptr::null(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut schema_json,
        )
    };

    assert_eq!(rc, -1);
    assert!(schema_json.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn namespace_describe_table_with_schema_rejects_a_malformed_headers_tsv() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let table_id = CString::new("events").unwrap();
    let headers = CString::new("x-one\t1\nno-tab\n").unwrap();
    let mut schema_json: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_namespace_describe_table_with_schema(
            endpoint.as_ptr(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            headers.as_ptr(),
            &raw mut schema_json,
        )
    };

    assert_eq!(rc, -1);
    assert!(schema_json.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "no tab separator");
}

#[test]
fn open_dataset_in_namespace_with_session_rejects_null_endpoint() {
    clear_last_error();
    let table_id = CString::new("events").unwrap();
    let sentinel = CString::new("sentinel").unwrap();
    let mut table_uri: *mut c_char = sentinel.as_ptr().cast_mut();
    let dataset = unsafe {
        lance_open_dataset_in_namespace_with_session(
            ptr::null(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null_mut(),
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "endpoint is null");
}

#[test]
fn open_dataset_in_namespace_with_session_rejects_invalid_utf8_table_id() {
    clear_last_error();
    let endpoint = CString::new("https://example.test").unwrap();
    let table_id = invalid_utf8();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_namespace_with_session(
            endpoint.as_ptr(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null_mut(),
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error_is(ErrorCode::Utf8, "table_id utf8");
}

fn wrapped_namespace_failure(error: NamespaceError) -> LanceError {
    LanceError::namespace_source(Box::new(LanceError::from(error)))
}

const UNREACHABLE_NAMESPACE_ENDPOINT: &str = "http://127.0.0.1:1";

#[test]
fn dataset_error_code_turns_a_missing_table_into_dataset_not_found() {
    let error = wrapped_namespace_failure(NamespaceError::TableNotFound {
        message: "gone".to_string(),
    });
    assert_eq!(
        dataset_error_code(&error, ErrorCode::NamespaceDescribeTable) as i32,
        ErrorCode::DatasetNotFound as i32
    );
    assert_eq!(
        dataset_error_code(&error, ErrorCode::NamespaceDescribeTableInfo) as i32,
        ErrorCode::DatasetNotFound as i32
    );
    assert_eq!(
        dataset_error_code(&error, ErrorCode::DatasetOpen) as i32,
        ErrorCode::DatasetNotFound as i32
    );
}

#[test]
fn dataset_error_code_keeps_the_fallback_for_other_namespace_failures() {
    let error = wrapped_namespace_failure(NamespaceError::ServiceUnavailable {
        message: "down".to_string(),
    });
    assert_eq!(
        dataset_error_code(&error, ErrorCode::NamespaceDescribeTable) as i32,
        ErrorCode::NamespaceDescribeTable as i32
    );
    assert_eq!(
        dataset_error_code(&error, ErrorCode::DatasetOpen) as i32,
        ErrorCode::DatasetOpen as i32
    );
}

#[test]
fn namespace_describe_table_with_schema_keeps_the_describe_code_on_an_unreachable_endpoint() {
    clear_last_error();
    let endpoint = CString::new(UNREACHABLE_NAMESPACE_ENDPOINT).unwrap();
    let table_id = CString::new("events").unwrap();
    let mut schema_json: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_namespace_describe_table_with_schema(
            endpoint.as_ptr(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            &raw mut schema_json,
        )
    };

    assert_eq!(rc, -1);
    assert!(schema_json.is_null());
    assert_last_error_is(
        ErrorCode::NamespaceDescribeTable,
        "namespace describe_table",
    );
}

#[test]
fn open_dataset_in_namespace_with_session_keeps_the_describe_code_on_an_unreachable_endpoint() {
    clear_last_error();
    let endpoint = CString::new(UNREACHABLE_NAMESPACE_ENDPOINT).unwrap();
    let table_id = CString::new("events").unwrap();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_namespace_with_session(
            endpoint.as_ptr(),
            table_id.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            ptr::null_mut(),
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error_is(
        ErrorCode::NamespaceDescribeTable,
        "namespace describe_table",
    );
}

#[test]
fn open_dataset_in_dir_namespace_with_session_rejects_null_root() {
    clear_last_error();
    let table = CString::new("events").unwrap();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_dir_namespace_with_session(
            ptr::null(),
            table.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "root is null");
}

#[test]
fn open_dataset_in_dir_namespace_with_session_rejects_invalid_utf8_root() {
    clear_last_error();
    let root = invalid_utf8();
    let table = CString::new("events").unwrap();
    let mut table_uri: *mut c_char = ptr::null_mut();
    let dataset = unsafe {
        lance_open_dataset_in_dir_namespace_with_session(
            root.as_ptr(),
            table.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
            &raw mut table_uri,
        )
    };

    assert!(dataset.is_null());
    assert!(table_uri.is_null());
    assert_last_error_is(ErrorCode::Utf8, "root utf8");
}

#[test]
fn dir_namespace_drop_table_rejects_null_root() {
    clear_last_error();
    let table = CString::new("events").unwrap();
    let rc = unsafe {
        lance_dir_namespace_drop_table(ptr::null(), table.as_ptr(), ptr::null(), ptr::null(), 0)
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "root is null");
}

#[test]
fn dir_namespace_drop_table_rejects_null_table_name() {
    clear_last_error();
    let root = CString::new("/hyleon-missing-root").unwrap();
    let rc = unsafe {
        lance_dir_namespace_drop_table(root.as_ptr(), ptr::null(), ptr::null(), ptr::null(), 0)
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "table_name is null");
}

#[test]
fn dir_namespace_drop_table_rejects_null_option_values_with_a_nonzero_length() {
    clear_last_error();
    let root = CString::new("/hyleon-missing-root").unwrap();
    let table = CString::new("events").unwrap();
    let keys = [CString::new("aws_region").unwrap()];
    let key_ptrs = [keys[0].as_ptr()];
    let rc = unsafe {
        lance_dir_namespace_drop_table(
            root.as_ptr(),
            table.as_ptr(),
            key_ptrs.as_ptr(),
            ptr::null(),
            key_ptrs.len(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "option_values is null with non-zero length",
    );
}

fn write_failure_dataset(prefix: &str) -> (PathBuf, *mut c_void) {
    write_id_tag_dataset(prefix, &[1, 2, 3], &["a", "b", "c"], false)
}

fn write_vector_filter_dataset(prefix: &str) -> (PathBuf, *mut c_void) {
    let dir = temp_dir(prefix);
    let uri = dir.to_string_lossy().to_string();
    let vector_field = Arc::new(Field::new("item", DataType::Float32, true));
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
        Field::new(
            "vector",
            DataType::FixedSizeList(vector_field.clone(), 2),
            false,
        ),
    ]));
    let ids = Int64Array::from(vec![1i64, 2]);
    let tags = StringArray::from(vec!["a", "b"]);
    let values = Float32Array::from(vec![1.0f32, 2.0, 3.0, 4.0]);
    let vectors = FixedSizeListArray::new(vector_field, 2, Arc::new(values), None);
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![Arc::new(ids), Arc::new(tags), Arc::new(vectors)],
    )
    .unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    runtime::block_on(Dataset::write(reader, &uri, Some(WriteParams::default())))
        .unwrap()
        .unwrap();
    let path = CString::new(uri).unwrap();
    let dataset = unsafe { lance_open_dataset(path.as_ptr()) };
    assert!(!dataset.is_null(), "{}", last_error_message());
    (dir, dataset)
}

fn assert_optimize_index_options_rejected(options_json: &str, expected: &str) {
    let (dir, dataset) = write_failure_dataset("optimize-index-options");
    let index_name = CString::new("idx").unwrap();
    let options = CString::new(options_json).unwrap();

    clear_last_error();
    let rc = unsafe {
        lance_dataset_optimize_index_with_options(
            dataset,
            index_name.as_ptr(),
            options.as_ptr(),
            ptr::null_mut(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, expected);
    close_dataset(dataset, dir);
}

#[test]
fn dataset_drop_index_rejects_empty_index_name() {
    let (dir, dataset) = write_failure_dataset("drop-index");
    let index_name = CString::new("").unwrap();

    clear_last_error();
    let rc = unsafe { lance_dataset_drop_index(dataset, index_name.as_ptr()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "index_name must be non-empty");
    close_dataset(dataset, dir);
}

#[test]
fn dataset_optimize_index_rejects_null_handle_without_writing_out_metrics() {
    let sentinel = CString::new("sentinel").unwrap();
    let mut metrics: *mut c_char = sentinel.as_ptr().cast_mut();
    let index_name = CString::new("idx").unwrap();

    clear_last_error();
    let rc = unsafe {
        lance_dataset_optimize_index_with_options(
            ptr::null_mut(),
            index_name.as_ptr(),
            ptr::null(),
            &raw mut metrics,
        )
    };

    assert_eq!(rc, -1);
    assert!(metrics.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");
}

#[test]
fn dataset_optimize_index_rejects_empty_index_name() {
    let (dir, dataset) = write_failure_dataset("optimize-index-name");
    let index_name = CString::new("").unwrap();

    clear_last_error();
    let rc = unsafe {
        lance_dataset_optimize_index_with_options(
            dataset,
            index_name.as_ptr(),
            ptr::null(),
            ptr::null_mut(),
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "index_name must be non-empty");
    close_dataset(dataset, dir);
}

#[test]
fn dataset_optimize_index_rejects_malformed_options_json() {
    assert_optimize_index_options_rejected("{\"mode\":", "optimize_index options_json parse");
}

#[test]
fn dataset_optimize_index_rejects_num_indices_to_merge_for_append() {
    assert_optimize_index_options_rejected(
        "{\"mode\":\"append\",\"num_indices_to_merge\":2}",
        "num_indices_to_merge is only valid for mode='merge'",
    );
}

#[test]
fn dataset_optimize_index_rejects_zero_merge_count() {
    assert_optimize_index_options_rejected(
        "{\"mode\":\"merge\",\"num_indices_to_merge\":0}",
        "num_indices_to_merge must be > 0 for mode='merge'",
    );
}

#[test]
fn dataset_optimize_index_rejects_num_indices_to_merge_for_retrain() {
    assert_optimize_index_options_rejected(
        "{\"mode\":\"retrain\",\"num_indices_to_merge\":2}",
        "num_indices_to_merge is invalid for mode='retrain'",
    );
}

#[test]
fn dataset_optimize_index_rejects_unsupported_mode() {
    assert_optimize_index_options_rejected(
        "{\"mode\":\"bogus\"}",
        "unsupported optimize mode: bogus",
    );
}

#[test]
fn merge_deleted_rowids_count_zeroes_the_out_count_on_failure() {
    let mut count = u64::MAX;

    clear_last_error();
    let rc = unsafe { lance_merge_deleted_rowids_count(ptr::null_mut(), &raw mut count) };

    assert_eq!(rc, -1);
    assert_eq!(count, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
}

#[test]
fn merge_deleted_rowids_count_rejects_null_handle() {
    let mut count = 7u64;

    clear_last_error();
    let rc = unsafe { lance_merge_deleted_rowids_count(ptr::null_mut(), &raw mut count) };

    assert_eq!(rc, -1);
    assert_eq!(count, 0);
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
}

#[test]
fn merge_deleted_rowids_count_rejects_null_out_count() {
    let (dir, dataset) = write_failure_dataset("merge-count");
    let path = CString::new(dir.to_string_lossy().to_string()).unwrap();
    let mut merge_handle: *mut c_void = ptr::null_mut();

    clear_last_error();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };
    assert_eq!(rc, 0);
    assert!(!merge_handle.is_null());

    clear_last_error();
    let rc = unsafe { lance_merge_deleted_rowids_count(merge_handle, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_count is null");
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_abort_accepts_null_handle() {
    clear_last_error();
    unsafe { lance_merge_abort(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn open_dataset_with_storage_options_and_session_rejects_null_path() {
    clear_last_error();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options_and_session(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
        )
    };

    assert!(dataset.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn open_dataset_with_storage_options_and_session_rejects_null_keys_with_nonzero_length() {
    let path = CString::new("/hyleon-missing-dataset").unwrap();

    clear_last_error();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options_and_session(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            1,
            ptr::null_mut(),
        )
    };

    assert!(dataset.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "option_keys is null with non-zero length",
    );
}

#[test]
fn open_dataset_with_storage_options_and_session_rejects_null_values_with_nonzero_length() {
    let path = CString::new("/hyleon-missing-dataset").unwrap();
    let keys = [CString::new("aws_region").unwrap()];
    let key_ptrs = [keys[0].as_ptr()];

    clear_last_error();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options_and_session(
            path.as_ptr(),
            key_ptrs.as_ptr(),
            ptr::null(),
            key_ptrs.len(),
            ptr::null_mut(),
        )
    };

    assert!(dataset.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "option_values is null with non-zero length",
    );
}

#[test]
fn create_fragment_stream_ir_rejects_invalid_utf8_column() {
    let (dir, dataset) = write_failure_dataset("hyleon-fragment-stream-columns-utf8");
    let columns = [invalid_utf8()];
    let column_ptrs = [columns[0].as_ptr()];

    clear_last_error();
    let stream = unsafe {
        lance_create_fragment_stream_ir(
            dataset,
            0,
            column_ptrs.as_ptr(),
            column_ptrs.len(),
            ptr::null(),
            0,
            ptr::null(),
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::Utf8);
    close_dataset(dataset, dir);
}

#[test]
fn create_dataset_stream_ir_rejects_negative_offset() {
    let (dir, dataset) = write_failure_dataset("hyleon-dataset-stream-negative-offset");
    let options = DatasetScanOptions {
        limit: -1,
        offset: -1,
        readahead: ScanReadahead {
            fragment: -1,
            batch: -1,
        },
    };

    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_stream_ir(dataset, ptr::null(), 0, ptr::null(), 0, &raw const options)
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::DatasetScan, "offset must be non-negative");
    close_dataset(dataset, dir);
}

#[test]
fn create_dataset_sample_stream_ir_rejects_non_finite_percentage() {
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_sample_stream_ir(ptr::null_mut(), ptr::null(), 0, f64::NAN, -1, 0)
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::DatasetScan, "sample_percentage must be finite");
}

#[test]
fn sample_stream_resolves_a_case_insensitive_projection_and_rejects_an_unknown_column() {
    let (dir, dataset) = write_nested_profile_dataset("sample-resolve");

    let case_variant = CString::new("ID").unwrap();
    let columns = [case_variant.as_ptr()];
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_sample_stream_ir(dataset, columns.as_ptr(), columns.len(), 50.0, -1, 0)
    };
    assert!(!stream.is_null(), "{}", last_error_message());
    unsafe { lance_close_stream(stream) };

    let missing = CString::new("missing").unwrap();
    let columns = [missing.as_ptr()];
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_sample_stream_ir(dataset, columns.as_ptr(), columns.len(), 50.0, -1, 0)
    };
    assert!(stream.is_null());
    let (code, text) = take_last_error();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(
        text.contains("column not found: 'missing'"),
        "unexpected message: {text}"
    );
    assert!(!text.contains("panic:"), "unexpected message: {text}");

    close_dataset(dataset, &dir);
}

#[test]
fn explain_dataset_scan_ir_rejects_negative_offset() {
    let (dir, dataset) = write_failure_dataset("hyleon-explain-scan-negative-offset");

    clear_last_error();
    let plan = unsafe {
        lance_explain_dataset_scan_ir(dataset, ptr::null(), 0, ptr::null(), 0, -1, -1, 0)
    };

    assert!(plan.is_null());
    assert_last_error_is(ErrorCode::ExplainPlan, "offset must be non-negative");
    close_dataset(dataset, dir);
}

#[test]
fn explain_dataset_scan_ir_rejects_plan_text_with_embedded_nul() {
    let (dir, dataset) = write_failure_dataset("hyleon-explain-scan-nul");
    let filter_ir = equality_filter_ir("tag", "a\0b");

    clear_last_error();
    let plan = unsafe {
        lance_explain_dataset_scan_ir(
            dataset,
            ptr::null(),
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            -1,
            0,
            0,
        )
    };

    assert!(plan.is_null());
    let (code, text) = take_last_error();
    assert_eq!(code, ErrorCode::Utf8 as i32);
    assert!(
        text.contains(
            "lance_explain_dataset_scan_ir plan contains an embedded NUL byte at offset "
        ),
        "unexpected message: {text}"
    );
    close_dataset(dataset, dir);
}

#[test]
fn explain_knn_scan_ir_rejects_plan_text_with_embedded_nul() {
    let (dir, dataset) = write_vector_filter_dataset("hyleon-explain-knn-nul");
    let vector_column = CString::new("vector").unwrap();
    let query_values = [0.0f32, 0.0];
    let filter_ir = equality_filter_ir("tag", "a\0b");

    clear_last_error();
    let plan = unsafe {
        lance_explain_knn_scan_ir(
            dataset,
            vector_column.as_ptr(),
            query_values.as_ptr(),
            query_values.len(),
            1,
            0,
            0,
            filter_ir.as_ptr(),
            filter_ir.len(),
            0,
            0,
            0,
        )
    };

    assert!(plan.is_null());
    let (code, text) = take_last_error();
    assert_eq!(code, ErrorCode::Utf8 as i32);
    assert!(
        text.contains("lance_explain_knn_scan_ir plan contains an embedded NUL byte at offset "),
        "unexpected message: {text}"
    );
    close_dataset(dataset, dir);
}

#[test]
fn get_fts_schema_rejects_null_text_column() {
    clear_last_error();
    let query = CString::new("hello").unwrap();
    let schema =
        unsafe { lance_get_fts_schema(ptr::null_mut(), ptr::null(), query.as_ptr(), 1, 0) };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "text_column is null");
}

#[test]
fn get_fts_schema_rejects_invalid_utf8_text_column() {
    clear_last_error();
    let text_column = invalid_utf8();
    let query = CString::new("hello").unwrap();
    let schema = unsafe {
        lance_get_fts_schema(ptr::null_mut(), text_column.as_ptr(), query.as_ptr(), 1, 0)
    };

    assert!(schema.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn get_fts_schema_rejects_zero_k() {
    clear_last_error();
    let text_column = CString::new("tag").unwrap();
    let query = CString::new("hello").unwrap();
    let schema = unsafe {
        lance_get_fts_schema(ptr::null_mut(), text_column.as_ptr(), query.as_ptr(), 0, 0)
    };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "k must be > 0");
}

#[test]
fn get_fts_index_name_rejects_invalid_utf8_text_column() {
    let (dir, dataset) = write_failure_dataset("hyleon-fts-index-name-utf8");
    let text_column = invalid_utf8();

    clear_last_error();
    let name = unsafe { lance_get_fts_index_name(dataset, text_column.as_ptr()) };

    assert!(name.is_null());
    assert_last_error(ErrorCode::Utf8);
    close_dataset(dataset, dir);
}

#[test]
fn create_fts_stream_ir_rejects_null_text_column() {
    clear_last_error();
    let query = CString::new("hello").unwrap();
    let stream = unsafe {
        lance_create_fts_stream_ir(
            ptr::null_mut(),
            ptr::null(),
            query.as_ptr(),
            1,
            ptr::null(),
            0,
            0,
        )
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "text_column is null");
}

#[test]
fn create_fts_stream_ir_rejects_invalid_utf8_query() {
    clear_last_error();
    let text_column = CString::new("tag").unwrap();
    let query = invalid_utf8();
    let stream = unsafe {
        lance_create_fts_stream_ir(
            ptr::null_mut(),
            text_column.as_ptr(),
            query.as_ptr(),
            1,
            ptr::null(),
            0,
            0,
        )
    };

    assert!(stream.is_null());
    assert_last_error(ErrorCode::Utf8);
}

#[test]
fn create_fts_stream_ir_rejects_zero_k() {
    clear_last_error();
    let text_column = CString::new("tag").unwrap();
    let query = CString::new("hello").unwrap();
    let stream = unsafe {
        lance_create_fts_stream_ir(
            ptr::null_mut(),
            text_column.as_ptr(),
            query.as_ptr(),
            0,
            ptr::null(),
            0,
            0,
        )
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "k must be > 0");
}

#[test]
fn get_exec_schema_rejects_null_exec_ir() {
    let (dir, dataset) = write_failure_dataset("hyleon-exec-schema-null-ir");

    clear_last_error();
    let schema = unsafe { lance_get_exec_schema(dataset, ptr::null(), 8) };

    assert!(schema.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "exec_ir is null");
    close_dataset(dataset, dir);
}

#[test]
fn create_dataset_exec_stream_ir_rejects_null_exec_ir() {
    let (dir, dataset) = write_failure_dataset("hyleon-exec-stream-null-ir");

    clear_last_error();
    let stream = unsafe { lance_create_dataset_exec_stream_ir(dataset, ptr::null(), 8, 1) };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "exec_ir is null");
    close_dataset(dataset, dir);
}

#[test]
fn create_dataset_exec_stream_ir_rejects_negative_threads() {
    let (dir, dataset) = write_failure_dataset("hyleon-exec-stream-negative-threads");
    let exec_ir = b"LEX1";

    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_exec_stream_ir(dataset, exec_ir.as_ptr(), exec_ir.len(), -1)
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "threads");
    close_dataset(dataset, dir);
}

#[test]
fn create_namespace_vector_search_stream_rejects_null_options() {
    clear_last_error();
    let stream = unsafe { lance_create_namespace_vector_search_stream(ptr::null(), ptr::null()) };

    assert!(stream.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "namespace vector search options is null",
    );
}

#[test]
fn create_namespace_vector_search_stream_rejects_null_config() {
    let options: LanceNamespaceVectorSearchOptions = unsafe { std::mem::zeroed() };

    clear_last_error();
    let stream =
        unsafe { lance_create_namespace_vector_search_stream(ptr::null(), &raw const options) };

    assert!(stream.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "namespace search config is null",
    );
}

#[test]
fn create_namespace_vector_search_stream_rejects_null_table_id() {
    let config: LanceNamespaceSearchConfig = unsafe { std::mem::zeroed() };
    let options: LanceNamespaceVectorSearchOptions = unsafe { std::mem::zeroed() };

    clear_last_error();
    let stream = unsafe {
        lance_create_namespace_vector_search_stream(&raw const config, &raw const options)
    };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "table_id is null");
}

#[test]
fn create_namespace_fts_search_stream_rejects_null_options() {
    clear_last_error();
    let stream = unsafe { lance_create_namespace_fts_search_stream(ptr::null(), ptr::null()) };

    assert!(stream.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "namespace FTS search options is null",
    );
}

#[test]
fn create_namespace_fts_search_stream_rejects_null_config() {
    let options: LanceNamespaceFtsSearchOptions = unsafe { std::mem::zeroed() };

    clear_last_error();
    let stream =
        unsafe { lance_create_namespace_fts_search_stream(ptr::null(), &raw const options) };

    assert!(stream.is_null());
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "namespace search config is null",
    );
}

#[test]
fn create_namespace_fts_search_stream_rejects_null_table_id() {
    let config: LanceNamespaceSearchConfig = unsafe { std::mem::zeroed() };
    let options: LanceNamespaceFtsSearchOptions = unsafe { std::mem::zeroed() };

    clear_last_error();
    let stream =
        unsafe { lance_create_namespace_fts_search_stream(&raw const config, &raw const options) };

    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "table_id is null");
}

#[test]
fn free_string_accepts_null() {
    clear_last_error();
    unsafe { lance_free_string(ptr::null()) };

    assert_no_last_error();
}

#[test]
fn free_schema_accepts_null() {
    clear_last_error();
    unsafe { lance_free_schema(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn free_batch_accepts_null() {
    clear_last_error();
    unsafe { lance_free_batch(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn close_dataset_accepts_null() {
    clear_last_error();
    unsafe { lance_close_dataset(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn close_session_accepts_null() {
    clear_last_error();
    unsafe { lance_close_session(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn close_stream_accepts_null() {
    clear_last_error();
    unsafe { lance_close_stream(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn close_writer_accepts_null() {
    clear_last_error();
    unsafe { lance_close_writer(ptr::null_mut()) };

    assert_no_last_error();
}

#[test]
fn open_dataset_rejects_null_path() {
    clear_last_error();
    let dataset = unsafe { lance_open_dataset(ptr::null()) };

    assert!(dataset.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn open_dataset_with_session_rejects_null_path() {
    clear_last_error();
    let dataset = unsafe { lance_open_dataset_with_session(ptr::null(), ptr::null_mut()) };

    assert!(dataset.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn writer_finish_rejects_null_writer() {
    clear_last_error();
    let rc = unsafe { lance_writer_finish(ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "writer is null");
}

#[test]
fn take_stream_resolves_case_insensitive_and_nested_projection_and_rejects_an_unknown_column() {
    let (dir, dataset) = write_nested_profile_dataset("take-resolve");
    let row_ids = [0u64, 1];

    let case_variant = CString::new("ID").unwrap();
    let columns = [case_variant.as_ptr()];
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_take_stream(
            dataset,
            row_ids.as_ptr(),
            row_ids.len(),
            columns.as_ptr(),
            columns.len(),
            false,
        )
    };
    assert!(!stream.is_null(), "{}", last_error_message());
    unsafe { lance_close_stream(stream) };

    let nested = CString::new("PROFILE.ADDRESS.CITY").unwrap();
    let columns = [nested.as_ptr()];
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_take_stream(
            dataset,
            row_ids.as_ptr(),
            row_ids.len(),
            columns.as_ptr(),
            columns.len(),
            false,
        )
    };
    assert!(!stream.is_null(), "{}", last_error_message());
    unsafe { lance_close_stream(stream) };

    let missing = CString::new("missing").unwrap();
    let columns = [missing.as_ptr()];
    clear_last_error();
    let stream = unsafe {
        lance_create_dataset_take_stream(
            dataset,
            row_ids.as_ptr(),
            row_ids.len(),
            columns.as_ptr(),
            columns.len(),
            false,
        )
    };
    assert!(stream.is_null());
    let (code, text) = take_last_error();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(
        text.contains("column not found: 'missing'"),
        "unexpected message: {text}"
    );
    assert!(!text.contains("panic:"), "unexpected message: {text}");

    close_dataset(dataset, &dir);
}

#[test]
fn json_arrow_schema_to_c_rejects_null_json_schema() {
    let mut out_schema = FFI_ArrowSchema::empty();

    clear_last_error();
    let rc = unsafe { lance_json_arrow_schema_to_c(ptr::null(), &raw mut out_schema) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "json_schema is null");
}

const OPEN_WRITER_MAX_BYTES_PER_FILE: u64 = 90 * 1024 * 1024 * 1024;

#[derive(Clone, Copy)]
struct OpenWriterArgs {
    path: *const c_char,
    mode: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    data_storage_version: *const c_char,
    schema: *const c_void,
}

struct WriterFixture {
    path: CString,
    mode: CString,
    schema: FFI_ArrowSchema,
}

fn writer_fixture() -> WriterFixture {
    let schema = Schema::new(vec![Field::new("id", DataType::Int64, true)]);
    WriterFixture {
        path: CString::new("memory://hyleon-ffi-open-writer").unwrap(),
        mode: CString::new("create").unwrap(),
        schema: FFI_ArrowSchema::try_from(&schema).unwrap(),
    }
}

impl WriterFixture {
    fn args(&self) -> OpenWriterArgs {
        OpenWriterArgs {
            path: self.path.as_ptr(),
            mode: self.mode.as_ptr(),
            option_keys: ptr::null(),
            option_values: ptr::null(),
            options_len: 0,
            data_storage_version: ptr::null(),
            schema: (&raw const self.schema).cast::<c_void>(),
        }
    }
}

fn open_committed_writer(args: OpenWriterArgs) -> *mut c_void {
    unsafe {
        lance_open_writer_with_storage_options(
            args.path,
            args.mode,
            args.option_keys,
            args.option_values,
            args.options_len,
            1024 * 1024,
            1024,
            OPEN_WRITER_MAX_BYTES_PER_FILE,
            args.data_storage_version,
            true,
            ptr::null_mut(),
            args.schema,
        )
    }
}

fn open_uncommitted_writer(args: OpenWriterArgs) -> *mut c_void {
    unsafe {
        lance_open_uncommitted_writer_with_storage_options(
            args.path,
            args.mode,
            args.option_keys,
            args.option_values,
            args.options_len,
            1024 * 1024,
            1024,
            OPEN_WRITER_MAX_BYTES_PER_FILE,
            args.data_storage_version,
            true,
            ptr::null_mut(),
            args.schema,
        )
    }
}

#[test]
fn open_writer_rejects_null_path() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        path: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn open_writer_rejects_non_utf8_path() {
    let fixture = writer_fixture();
    let path = invalid_utf8();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        path: path.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::Utf8, "path utf8");
}

#[test]
fn open_writer_rejects_null_mode() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        mode: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "mode is null");
}

#[test]
fn open_writer_rejects_non_utf8_mode() {
    let fixture = writer_fixture();
    let mode = invalid_utf8();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        mode: mode.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::Utf8, "mode utf8");
}

#[test]
fn open_writer_rejects_null_schema() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        schema: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "schema is null");
}

#[test]
fn open_writer_rejects_null_storage_option_item() {
    let fixture = writer_fixture();
    let value = CString::new("hyleon-ffi").unwrap();
    let keys = [ptr::null()];
    let values = [value.as_ptr()];
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        option_keys: keys.as_ptr(),
        option_values: values.as_ptr(),
        options_len: keys.len(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "option_keys[0] is null");
}

#[test]
fn open_writer_rejects_non_struct_schema() {
    let fixture = writer_fixture();
    let schema = FFI_ArrowSchema::try_from(&DataType::Int32).unwrap();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        schema: (&raw const schema).cast::<c_void>(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "schema import");
}

#[test]
fn open_writer_rejects_unknown_write_mode() {
    let fixture = writer_fixture();
    let mode = CString::new("truncate").unwrap();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        mode: mode.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "invalid write mode");
}

#[test]
fn open_writer_rejects_blank_data_storage_version() {
    let fixture = writer_fixture();
    let version = CString::new("   ").unwrap();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        data_storage_version: version.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "cannot be empty");
}

#[test]
fn open_writer_rejects_invalid_data_storage_version() {
    let fixture = writer_fixture();
    let version = CString::new("v9.9").unwrap();
    clear_last_error();
    let writer = open_committed_writer(OpenWriterArgs {
        data_storage_version: version.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "invalid data_storage_version");
}

#[test]
fn open_uncommitted_writer_rejects_null_path() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        path: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn open_uncommitted_writer_rejects_non_utf8_path() {
    let fixture = writer_fixture();
    let path = invalid_utf8();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        path: path.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::Utf8, "path utf8");
}

#[test]
fn open_uncommitted_writer_rejects_null_mode() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        mode: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "mode is null");
}

#[test]
fn open_uncommitted_writer_rejects_non_utf8_mode() {
    let fixture = writer_fixture();
    let mode = invalid_utf8();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        mode: mode.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::Utf8, "mode utf8");
}

#[test]
fn open_uncommitted_writer_rejects_null_schema() {
    let fixture = writer_fixture();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        schema: ptr::null(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "schema is null");
}

#[test]
fn open_uncommitted_writer_rejects_null_storage_option_item() {
    let fixture = writer_fixture();
    let value = CString::new("hyleon-ffi").unwrap();
    let keys = [ptr::null()];
    let values = [value.as_ptr()];
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        option_keys: keys.as_ptr(),
        option_values: values.as_ptr(),
        options_len: keys.len(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "option_keys[0] is null");
}

#[test]
fn open_uncommitted_writer_rejects_non_struct_schema() {
    let fixture = writer_fixture();
    let schema = FFI_ArrowSchema::try_from(&DataType::Int32).unwrap();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        schema: (&raw const schema).cast::<c_void>(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "schema import");
}

#[test]
fn open_uncommitted_writer_rejects_unknown_write_mode() {
    let fixture = writer_fixture();
    let mode = CString::new("truncate").unwrap();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        mode: mode.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "invalid write mode");
}

#[test]
fn open_uncommitted_writer_rejects_blank_data_storage_version() {
    let fixture = writer_fixture();
    let version = CString::new("   ").unwrap();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        data_storage_version: version.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "cannot be empty");
}

#[test]
fn open_uncommitted_writer_rejects_invalid_data_storage_version() {
    let fixture = writer_fixture();
    let version = CString::new("v9.9").unwrap();
    clear_last_error();
    let writer = open_uncommitted_writer(OpenWriterArgs {
        data_storage_version: version.as_ptr(),
        ..fixture.args()
    });

    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::DatasetWriteOpen, "invalid data_storage_version");
}

#[test]
fn writer_write_batch_rejects_null_array_on_open_writer() {
    let fixture = writer_fixture();
    let writer = open_committed_writer(fixture.args());
    assert!(!writer.is_null());

    clear_last_error();
    let rc = unsafe { lance_writer_write_batch(writer, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "array is null");
    unsafe { lance_close_writer(writer) };
}

#[test]
fn writer_write_batch_reads_a_misaligned_array() {
    let dir = temp_dir("writer-misaligned-array");
    let fixture = writer_fixture_at(&dir);
    let writer = open_committed_writer(fixture.args());
    assert!(!writer.is_null());

    let schema = Arc::new(Schema::new(vec![Field::new("id", DataType::Int64, true)]));
    let batch =
        RecordBatch::try_new(schema, vec![Arc::new(Int64Array::from(vec![Some(1i64)]))]).unwrap();
    let array: ArrayRef = Arc::new(StructArray::from(batch));
    let data = array.to_data();
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    let pointer = store_misaligned_arrow_array(&mut slots, FFI_ArrowArray::new(&data));

    clear_last_error();
    let rc = unsafe { lance_writer_write_batch(writer, pointer) };

    assert_eq!(rc, 0);
    assert_out_array_is_default(&stored_misaligned_arrow_array(&slots));
    assert_eq!(unsafe { lance_writer_finish(writer) }, 0);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn writer_write_batch_leaves_a_misaligned_array_untouched_on_a_null_handle() {
    let values = Int64Array::from(vec![1i64, 2]);
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    let pointer = store_misaligned_arrow_array(&mut slots, FFI_ArrowArray::new(&values.to_data()));

    clear_last_error();
    let rc = unsafe { lance_writer_write_batch(ptr::null_mut(), pointer) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "writer is null");
    let stored = stored_misaligned_arrow_array(&slots);
    assert!(stored.release.is_some());
    free_stored_arrow_array(stored);
}

fn merge_handle_for_failure(prefix: &str) -> (PathBuf, *mut c_void, *mut c_void) {
    let (dir, dataset) = write_failure_dataset(prefix);
    let path = CString::new(dir.to_string_lossy().to_string()).unwrap();
    let mut merge_handle: *mut c_void = ptr::null_mut();

    clear_last_error();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };

    assert_eq!(rc, 0);
    assert!(!merge_handle.is_null());
    (dir, dataset, merge_handle)
}

#[test]
fn merge_begin_rejects_null_path() {
    let mut merge_handle = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };

    assert_eq!(rc, -1);
    assert!(merge_handle.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");
}

#[test]
fn merge_begin_rejects_an_invalid_utf8_path() {
    let path = invalid_utf8();
    let mut merge_handle = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };

    assert_eq!(rc, -1);
    assert!(merge_handle.is_null());
    assert_last_error_is(ErrorCode::Utf8, "path utf8: ");
}

#[test]
fn merge_begin_rejects_a_null_storage_option_element() {
    let path = CString::new("/hyleon-missing-dataset").unwrap();
    let keys = [CString::new("aws_region").unwrap()];
    let key_ptrs = [keys[0].as_ptr()];
    let value_ptrs: [*const c_char; 1] = [ptr::null()];
    let mut merge_handle = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe {
        lance_merge_begin_with_storage_options(
            path.as_ptr(),
            key_ptrs.as_ptr(),
            value_ptrs.as_ptr(),
            key_ptrs.len(),
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut merge_handle,
        )
    };

    assert_eq!(rc, -1);
    assert!(merge_handle.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "option_values[0] is null");
}

#[test]
fn merge_add_delete_rowids_rejects_null_row_ids_with_a_nonzero_length() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-delete-null-rowids");

    clear_last_error();
    let rc = unsafe { lance_merge_add_delete_rowids(merge_handle, ptr::null(), 1) };

    assert_eq!(rc, -1);
    assert_last_error_is(
        ErrorCode::InvalidArgument,
        "row_ids is null with non-zero length",
    );
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_delete_rowids_rejects_a_length_above_the_isize_max_byte_bound() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-delete-length-bound");
    let row_ids = [0u64];

    clear_last_error();
    let rc = unsafe { lance_merge_add_delete_rowids(merge_handle, row_ids.as_ptr(), usize::MAX) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "isize::MAX byte bound");
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_insert_batch_rejects_a_null_array() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-insert-null-array");

    clear_last_error();
    let rc = unsafe { lance_merge_add_insert_batch(merge_handle, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "array is null");
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_insert_batch_reports_an_ffi_import_failure() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-insert-import");
    let values = Int64Array::from(vec![1i64, 2]);
    let mut ffi_array = FFI_ArrowArray::new(&values.to_data());

    clear_last_error();
    let rc = unsafe {
        lance_merge_add_insert_batch(merge_handle, (&raw mut ffi_array).cast::<c_void>())
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::DatasetMerge, "array import:");
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_insert_batch_reports_a_record_batch_assembly_failure() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-insert-assembly");
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, true),
        Field::new("tag", DataType::Utf8, true),
    ]));
    let batch = RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(vec![Some(1i64), None])),
            Arc::new(StringArray::from(vec![Some("a"), Some("b")])),
        ],
    )
    .unwrap();
    let array: ArrayRef = Arc::new(StructArray::from(batch));
    let mut ffi_array = FFI_ArrowArray::new(&array.to_data());

    clear_last_error();
    let rc = unsafe {
        lance_merge_add_insert_batch(merge_handle, (&raw mut ffi_array).cast::<c_void>())
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::DatasetMerge, "record batch:");
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_insert_batch_reads_a_misaligned_array() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-insert-misaligned");
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]));
    let batch = RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(vec![4i64])),
            Arc::new(StringArray::from(vec!["d"])),
        ],
    )
    .unwrap();
    let array: ArrayRef = Arc::new(StructArray::from(batch));
    let data = array.to_data();
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    let pointer = store_misaligned_arrow_array(&mut slots, FFI_ArrowArray::new(&data));

    clear_last_error();
    let rc = unsafe { lance_merge_add_insert_batch(merge_handle, pointer) };

    assert_eq!(rc, 0);
    assert_out_array_is_default(&stored_misaligned_arrow_array(&slots));
    unsafe {
        lance_merge_abort(merge_handle);
    }
    close_dataset(dataset, dir);
}

#[test]
fn merge_add_insert_batch_leaves_a_misaligned_array_untouched_on_a_null_handle() {
    let values = Int64Array::from(vec![1i64]);
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    let pointer = store_misaligned_arrow_array(&mut slots, FFI_ArrowArray::new(&values.to_data()));

    clear_last_error();
    let rc = unsafe { lance_merge_add_insert_batch(ptr::null_mut(), pointer) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "merge_handle is null");
    let stored = stored_misaligned_arrow_array(&slots);
    assert!(stored.release.is_some());
    free_stored_arrow_array(stored);
}

#[test]
fn merge_finish_uncommitted_rejects_a_null_out_transaction() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-finish-null-out");

    clear_last_error();
    let rc = unsafe { lance_merge_finish_uncommitted(merge_handle, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_transaction is null");
    close_dataset(dataset, dir);
}

#[test]
fn out_parameter_entries_reject_a_misaligned_out_pointer() {
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "the out-parameter must be misaligned so the entry point can be shown to reject \
                  it before writing anything"
    )]
    let out = unsafe { slots.as_mut_ptr().cast::<u8>().add(1) }.cast::<u64>();

    clear_last_error();
    let rc = unsafe { lance_merge_deleted_rowids_count(ptr::null_mut(), out) };

    assert_eq!(rc, -1);
    assert_eq!(slots[0], 0, "a rejected out pointer must not be written");
    assert_last_error_is(ErrorCode::InvalidArgument, "out_count pointer");

    let mut len_slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "the out-parameter must be misaligned so the entry point can be shown to reject \
                  it before writing anything"
    )]
    let out_len = unsafe { len_slots.as_mut_ptr().cast::<u8>().add(1) }.cast::<usize>();

    clear_last_error();
    let frag = unsafe { lance_dataset_list_fragments(ptr::null_mut(), out_len) };

    assert!(frag.is_null());
    assert_eq!(
        len_slots[0], 0,
        "a rejected out pointer must not be written"
    );
    assert_last_error_is(ErrorCode::InvalidArgument, "out_len pointer");
}

#[test]
fn merge_finish_uncommitted_keeps_the_handle_after_a_null_out_transaction() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-finish-keeps-handle");

    clear_last_error();
    let rc = unsafe { lance_merge_finish_uncommitted(merge_handle, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_transaction is null");

    clear_last_error();
    let count = unsafe { lance_merge_add_delete_rowids(merge_handle, ptr::null(), 0) };

    assert_eq!(count, 0, "the handle must survive the rejected call");
    assert_no_last_error();
    unsafe { lance_merge_abort(merge_handle) };
    close_dataset(dataset, dir);
}

#[test]
fn delete_transaction_rejects_a_misaligned_out_deleted_rows() {
    let path = missing_dataset_path("delete-misaligned-out");
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    #[allow(
        clippy::cast_ptr_alignment,
        reason = "the out-parameter must be misaligned so the entry point can be shown to reject \
                  it before writing anything"
    )]
    let out_deleted_rows = unsafe { slots.as_mut_ptr().cast::<u8>().add(1) }.cast::<i64>();
    let mut transaction = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null_mut(),
            &raw mut transaction,
            out_deleted_rows,
        )
    };

    assert_eq!(rc, -1);
    assert_eq!(slots[0], 0, "a rejected out pointer must not be written");
    assert_last_error_is(ErrorCode::InvalidArgument, "out_deleted_rows pointer");
}

#[test]
fn schema_import_rejects_a_misaligned_struct_pointer() {
    let (dir, dataset_handle) =
        write_id_tag_dataset("add-columns-misaligned-schema", &[1], &["a"], false);
    let mut slots = [0u128; MISALIGNED_ARRAY_SLOTS];
    let schema = unsafe { slots.as_mut_ptr().cast::<u8>().add(1) } as *const c_void;
    let expression = CString::new("id + 1").unwrap();
    let expressions = [expression.as_ptr()];

    clear_last_error();
    let rc = unsafe {
        lance_dataset_add_columns(
            dataset_handle,
            schema,
            expressions.as_ptr(),
            expressions.len(),
            1024,
        )
    };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "new_columns_schema pointer");
    close_dataset(dataset_handle, dir);
}

#[test]
fn merge_finish_uncommitted_reports_a_dataset_removed_after_the_handle() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("merge-finish-removed");
    let mut transaction = 7usize as *mut c_void;
    close_dataset(dataset, dir);

    clear_last_error();
    let rc = unsafe { lance_merge_finish_uncommitted(merge_handle, &raw mut transaction) };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error_is(ErrorCode::DatasetNotFound, "not found");
}

fn missing_dataset_path(prefix: &str) -> CString {
    CString::new(
        temp_dir(prefix)
            .join("missing")
            .to_string_lossy()
            .to_string(),
    )
    .unwrap()
}

#[test]
fn open_dataset_returns_dataset_not_found_for_a_missing_path() {
    let path = missing_dataset_path("open-missing-path");

    clear_last_error();
    let dataset = unsafe { lance_open_dataset(path.as_ptr()) };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn open_dataset_with_session_returns_dataset_not_found_for_a_missing_path() {
    let path = missing_dataset_path("open-with-session-missing-path");

    clear_last_error();
    let dataset = unsafe { lance_open_dataset_with_session(path.as_ptr(), ptr::null_mut()) };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn open_dataset_with_storage_options_returns_dataset_not_found_for_a_missing_path() {
    let path = missing_dataset_path("open-storage-options-missing-path");

    clear_last_error();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options(path.as_ptr(), ptr::null(), ptr::null(), 0)
    };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn open_dataset_with_storage_options_and_session_returns_dataset_not_found_for_a_missing_path() {
    let path = missing_dataset_path("open-storage-options-session-missing-path");

    clear_last_error();
    let dataset = unsafe {
        lance_open_dataset_with_storage_options_and_session(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
        )
    };

    assert!(dataset.is_null());
    assert_last_error(ErrorCode::DatasetNotFound);
}

#[test]
fn overwrite_update_returns_dataset_not_found_for_a_missing_path() {
    let path = missing_dataset_path("update-missing-path");
    let column = CString::new("id").unwrap();
    let value_ir = literal_string_expr_ir("updated");
    let columns = [column.as_ptr()];
    let expr_irs = [value_ir.as_ptr()];
    let expr_ir_lens = [value_ir.len()];
    let mut transaction = 7usize as *mut c_void;
    let mut rows_updated = 7u64;

    clear_last_error();
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            columns.as_ptr(),
            expr_irs.as_ptr(),
            expr_ir_lens.as_ptr(),
            1,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_eq!(rows_updated, 0);
    assert_last_error(ErrorCode::DatasetNotFound);
}

fn writer_fixture_at(path: &Path) -> WriterFixture {
    let schema = Schema::new(vec![Field::new("id", DataType::Int64, true)]);
    WriterFixture {
        path: CString::new(path.to_string_lossy().to_string()).unwrap(),
        mode: CString::new("create").unwrap(),
        schema: FFI_ArrowSchema::try_from(&schema).unwrap(),
    }
}

#[test]
fn writer_finish_uncommitted_rejects_committed_writer() {
    let dir = temp_dir("writer-finish-uncommitted-committed");
    let fixture = writer_fixture_at(&dir);
    let writer = open_committed_writer(fixture.args());
    assert!(!writer.is_null());

    let mut transaction = 7usize as *mut c_void;
    clear_last_error();
    let rc = unsafe { lance_writer_finish_uncommitted(writer, &raw mut transaction) };

    assert_eq!(rc, -1);
    assert!(transaction.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "kind does not match");
    assert!(!dir.exists());
}

#[test]
fn writer_finish_rejects_uncommitted_writer() {
    let dir = temp_dir("writer-finish-uncommitted-kind");
    let fixture = writer_fixture_at(&dir);
    let writer = open_uncommitted_writer(fixture.args());
    assert!(!writer.is_null());

    clear_last_error();
    let rc = unsafe { lance_writer_finish(writer) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "kind does not match");
    assert!(!dir.exists());
}

#[test]
fn writer_finish_uncommitted_consumes_writer_when_out_transaction_is_null() {
    let fixture = writer_fixture();
    let writer = open_uncommitted_writer(fixture.args());
    assert!(!writer.is_null());

    clear_last_error();
    let rc = unsafe { lance_writer_finish_uncommitted(writer, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_transaction is null");
}

#[test]
fn merge_finish_uncommitted_consumes_handle_when_out_transaction_is_null() {
    let (dir, dataset, merge_handle) =
        merge_handle_for_failure("merge-finish-null-out-transaction");

    clear_last_error();
    let rc = unsafe { lance_merge_finish_uncommitted(merge_handle, ptr::null_mut()) };

    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "out_transaction is null");
    close_dataset(dataset, &dir);
}

#[test]
fn index_list_schema_reports_the_five_columns_and_rejects_a_null_dataset() {
    let (dir, dataset) = write_id_tag_dataset("index-list-schema", &[1, 2], &["a", "b"], false);

    clear_last_error();
    let handle = unsafe { lance_get_index_list_schema(dataset) };
    assert!(!handle.is_null(), "{}", last_error_message());
    let schema = schema_handle_to_arrow(handle);
    unsafe { lance_free_schema(handle) };

    assert_schema_fields(&schema, &INDEX_LIST_COLUMNS);

    clear_last_error();
    unsafe { lance_free_schema(ptr::null_mut()) };
    assert_no_last_error();

    clear_last_error();
    let handle = unsafe { lance_get_index_list_schema(ptr::null_mut()) };
    assert!(handle.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    close_dataset(dataset, &dir);
}

#[test]
fn index_list_stream_reports_an_empty_list_and_rejects_a_null_dataset() {
    let (dir, dataset) = write_id_tag_dataset("index-list-stream", &[1, 2], &["a", "b"], false);

    clear_last_error();
    let stream = unsafe { lance_create_index_list_stream(dataset) };
    assert!(!stream.is_null(), "{}", last_error_message());

    let mut batch: *mut c_void = ptr::null_mut();
    clear_last_error();
    let rc = unsafe { lance_stream_next(stream, &raw mut batch) };
    assert_eq!(rc, 0, "{}", last_error_message());
    assert!(!batch.is_null());
    let mut out_array = FFI_ArrowArray::empty();
    let mut out_schema = FFI_ArrowSchema::empty();
    let rc = unsafe { lance_batch_to_arrow(batch, &raw mut out_array, &raw mut out_schema) };
    assert_eq!(rc, 0, "{}", last_error_message());
    assert_eq!(out_array.length, 0);
    unsafe { lance_free_batch(batch) };

    let mut batch: *mut c_void = ptr::null_mut();
    clear_last_error();
    let rc = unsafe { lance_stream_next(stream, &raw mut batch) };
    assert_eq!(rc, 1);
    assert!(batch.is_null());
    unsafe { lance_close_stream(stream) };

    clear_last_error();
    unsafe { lance_close_stream(ptr::null_mut()) };
    assert_no_last_error();

    clear_last_error();
    let stream = unsafe { lance_create_index_list_stream(ptr::null_mut()) };
    assert!(stream.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    close_dataset(dataset, &dir);
}

#[test]
fn hybrid_schema_appends_the_three_score_columns_and_rejects_a_null_dataset() {
    let (dir, dataset) = write_id_tag_dataset("hybrid-schema", &[1], &["a"], false);

    clear_last_error();
    let handle = unsafe { lance_get_hybrid_schema(dataset) };
    assert!(!handle.is_null(), "{}", last_error_message());
    let schema = schema_handle_to_arrow(handle);
    unsafe { lance_free_schema(handle) };

    assert_schema_fields(
        &schema,
        &[
            ("id", DataType::Int64, false),
            ("tag", DataType::Utf8, false),
            (crate::constants::DISTANCE_COLUMN, DataType::Float32, true),
            (crate::constants::SCORE_COLUMN, DataType::Float32, true),
            (
                crate::constants::HYBRID_SCORE_COLUMN,
                DataType::Float32,
                true,
            ),
        ],
    );

    clear_last_error();
    let handle = unsafe { lance_get_hybrid_schema(ptr::null_mut()) };
    assert!(handle.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    close_dataset(dataset, &dir);
}

#[test]
fn schema_metadata_export_writes_its_rows_and_rejects_a_null_dataset() {
    let (dir, dataset) = write_json_metadata_dataset("schema-metadata-export");

    clear_last_error();
    let rows = unsafe { lance_dataset_list_schema_metadata(dataset) };
    assert!(!rows.is_null(), "{}", last_error_message());
    let text = take_string(rows);
    assert!(
        text.contains(SCHEMA_METADATA_KEY),
        "unexpected rows: {text}"
    );
    assert!(
        text.contains(SCHEMA_METADATA_VALUE),
        "unexpected rows: {text}"
    );

    clear_last_error();
    let rows = unsafe { lance_dataset_list_schema_metadata(ptr::null_mut()) };
    assert!(rows.is_null());
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    close_dataset(dataset, &dir);
}

#[test]
fn alter_columns_rename_renames_a_column_and_rejects_invalid_arguments() {
    let (dir, dataset) = write_id_tag_dataset("alter-columns-rename", &[1, 2], &["a", "b"], false);
    let path = CString::new("id").unwrap();
    let new_name = CString::new("identifier").unwrap();

    clear_last_error();
    let rc = unsafe {
        lance_dataset_alter_columns_rename(ptr::null_mut(), path.as_ptr(), new_name.as_ptr())
    };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "dataset is null");

    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_rename(dataset, ptr::null(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path is null");

    clear_last_error();
    let rc = unsafe { lance_dataset_alter_columns_rename(dataset, path.as_ptr(), ptr::null()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "new_name is null");

    let missing = CString::new("missing").unwrap();
    clear_last_error();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, missing.as_ptr(), new_name.as_ptr()) };
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::InvalidArgument, "path not found: 'missing'");

    clear_last_error();
    let rc =
        unsafe { lance_dataset_alter_columns_rename(dataset, path.as_ptr(), new_name.as_ptr()) };
    assert_eq!(rc, 0, "{}", last_error_message());

    let handle = unsafe { lance_get_schema_for_scan(dataset) };
    assert!(!handle.is_null(), "{}", last_error_message());
    let schema = schema_handle_to_arrow(handle);
    unsafe { lance_free_schema(handle) };
    assert!(schema.field_with_name("identifier").is_ok());
    assert!(schema.field_with_name("id").is_err());

    close_dataset(dataset, &dir);
}

fn deleted_dataset_call(call: impl FnOnce(*mut c_void) -> i32, what: &str) -> (i32, i32, String) {
    let (dir, dataset) = open_dataset_over_a_deleted_store(what);
    clear_last_error();

    let rc = call(dataset);

    let (code, text) = take_last_error();
    drop(unsafe { Box::from_raw(dataset.cast::<DatasetHandle>()) });
    let _ = std::fs::remove_dir_all(dir);
    (rc, code, text)
}

#[test]
fn create_index_reports_dataset_not_found_after_the_dataset_is_deleted() {
    let (rc, code, text) = deleted_dataset_call(
        |dataset| {
            let columns = [CString::new("id").unwrap()];
            let pointers = columns
                .iter()
                .map(|column| column.as_ptr())
                .collect::<Vec<_>>();
            let index_type = CString::new("btree").unwrap();
            unsafe {
                lance_dataset_create_index(
                    dataset,
                    ptr::null(),
                    pointers.as_ptr(),
                    pointers.len(),
                    index_type.as_ptr(),
                    ptr::null(),
                    0,
                    1,
                )
            }
        },
        "mutation-not-found-create-index",
    );

    assert_eq!(rc, -1);
    assert_eq!(code, ErrorCode::DatasetNotFound as i32, "{text}");
    assert!(text.contains("dataset create_index"), "{text}");
}

#[test]
fn add_columns_reports_dataset_not_found_after_the_dataset_is_deleted() {
    let expression = CString::new("id").unwrap();
    let expressions = [expression.as_ptr()];
    let (rc, code, text) = deleted_dataset_call(
        |dataset| {
            let new_columns = Schema::new(vec![Field::new("extra", DataType::Int64, true)]);
            let mut new_columns = FFI_ArrowSchema::try_from(&new_columns).unwrap();
            unsafe {
                lance_dataset_add_columns(
                    dataset,
                    (&raw mut new_columns).cast::<c_void>(),
                    expressions.as_ptr(),
                    expressions.len(),
                    16,
                )
            }
        },
        "mutation-not-found-add-columns",
    );

    assert_eq!(rc, -1, "{text}");
    assert_eq!(code, ErrorCode::DatasetNotFound as i32, "{text}");
    assert!(text.contains("does not exist at that location"), "{text}");
}

#[test]
fn alter_columns_cast_reports_dataset_not_found_after_the_dataset_is_deleted() {
    let path = CString::new("id").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| {
            let new_type = Schema::new(vec![Field::new("id", DataType::Int32, true)]);
            let mut new_type = FFI_ArrowSchema::try_from(&new_type).unwrap();
            unsafe {
                lance_dataset_alter_columns_cast(
                    dataset,
                    path.as_ptr(),
                    (&raw mut new_type).cast::<c_void>(),
                )
            }
        },
        "mutation-not-found-cast",
    );

    assert_eq!(rc, -1);
    assert_eq!(code, ErrorCode::DatasetNotFound as i32, "{text}");
    assert!(text.contains("does not exist at that location"), "{text}");
}

#[test]
fn drop_columns_republishes_columns_after_the_dataset_is_deleted() {
    let columns = [CString::new("tag").unwrap()];
    let pointers = columns
        .iter()
        .map(|column| column.as_ptr())
        .collect::<Vec<_>>();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe { lance_dataset_drop_columns(dataset, pointers.as_ptr(), pointers.len()) },
        "mutation-not-found-drop-columns",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn alter_columns_rename_republishes_the_schema_after_the_dataset_is_deleted() {
    let path = CString::new("tag").unwrap();
    let new_name = CString::new("label").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe {
            lance_dataset_alter_columns_rename(dataset, path.as_ptr(), new_name.as_ptr())
        },
        "mutation-not-found-rename",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn alter_columns_set_nullable_republishes_the_schema_after_the_dataset_is_deleted() {
    let path = CString::new("tag").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe { lance_dataset_alter_columns_set_nullable(dataset, path.as_ptr(), 1) },
        "mutation-not-found-set-nullable",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn compact_files_republishes_the_manifest_after_the_dataset_is_deleted() {
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe {
            lance_dataset_compact_files_with_options(dataset, ptr::null(), ptr::null_mut())
        },
        "mutation-not-found-compact",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn drop_index_keeps_the_index_not_found_code_after_the_dataset_is_deleted() {
    let index_name = CString::new("missing_index").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe { lance_dataset_drop_index(dataset, index_name.as_ptr()) },
        "mutation-not-found-drop-index",
    );

    assert_eq!(rc, -1);
    assert_eq!(code, ErrorCode::DatasetDropIndex as i32, "{text}");
    assert!(text.contains("dataset drop_index"), "{text}");
}

#[test]
fn optimize_index_keeps_the_module_code_when_there_is_no_index_to_optimize() {
    let index_name = CString::new("missing_index").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe {
            lance_dataset_optimize_index_with_options(
                dataset,
                index_name.as_ptr(),
                ptr::null(),
                ptr::null_mut(),
            )
        },
        "mutation-not-found-optimize-index",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn update_table_metadata_keeps_the_module_code_when_the_commit_succeeds() {
    let key = CString::new("hyleon.test.key").unwrap();
    let value = CString::new("value").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe {
            lance_dataset_update_table_metadata(dataset, key.as_ptr(), value.as_ptr())
        },
        "mutation-not-found-table-metadata",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

#[test]
fn update_field_metadata_keeps_the_module_code_when_the_commit_succeeds() {
    let field = CString::new("id").unwrap();
    let key = CString::new("hyleon.test.field").unwrap();
    let value = CString::new("value").unwrap();
    let (rc, code, text) = deleted_dataset_call(
        |dataset| unsafe {
            lance_dataset_update_field_metadata(
                dataset,
                field.as_ptr(),
                key.as_ptr(),
                value.as_ptr(),
            )
        },
        "mutation-not-found-field-metadata",
    );

    assert_eq!(rc, 0, "{text}");
    assert_eq!(code, 0, "{text}");
}

fn published_status(header: &str, name: &str) -> Option<i32> {
    header.lines().find_map(|line| {
        let mut fields = line.split(['=', ';']).map(str::trim);
        let declarator = fields.next()?;
        if declarator.rsplit(char::is_whitespace).next()? != name {
            return None;
        }
        fields.next()?.parse::<i32>().ok()
    })
}

fn outcome_mapping(body: &str, variant: &str) -> Option<String> {
    let pattern = format!("Self::{variant} => ");
    let start = body.find(&pattern)?;
    let rest = &body[start + pattern.len()..];
    Some(rest.split([',', '\n']).next()?.trim().to_string())
}

fn outcome_code_for(body: &str, header: &str, variant: &str) -> Option<i32> {
    let mapping = outcome_mapping(body, variant)?;
    mapping
        .parse::<i32>()
        .ok()
        .or_else(|| published_status(header, &mapping))
}

fn outcome_codes_are_pinned_by_the_contract_header(body: &str, header: &str) -> Result<(), String> {
    for variant in ["Done", "Empty", "Failed"] {
        let symbol = format!("LANCE_STATUS_{}", variant.to_uppercase());
        let Some(expected) = published_status(header, &symbol) else {
            return Err(format!("the contract header does not publish {symbol}"));
        };
        let Some(actual) = outcome_code_for(body, header, variant) else {
            return Err(format!(
                "the outcome module does not map {variant} to a value"
            ));
        };
        if actual != expected {
            return Err(format!(
                "the {variant} outcome answers {actual} but the contract header publishes \
                 {symbol} = {expected}"
            ));
        }
    }
    Ok(())
}

fn entry_completes_through_outcome(body: &str) -> bool {
    const COMPLETIONS: [&str; 9] = [
        "finish",
        "finished",
        "rejected",
        "status_of",
        "reset",
        "require_out",
        "handle_out",
        "done",
        "to_c_status",
    ];
    body.contains("outcome")
        && COMPLETIONS
            .iter()
            .any(|callee| body.contains(&format!("{callee}(")))
}

#[test]
fn outcome_module_matches_the_contract_header() {
    let body = include_str!("outcome.rs");
    let header = include_str!("../../../../include/hyleon/storage/ffi/lance_ffi.hpp");

    outcome_codes_are_pinned_by_the_contract_header(body, header)
        .expect("the outcome module and the contract header disagree");
}

#[test]
fn outcome_contract_check_catches_a_drifted_status_value() {
    let body = "match self {\n Self::Done => 0,\n Self::Empty => 2,\n Self::Failed => -1,\n }\n";
    let header = "static constexpr int32_t LANCE_STATUS_DONE = 0;\n\
                  static constexpr int32_t LANCE_STATUS_EMPTY = 7;\n\
                  static constexpr int32_t LANCE_STATUS_FAILED = -1;\n";

    let error = outcome_codes_are_pinned_by_the_contract_header(body, header)
        .expect_err("an empty outcome answering 2 while the header publishes 7 must be reported");
    assert!(
        error.contains("LANCE_STATUS_EMPTY"),
        "unexpected report: {error}"
    );
}

#[test]
fn a_three_state_entry_that_skips_the_outcome_module_is_reported() {
    let bare = "ffi_guard!({ to_c_status(inner()) })";
    assert!(!entry_completes_through_outcome(bare));

    let routed = "ffi_guard!({ outcome::status_of(inner()) })";
    assert!(entry_completes_through_outcome(routed));
}

#[test]
fn stream_next_separates_the_end_of_the_stream_from_a_failure() {
    clear_last_error();
    let mut batch: *mut c_void = ptr::null_mut();
    let rc = unsafe { lance_stream_next(ptr::null_mut(), &raw mut batch) };

    assert_eq!(rc, -1);
    assert_ne!(rc, 1, "a failure must not read as the end of the stream");
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    assert!(batch.is_null());
}

#[test]
fn delete_transaction_reports_a_failure_with_an_error_code() {
    let path = missing_dataset_path("outcome-delete-failure");
    let mut transaction: *mut c_void = 7usize as *mut c_void;
    let mut deleted_rows: i64 = -5;

    clear_last_error();
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut deleted_rows,
        )
    };

    assert_eq!(rc, -1);
    assert_ne!(rc, 1, "a failure must not read as an empty delete");
    assert!(transaction.is_null(), "a failure resets the transaction");
    assert_eq!(deleted_rows, 0, "a failure resets the deleted row count");
    assert_ne!(lance_last_error_code(), 0, "a failure sets an error code");
}

#[test]
fn overwrite_update_reports_a_failure_with_an_error_code() {
    let path = missing_dataset_path("outcome-update-failure");
    let mut transaction: *mut c_void = 7usize as *mut c_void;
    let mut rows_updated: u64 = 4;

    clear_last_error();
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null(),
            0,
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            0,
            0,
            0,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };

    assert_eq!(rc, -1);
    assert_ne!(rc, 1, "a failure must not read as an empty update");
    assert!(transaction.is_null(), "a failure resets the transaction");
    assert_eq!(rows_updated, 0, "a failure resets the updated row count");
    assert_ne!(lance_last_error_code(), 0, "a failure sets an error code");
}

#[test]
fn writer_finish_uncommitted_reports_a_failure_with_an_error_code() {
    let mut transaction: *mut c_void = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe { lance_writer_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

    assert_eq!(rc, -1);
    assert_ne!(rc, 1, "a failure must not read as an empty writer finish");
    assert!(transaction.is_null(), "a failure resets the transaction");
    assert_ne!(lance_last_error_code(), 0, "a failure sets an error code");
}

#[test]
fn object_store_read_bytes_separates_failure_from_an_empty_object() {
    let uri = CString::new("file:///hyleon-missing-object").unwrap();
    let mut length = 9usize;

    clear_last_error();
    let data = unsafe {
        lance_object_store_read_bytes(uri.as_ptr(), ptr::null(), ptr::null(), 0, &raw mut length)
    };

    assert!(data.is_null(), "a failed read hands back no buffer");
    assert_eq!(length, 0, "a failed read resets the length");
    assert_ne!(
        lance_last_error_code(),
        0,
        "a failed read sets an error code, so it cannot be read as an empty object"
    );
}

#[test]
fn merge_finish_reports_no_change_without_an_error() {
    let (dir, dataset, merge_handle) = merge_handle_for_failure("outcome-merge-empty");
    let mut transaction: *mut c_void = 7usize as *mut c_void;

    clear_last_error();
    let rc = unsafe { lance_merge_finish_uncommitted(merge_handle, &raw mut transaction) };

    assert_eq!(rc, 1, "an empty merge answers the empty status");
    assert_ne!(rc, -1, "an empty merge is not a failure");
    assert!(
        transaction.is_null(),
        "an empty merge carries no transaction"
    );
    assert_no_last_error();
    unsafe { lance_close_dataset(dataset) };
    let _ = dir;
}

#[test]
fn merge_finish_reports_a_failure_with_an_error_code() {
    clear_last_error();
    let mut transaction: *mut c_void = ptr::null_mut();
    let rc = unsafe { lance_merge_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

    assert_eq!(rc, -1);
    assert_ne!(rc, 0, "a failure must not read as an empty merge");
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    assert!(transaction.is_null());
}

#[test]
fn mem_wal_remove_compacted_sstables_rejects_null_path() {
    clear_last_error();
    let rc = unsafe {
        lance_mem_wal_remove_compacted_sstables(
            ptr::null(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
            ptr::null(),
        )
    };

    assert_eq!(rc, -1);
}
