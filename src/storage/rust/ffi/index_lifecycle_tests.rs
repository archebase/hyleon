use std::ffi::{c_char, c_void, CStr, CString};
use std::path::PathBuf;
use std::ptr;
use std::sync::Arc;

use arrow_array::{FixedSizeListArray, Float32Array, Int64Array, RecordBatch, RecordBatchIterator};
use arrow_schema::{DataType, Field, Schema};
use lance::dataset::{WriteMode, WriteParams};
use lance::Dataset;
use serde_json::{json, Value};

use super::super::index_metadata::{
    lance_dataset_export_index_metadata, lance_free_index_metadata_snapshot,
    LanceTableMetadataSnapshot,
};
use super::super::test_support::{
    close_dataset, take_string, temp_dir, write_numbered_rows_dataset_with_files,
};
use super::super::types::DatasetHandle;
use super::*;
use crate::error::{clear_last_error, lance_last_error_code, lance_last_error_message, ErrorCode};

const VECTOR_DIM: i32 = 4;

fn read_c_string(pointer: *const c_char) -> String {
    assert!(!pointer.is_null());
    unsafe { CStr::from_ptr(pointer) }
        .to_str()
        .unwrap()
        .to_string()
}

fn parse_json_pointer(pointer: *const c_char) -> Value {
    serde_json::from_str(&read_c_string(pointer)).unwrap()
}

fn exported_snapshot(handle: *mut c_void) -> Value {
    let mut snapshot: *mut LanceTableMetadataSnapshot = ptr::null_mut();
    let rc = unsafe { lance_dataset_export_index_metadata(handle, &raw mut snapshot) };
    assert_eq!(rc, 0);
    assert!(!snapshot.is_null());
    let snapshot_ref = unsafe { &*snapshot };
    let fragments = parse_json_pointer(snapshot_ref.fragments_json);
    let mut indices = Vec::new();
    if snapshot_ref.indices_len > 0 {
        let rows =
            unsafe { std::slice::from_raw_parts(snapshot_ref.indices, snapshot_ref.indices_len) };
        for row in rows {
            indices.push(json!({
                "name": read_c_string(row.name),
                "metadata": parse_json_pointer(row.metadata_json),
                "covered_fragments": parse_json_pointer(row.covered_fragments_json),
                "uncovered_fragments": parse_json_pointer(row.uncovered_fragments_json),
                "rows_indexed": row.rows_indexed,
                "size_bytes": row.size_bytes,
            }));
        }
    }
    let snapshot_value = json!({
        "dataset_version": snapshot_ref.dataset_version,
        "fragments": fragments,
        "indices": indices,
    });
    unsafe { lance_free_index_metadata_snapshot(snapshot) };
    snapshot_value
}

fn index_entry<'a>(snapshot: &'a Value, name: &str) -> &'a Value {
    snapshot["indices"]
        .as_array()
        .unwrap()
        .iter()
        .find(|entry| entry["name"].as_str() == Some(name))
        .unwrap_or_else(|| panic!("index {name} is missing from {snapshot}"))
}

fn apply_change(
    handle: *mut c_void,
    index_name: &str,
    column: Option<&str>,
    index_type: Option<&str>,
    params_json: Option<&str>,
    options_json: &str,
    fragments: Option<&[u64]>,
) -> Result<Value, (i32, String)> {
    let name = CString::new(index_name).unwrap();
    let column = column.map(|text| CString::new(text).unwrap());
    let index_type = index_type.map(|text| CString::new(text).unwrap());
    let params_json = params_json.map(|text| CString::new(text).unwrap());
    let options_json = CString::new(options_json).unwrap();
    let (fragment_ptr, fragment_len) = fragments.map_or((ptr::null(), 0), |ids| {
        (
            if ids.is_empty() {
                std::ptr::NonNull::<u64>::dangling().as_ptr().cast_const()
            } else {
                ids.as_ptr()
            },
            ids.len(),
        )
    });
    let column_ptr = column.as_ref().map_or(ptr::null(), |text| text.as_ptr());
    let type_ptr = index_type
        .as_ref()
        .map_or(ptr::null(), |text| text.as_ptr());
    let params_ptr = params_json
        .as_ref()
        .map_or(ptr::null(), |text| text.as_ptr());
    clear_last_error();
    let mut metrics: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        lance_dataset_apply_index_change(
            handle,
            name.as_ptr(),
            column_ptr,
            type_ptr,
            params_ptr,
            options_json.as_ptr(),
            fragment_ptr,
            fragment_len,
            &raw mut metrics,
        )
    };
    if rc != 0 {
        assert!(metrics.is_null());
        let code = lance_last_error_code();
        let message = lance_last_error_message();
        let message = if message.is_null() {
            String::new()
        } else {
            take_string(message)
        };
        return Err((code, message));
    }
    let text = if metrics.is_null() {
        String::from("{}")
    } else {
        take_string(metrics)
    };
    Ok(serde_json::from_str(&text).unwrap())
}

fn write_vector_dataset(
    prefix: &str,
    rows: i64,
    max_rows_per_file: usize,
) -> (PathBuf, *mut c_void) {
    let item = Arc::new(Field::new("item", DataType::Float32, true));
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new(
            "vector",
            DataType::FixedSizeList(Arc::clone(&item), VECTOR_DIM),
            false,
        ),
    ]));
    let ids = Int64Array::from_iter_values(0..rows);
    let mut values = Vec::new();
    for row in 0..rows {
        let row = i16::try_from(row).unwrap();
        for dim in 0..i16::try_from(VECTOR_DIM).unwrap() {
            values.push(f32::from(row * 11 + dim * 5) / 10.0);
        }
    }
    let vectors =
        FixedSizeListArray::new(item, VECTOR_DIM, Arc::new(Float32Array::from(values)), None);
    let batch =
        RecordBatch::try_new(Arc::clone(&schema), vec![Arc::new(ids), Arc::new(vectors)]).unwrap();
    let dir = temp_dir(prefix);
    let uri = dir.to_string_lossy().to_string();
    let reader = RecordBatchIterator::new(vec![Ok(batch)], Arc::clone(&schema));
    let dataset = runtime::block_on(Dataset::write(
        reader,
        uri.as_str(),
        Some(WriteParams {
            mode: WriteMode::Create,
            max_rows_per_file,
            ..WriteParams::default()
        }),
    ))
    .unwrap()
    .unwrap();
    let handle = Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>();
    (dir, handle)
}

#[test]
#[allow(clippy::too_many_lines, clippy::cognitive_complexity)]
fn append_creates_partial_index_and_appends_retaining_old_segments() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-append-lifecycle", 6, 2, false);
    let metrics = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[0, 1]),
    )
    .unwrap();
    assert_eq!(metrics["mode"], "append");
    assert_eq!(metrics["created"].as_bool(), Some(true));
    assert_eq!(metrics["requested_fragments"], json!([0, 1]));
    assert_eq!(metrics["added_fragments"], json!([0, 1]));
    assert_eq!(metrics["skipped_fragments"], json!([]));
    assert_eq!(metrics["segments_before"].as_u64(), Some(0));
    assert_eq!(metrics["segments_after"].as_u64(), Some(1));
    assert_eq!(metrics["tasks"].as_u64(), Some(1));
    assert_eq!(metrics["new_segments"].as_u64(), Some(1));
    assert_eq!(metrics["rows_indexed"].as_u64(), Some(4));
    assert!(
        metrics["dataset_version_after"].as_u64().unwrap()
            > metrics["dataset_version_before"].as_u64().unwrap()
    );
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    assert_eq!(entry["covered_fragments"], json!([0, 1]));
    assert_eq!(entry["uncovered_fragments"], json!([2]));
    assert_eq!(entry["rows_indexed"].as_u64(), Some(4));
    let old_uuid = entry["metadata"]["segments"][0]["uuid"]
        .as_str()
        .unwrap()
        .to_string();
    let first_version = snapshot["dataset_version"].as_u64().unwrap();

    let metrics = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append"}"#,
        Some(&[1, 2, 2]),
    )
    .unwrap();
    assert_eq!(metrics["mode"], "append");
    assert_eq!(metrics["created"].as_bool(), Some(false));
    assert_eq!(metrics["requested_fragments"], json!([1, 2]));
    assert_eq!(metrics["added_fragments"], json!([2]));
    assert_eq!(metrics["skipped_fragments"], json!([1]));
    assert_eq!(metrics["segments_before"].as_u64(), Some(1));
    assert_eq!(metrics["segments_after"].as_u64(), Some(2));
    assert_eq!(metrics["tasks"].as_u64(), Some(1));
    assert_eq!(metrics["new_segments"].as_u64(), Some(1));
    assert_eq!(metrics["removed_segments"].as_u64(), Some(0));
    assert_eq!(metrics["rows_indexed"].as_u64(), Some(6));
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    let segments = entry["metadata"]["segments"].as_array().unwrap();
    assert_eq!(segments.len(), 2);
    assert!(segments
        .iter()
        .any(|segment| segment["uuid"].as_str() == Some(old_uuid.as_str())));
    assert_eq!(entry["covered_fragments"], json!([0, 1, 2]));
    assert_eq!(entry["uncovered_fragments"], json!([]));
    assert!(snapshot["dataset_version"].as_u64().unwrap() > first_version);

    let metrics = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append"}"#,
        Some(&[0, 2]),
    )
    .unwrap();
    assert_eq!(metrics["requested_fragments"], json!([0, 2]));
    assert_eq!(metrics["added_fragments"], json!([]));
    assert_eq!(metrics["skipped_fragments"], json!([0, 2]));
    assert_eq!(metrics["tasks"].as_u64(), Some(0));
    assert_eq!(metrics["new_segments"].as_u64(), Some(0));
    assert_eq!(
        metrics["dataset_version_before"],
        metrics["dataset_version_after"]
    );

    let metrics = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append"}"#,
        Some(&[]),
    )
    .unwrap();
    assert_eq!(metrics["requested_fragments"], json!([]));
    assert_eq!(metrics["added_fragments"], json!([]));
    assert_eq!(metrics["tasks"].as_u64(), Some(0));
    assert_eq!(
        metrics["dataset_version_before"],
        metrics["dataset_version_after"]
    );

    let version_before_error = exported_snapshot(handle)["dataset_version"]
        .as_u64()
        .unwrap();
    let (code, message) = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append"}"#,
        Some(&[9]),
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("fragment_id 9"), "{message}");
    assert_eq!(
        exported_snapshot(handle)["dataset_version"]
            .as_u64()
            .unwrap(),
        version_before_error
    );

    let metrics = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append"}"#,
        None,
    )
    .unwrap();
    assert_eq!(metrics["requested_fragments"], json!([]));
    assert_eq!(metrics["added_fragments"], json!([]));
    assert_eq!(metrics["tasks"].as_u64(), Some(0));
    close_dataset(handle, &dir);
}

#[test]
fn append_with_max_rows_per_segment_builds_multiple_segments() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-append-group", 6, 2, false);
    apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[0]),
    )
    .unwrap();
    let metrics = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append","max_rows_per_segment":2}"#,
        Some(&[1, 2]),
    )
    .unwrap();
    assert_eq!(metrics["tasks"].as_u64(), Some(2));
    assert_eq!(metrics["new_segments"].as_u64(), Some(2));
    assert_eq!(metrics["segments_before"].as_u64(), Some(1));
    assert_eq!(metrics["segments_after"].as_u64(), Some(3));
    assert_eq!(metrics["rows_indexed"].as_u64(), Some(6));
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    let segments = entry["metadata"]["segments"].as_array().unwrap();
    assert_eq!(segments.len(), 3);
    let mut fragment_sets: Vec<Vec<u64>> = segments
        .iter()
        .map(|segment| {
            segment["fragment_ids"]
                .as_array()
                .unwrap()
                .iter()
                .map(|id| id.as_u64().unwrap())
                .collect()
        })
        .collect();
    fragment_sets.sort();
    assert_eq!(fragment_sets, vec![vec![0], vec![1], vec![2]]);
    close_dataset(handle, &dir);
}

#[test]
fn create_with_max_rows_per_segment_groups_fragments_into_segments() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-create-group", 6, 2, false);
    let metrics = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create","max_rows_per_segment":4}"#,
        None,
    )
    .unwrap();
    assert_eq!(metrics["mode"], "create");
    assert_eq!(metrics["created"].as_bool(), Some(true));
    assert_eq!(metrics["tasks"].as_u64(), Some(2));
    assert_eq!(metrics["new_segments"].as_u64(), Some(2));
    assert_eq!(metrics["segments_after"].as_u64(), Some(2));
    assert_eq!(metrics["rows_indexed"].as_u64(), Some(6));
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    let segments = entry["metadata"]["segments"].as_array().unwrap();
    assert_eq!(segments.len(), 2);
    let mut fragment_sets: Vec<Vec<u64>> = segments
        .iter()
        .map(|segment| {
            segment["fragment_ids"]
                .as_array()
                .unwrap()
                .iter()
                .map(|id| id.as_u64().unwrap())
                .collect()
        })
        .collect();
    fragment_sets.sort();
    assert_eq!(fragment_sets, vec![vec![0, 1], vec![2]]);
    assert_eq!(entry["covered_fragments"], json!([0, 1, 2]));
    assert_eq!(entry["uncovered_fragments"], json!([]));
    close_dataset(handle, &dir);
}

#[test]
fn create_replace_removes_old_segments_and_rejects_duplicate_name() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-create-replace", 4, 2, false);
    apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create"}"#,
        None,
    )
    .unwrap();
    let (code, message) = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create","replace":false}"#,
        None,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::DatasetCreateIndex as i32);
    assert!(message.contains("already exists"), "{message}");
    let metrics = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create","replace":true}"#,
        None,
    )
    .unwrap();
    assert_eq!(metrics["created"].as_bool(), Some(false));
    assert_eq!(metrics["segments_before"].as_u64(), Some(1));
    assert_eq!(metrics["segments_after"].as_u64(), Some(1));
    assert_eq!(metrics["removed_segments"].as_u64(), Some(1));
    assert_eq!(metrics["new_segments"].as_u64(), Some(1));
    assert_eq!(metrics["rows_indexed"].as_u64(), Some(4));
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    assert_eq!(entry["covered_fragments"], json!([0, 1]));
    assert_eq!(entry["uncovered_fragments"], json!([]));
    close_dataset(handle, &dir);
}

#[test]
#[allow(clippy::too_many_lines)]
fn merge_scalar_segments_and_retrain_vector_index() {
    let (dir, handle) = write_numbered_rows_dataset_with_files("hyleon-ffi-merge", 6, 2, false);
    let create = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create","max_rows_per_segment":2}"#,
        None,
    )
    .unwrap();
    assert_eq!(create["segments_after"].as_u64(), Some(3));
    let merge = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"merge","num_indices_to_merge":3}"#,
        None,
    )
    .unwrap();
    assert_eq!(merge["mode"], "merge");
    assert_eq!(merge["created"].as_bool(), Some(false));
    assert_eq!(merge["num_indices_to_merge"].as_u64(), Some(3));
    assert_eq!(merge["segments_before"].as_u64(), Some(3));
    assert_eq!(merge["removed_segments"].as_u64(), Some(3));
    assert_eq!(merge["new_segments"].as_u64(), Some(1));
    assert_eq!(merge["segments_after"].as_u64(), Some(1));
    assert_eq!(merge["rows_indexed"].as_u64(), Some(6));
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "id_idx");
    assert_eq!(entry["covered_fragments"], json!([0, 1, 2]));
    close_dataset(handle, &dir);

    let (dir, handle) = write_vector_dataset("hyleon-ffi-retrain", 64, 16);
    let create = apply_change(
        handle,
        "vec_idx",
        Some("vector"),
        Some("IVF_FLAT"),
        Some(r#"{"num_partitions":2,"ivf_sample_rate":8}"#),
        r#"{"mode":"create","max_rows_per_segment":32}"#,
        None,
    )
    .unwrap();
    assert_eq!(create["created"].as_bool(), Some(true));
    assert!(create["segments_after"].as_u64().unwrap() >= 1);
    let version_before = exported_snapshot(handle)["dataset_version"]
        .as_u64()
        .unwrap();
    let retrain = apply_change(
        handle,
        "vec_idx",
        None,
        None,
        None,
        r#"{"mode":"retrain"}"#,
        None,
    )
    .unwrap();
    assert_eq!(retrain["mode"], "retrain");
    assert_eq!(retrain["created"].as_bool(), Some(false));
    assert_eq!(retrain["rows_indexed"].as_u64(), Some(64));
    assert!(retrain["removed_segments"].as_u64().unwrap() >= 1);
    assert!(retrain["new_segments"].as_u64().unwrap() >= 1);
    assert!(retrain["dataset_version_after"].as_u64().unwrap() > version_before);
    let snapshot = exported_snapshot(handle);
    let entry = index_entry(&snapshot, "vec_idx");
    assert_eq!(entry["covered_fragments"], json!([0, 1, 2, 3]));
    assert_eq!(entry["uncovered_fragments"], json!([]));
    apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"create"}"#,
        None,
    )
    .unwrap();
    let (code, message) = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"retrain"}"#,
        None,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("only supported for vector"), "{message}");
    close_dataset(handle, &dir);
}

#[test]
fn options_accept_null_fields_and_record_transaction_properties() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-transaction-props", 4, 2, false);
    let metrics = apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append","replace":null,"train":null,"index_uuid":null,"transaction_properties":{"job_id":"job-1"},"max_rows_per_task":null,"max_rows_per_segment":null,"num_indices_to_merge":null,"enable_partition_rebalancing":null,"max_rows_to_consolidate":null,"segments_to_consolidate":null}"#,
        Some(&[0]),
    )
    .unwrap();
    assert_eq!(metrics["created"].as_bool(), Some(true));
    assert_eq!(metrics["segments_after"].as_u64(), Some(1));
    let handle_ref = unsafe { &*(handle as *const DatasetHandle) };
    let dataset = handle_ref.dataset_arc();
    let transaction = runtime::block_on(dataset.read_transaction())
        .unwrap()
        .unwrap()
        .unwrap();
    let properties = transaction.transaction_properties.unwrap();
    assert_eq!(properties.get("job_id").map(String::as_str), Some("job-1"));
    let (code, message) = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"append","unknown_option":1}"#,
        None,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("unknown field"), "{message}");
    close_dataset(handle, &dir);
}

#[test]
#[allow(clippy::too_many_lines)]
fn rejects_mismatched_definitions_missing_fragments_and_invalid_modes() {
    let (dir, handle) =
        write_numbered_rows_dataset_with_files("hyleon-ffi-invalid-change", 4, 2, false);
    apply_change(
        handle,
        "id_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[0]),
    )
    .unwrap();
    let (code, message) = apply_change(
        handle,
        "id_idx",
        Some("tag"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[1]),
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("keyed on id"), "{message}");
    let (code, message) = apply_change(
        handle,
        "id_idx",
        None,
        Some("BITMAP"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[1]),
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(
        message.contains("does not match existing index"),
        "{message}"
    );
    let (code, message) = apply_change(
        handle,
        "id_idx",
        None,
        None,
        None,
        r#"{"mode":"bogus"}"#,
        None,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(
        message.contains("unsupported index change mode"),
        "{message}"
    );
    let (code, message) = apply_change(
        handle,
        "missing_idx",
        None,
        None,
        None,
        r#"{"mode":"merge"}"#,
        None,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("does not exist"), "{message}");
    let (code, message) = apply_change(
        handle,
        "new_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[]),
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("at least one fragment"), "{message}");
    let (code, message) = apply_change(
        handle,
        "new_idx",
        Some("id"),
        Some("BTREE"),
        None,
        r#"{"mode":"append"}"#,
        Some(&[99]),
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("fragment_id 99"), "{message}");
    close_dataset(handle, &dir);
}

#[test]
fn common_option_validation_matches_each_mode_rule() {
    let replace = ApplyIndexChangeOptionsInput {
        replace: Some(true),
        ..Default::default()
    };
    for mode in ["append", "merge", "retrain", "consolidate"] {
        let message = validate_index_change_common_options(mode, &replace, true)
            .unwrap_err()
            .message;
        assert!(
            message.contains("replace is only valid for mode='create'"),
            "{message}"
        );
    }
    assert!(validate_index_change_common_options("create", &replace, true).is_ok());

    let train = ApplyIndexChangeOptionsInput {
        train: Some(false),
        ..Default::default()
    };
    for mode in ["merge", "retrain", "consolidate"] {
        let message = validate_index_change_common_options(mode, &train, false)
            .unwrap_err()
            .message;
        assert!(
            message.contains(&format!("train is not valid for mode='{mode}'")),
            "{message}"
        );
    }
    assert!(validate_index_change_common_options("create", &train, false).is_ok());
    assert!(validate_index_change_common_options("append", &train, false).is_ok());
}

#[test]
fn mode_option_validation_matches_each_mode_rule() {
    let base = ApplyIndexChangeOptionsInput::default();
    let train = ApplyIndexChangeOptionsInput {
        train: Some(false),
        ..Default::default()
    };
    let message = validate_index_change_mode_options("append", &train, true, None, None, None)
        .unwrap_err()
        .message;
    assert!(
        message.contains("train=false is only valid when append creates a new index"),
        "{message}"
    );
    assert!(validate_index_change_mode_options("append", &train, false, None, None, None).is_ok());

    for mode in ["create", "append", "retrain", "consolidate"] {
        let message = validate_index_change_mode_options(mode, &base, false, Some(2), None, None)
            .unwrap_err()
            .message;
        assert!(
            message.contains("num_indices_to_merge is only valid for mode='merge'"),
            "{message}"
        );
    }
    assert!(validate_index_change_mode_options("merge", &base, false, Some(2), None, None).is_ok());

    let rebalance = ApplyIndexChangeOptionsInput {
        enable_partition_rebalancing: Some(true),
        ..Default::default()
    };
    for mode in ["create", "append", "consolidate"] {
        let message = validate_index_change_mode_options(mode, &rebalance, false, None, None, None)
            .unwrap_err()
            .message;
        assert!(
            message.contains(&format!(
                "enable_partition_rebalancing is not valid for mode='{mode}'"
            )),
            "{message}"
        );
    }
    assert!(
        validate_index_change_mode_options("merge", &rebalance, false, None, None, None).is_ok()
    );
    assert!(
        validate_index_change_mode_options("retrain", &rebalance, false, None, None, None).is_ok()
    );

    let consolidate = ApplyIndexChangeOptionsInput {
        segments_to_consolidate: Some(vec![]),
        ..Default::default()
    };
    for mode in ["create", "append", "merge", "retrain"] {
        let message =
            validate_index_change_mode_options(mode, &consolidate, false, None, None, None)
                .unwrap_err()
                .message;
        assert!(
            message.contains("consolidate options are only valid for mode='consolidate'"),
            "{message}"
        );
    }
    let message =
        validate_index_change_mode_options("consolidate", &consolidate, false, None, None, None)
            .unwrap_err()
            .message;
    assert!(
        message.contains("segments_to_consolidate must be non-empty"),
        "{message}"
    );

    let both = ApplyIndexChangeOptionsInput {
        segments_to_consolidate: Some(vec!["uuid".to_string()]),
        ..Default::default()
    };
    let message =
        validate_index_change_mode_options("consolidate", &both, false, None, Some(1), None)
            .unwrap_err()
            .message;
    assert!(message.contains("mutually exclusive"), "{message}");
    let message = validate_index_change_mode_options("consolidate", &base, false, None, None, None)
        .unwrap_err()
        .message;
    assert!(
        message.contains("consolidate requires max_rows_to_consolidate or segments_to_consolidate"),
        "{message}"
    );
    let message =
        validate_index_change_mode_options("consolidate", &base, false, None, Some(1), Some(2))
            .unwrap_err()
            .message;
    assert!(
        message.contains("max_rows_per_segment cannot be combined with max_rows_to_consolidate"),
        "{message}"
    );
    assert!(
        validate_index_change_mode_options("consolidate", &base, false, None, Some(1), None)
            .is_ok()
    );
}
