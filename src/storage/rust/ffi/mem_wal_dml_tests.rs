use std::ffi::{c_char, c_void, CString};
use std::ptr;
use std::sync::Arc;

use arrow_array::{Int64Array, RecordBatch, StringArray};
use lance::Dataset;

use crate::ffi::dataset::lance_delete_transaction_with_storage_options;
use crate::ffi::mem_wal::lance_dataset_mem_wal_initialize;
use crate::ffi::outcome::{LANCE_STATUS_DONE, LANCE_STATUS_EMPTY};
use crate::ffi::test_support::{
    close_dataset_ptr, equality_filter_ir, mem_wal_writer_close, mem_wal_writer_flush,
    mem_wal_writer_put, no_pk_options, open_writer, row_batch, take_last_error,
    write_id_tag_dataset, TempDir,
};
use crate::ffi::types::DatasetHandle;
use crate::ffi::update::lance_overwrite_update_transaction_with_irs_and_storage_options;
use crate::ffi::write::{lance_commit_transaction_with_storage_options, lance_free_transaction};
use crate::ir_encode::push_len_prefixed;
use crate::runtime;

fn create_mem_wal_table(
    prefix: &str,
    ids: &[i64],
    tags: &[&str],
    options: &serde_json::Value,
) -> (TempDir, String, *mut c_void) {
    let (dir, handle) = write_id_tag_dataset(prefix, ids, tags, false);
    let temp = TempDir::from_path(dir);
    let text = CString::new(options.to_string()).unwrap();
    let rc = unsafe { lance_dataset_mem_wal_initialize(handle, text.as_ptr()) };
    assert_eq!(rc, 0, "{:?}", take_last_error());
    let uri = temp.uri();
    (temp, uri, handle)
}

fn seed_generations(handle: *mut c_void, generations: &[(&[i64], &str)]) {
    let writer = open_writer(handle);
    for (ids, tag_prefix) in generations {
        assert_eq!(
            mem_wal_writer_put(writer, row_batch(ids, tag_prefix)),
            0,
            "{:?}",
            take_last_error()
        );
        assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    }
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
}

fn pk_options(sharding: &serde_json::Value) -> serde_json::Value {
    serde_json::json!({
        "sharding": sharding,
        "primary_key_columns": ["id"],
        "writer_config_defaults": {
            "durable_write": false,
            "max_wal_flush_interval_ms": 10
        }
    })
}

fn column_payload(name: &str) -> Vec<u8> {
    let mut payload = vec![1u8];
    payload.extend_from_slice(&1u32.to_le_bytes());
    push_len_prefixed(&mut payload, name.as_bytes());
    payload
}

fn literal_i64_payload(value: i64) -> Vec<u8> {
    let mut payload = vec![2u8, 2u8];
    payload.extend_from_slice(&value.to_le_bytes());
    payload
}

fn literal_string_payload(value: &str) -> Vec<u8> {
    let mut payload = vec![2u8, 6u8];
    push_len_prefixed(&mut payload, value.as_bytes());
    payload
}

fn filter_eq_int(column: &str, value: i64) -> Vec<u8> {
    let mut ir = b"LFT1".to_vec();
    ir.push(5);
    ir.push(0);
    push_len_prefixed(&mut ir, &column_payload(column));
    push_len_prefixed(&mut ir, &literal_i64_payload(value));
    ir
}

fn expr_string_literal(value: &str) -> Vec<u8> {
    let mut ir = b"LUE1".to_vec();
    ir.extend(literal_string_payload(value));
    ir
}

fn expr_i64_literal(value: i64) -> Vec<u8> {
    let mut ir = b"LUE1".to_vec();
    ir.extend(literal_i64_payload(value));
    ir
}

fn expr_column_add_i64(column: &str, value: i64) -> Vec<u8> {
    let mut ir = b"LUE1".to_vec();
    ir.push(4);
    ir.push(1);
    push_len_prefixed(&mut ir, &column_payload(column));
    push_len_prefixed(&mut ir, &literal_i64_payload(value));
    ir
}

fn call_delete(uri: &str, filter: Option<&[u8]>) -> (i32, *mut c_void, i64) {
    let path = CString::new(uri).unwrap();
    let (filter_ptr, filter_len) =
        filter.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut deleted_rows: i64 = 0;
    let rc = unsafe {
        lance_delete_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            filter_ptr,
            filter_len,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut deleted_rows,
        )
    };
    (rc, transaction, deleted_rows)
}

fn call_update(
    uri: &str,
    predicate: Option<&[u8]>,
    sets: &[(&str, &[u8])],
) -> (i32, *mut c_void, u64) {
    let path = CString::new(uri).unwrap();
    let columns: Vec<CString> = sets
        .iter()
        .map(|(name, _)| CString::new(*name).unwrap())
        .collect();
    let column_ptrs: Vec<*const c_char> = columns.iter().map(|column| column.as_ptr()).collect();
    let expr_ptrs: Vec<*const u8> = sets.iter().map(|(_, ir)| ir.as_ptr()).collect();
    let expr_lens: Vec<usize> = sets.iter().map(|(_, ir)| ir.len()).collect();
    let (predicate_ptr, predicate_len) =
        predicate.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    let mut transaction: *mut c_void = ptr::null_mut();
    let mut rows_updated: u64 = 0;
    let rc = unsafe {
        lance_overwrite_update_transaction_with_irs_and_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            predicate_ptr,
            predicate_len,
            column_ptrs.as_ptr(),
            expr_ptrs.as_ptr(),
            expr_lens.as_ptr(),
            sets.len(),
            1024 * 1024,
            1024,
            90 * 1024 * 1024 * 1024,
            ptr::null_mut(),
            &raw mut transaction,
            &raw mut rows_updated,
        )
    };
    (rc, transaction, rows_updated)
}

fn commit_transaction(uri: &str, transaction: *mut c_void) -> i32 {
    let path = CString::new(uri).unwrap();
    unsafe {
        lance_commit_transaction_with_storage_options(
            path.as_ptr(),
            ptr::null(),
            ptr::null(),
            0,
            ptr::null_mut(),
            transaction,
        )
    }
}

fn sorted_rows(batch: &RecordBatch) -> Vec<(i64, String)> {
    let ids = batch
        .column_by_name("id")
        .expect("id column")
        .as_any()
        .downcast_ref::<Int64Array>()
        .unwrap();
    let tags = batch
        .column_by_name("tag")
        .expect("tag column")
        .as_any()
        .downcast_ref::<StringArray>()
        .unwrap();
    let mut rows: Vec<(i64, String)> = (0..batch.num_rows())
        .map(|row| (ids.value(row), tags.value(row).to_string()))
        .collect();
    rows.sort();
    rows
}

fn scan_lsm(uri: &str) -> Vec<(i64, String)> {
    let dataset = Arc::new(runtime::block_on(Dataset::open(uri)).unwrap().unwrap());
    let batch =
        super::super::mem_wal_read::scan_mem_wal_data(dataset, None, None, None, None).unwrap();
    sorted_rows(&batch)
}

fn scan_base(uri: &str) -> Vec<(i64, String)> {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    let batch = runtime::block_on(async {
        let mut scanner = dataset.scan();
        scanner.project(&["id", "tag"]).unwrap();
        scanner.try_into_batch().await.unwrap()
    })
    .unwrap();
    sorted_rows(&batch)
}

fn rows(entries: &[(i64, &str)]) -> Vec<(i64, String)> {
    entries
        .iter()
        .map(|(id, tag)| (*id, (*tag).to_string()))
        .collect()
}

#[test]
fn primary_key_delete_commits_pending_tombstones_and_reports_matched_rows() {
    let (temp, uri, handle) = create_mem_wal_table(
        "delete-pk",
        &[1, 2, 3, 4],
        &["base-1", "base-2", "base-3", "base-4"],
        &pk_options(&serde_json::json!({"kind": "unsharded"})),
    );
    seed_generations(handle, &[(&[2, 5], "gen1"), (&[6], "gen2")]);
    close_dataset_ptr(handle);
    assert_eq!(
        scan_lsm(&uri),
        rows(&[
            (1, "base-1"),
            (2, "gen1-2"),
            (3, "base-3"),
            (4, "base-4"),
            (5, "gen1-5"),
            (6, "gen2-6"),
        ])
    );

    let filter = filter_eq_int("id", 3);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert_eq!(deleted_rows, 1);
    assert!(super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_lsm(&uri),
        rows(&[
            (1, "base-1"),
            (2, "gen1-2"),
            (4, "base-4"),
            (5, "gen1-5"),
            (6, "gen2-6"),
        ])
    );

    let filter = filter_eq_int("id", 999);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_EMPTY);
    assert!(transaction.is_null());
    assert_eq!(deleted_rows, 0);

    let (rc, transaction, deleted_rows) = call_delete(&uri, None);
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert_eq!(deleted_rows, 5);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert!(scan_lsm(&uri).is_empty());
    drop(temp);
}

#[test]
fn primary_key_delete_rollback_leaves_rows_intact() {
    let (temp, uri, handle) = create_mem_wal_table(
        "delete-rollback",
        &[1, 2],
        &["base-1", "base-2"],
        &pk_options(&serde_json::json!({"kind": "unsharded"})),
    );
    seed_generations(handle, &[(&[3], "gen1")]);
    close_dataset_ptr(handle);

    let filter = filter_eq_int("id", 2);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert_eq!(deleted_rows, 1);
    assert!(super::super::mem_wal_txn::is_pending(transaction));
    unsafe { lance_free_transaction(transaction) };
    assert!(!super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(
        scan_lsm(&uri),
        rows(&[(1, "base-1"), (2, "base-2"), (3, "gen1-3")])
    );
    drop(temp);
}

#[test]
fn primary_key_update_updates_matching_rows_and_keeps_omitted_columns() {
    let (temp, uri, handle) = create_mem_wal_table(
        "update-pk",
        &[1, 2, 3],
        &["base-1", "base-2", "base-3"],
        &pk_options(&serde_json::json!({"kind": "unsharded"})),
    );
    seed_generations(handle, &[(&[2, 5], "gen1")]);
    close_dataset_ptr(handle);

    let predicate = equality_filter_ir("tag", "gen1-5");
    let value = expr_string_literal("updated-5");
    let (rc, transaction, updated_rows) = call_update(&uri, Some(&predicate), &[("tag", &value)]);
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert_eq!(updated_rows, 1);
    assert!(super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_lsm(&uri),
        rows(&[
            (1, "base-1"),
            (2, "gen1-2"),
            (3, "base-3"),
            (5, "updated-5"),
        ])
    );

    let predicate = filter_eq_int("id", 999);
    let value = expr_string_literal("never");
    let (rc, transaction, updated_rows) = call_update(&uri, Some(&predicate), &[("tag", &value)]);
    assert_eq!(rc, LANCE_STATUS_EMPTY);
    assert!(transaction.is_null());
    assert_eq!(updated_rows, 0);
    drop(temp);
}

#[test]
fn primary_key_update_changing_primary_key_replaces_old_key() {
    let (temp, uri, handle) = create_mem_wal_table(
        "update-pk-change",
        &[1, 2, 3],
        &["base-1", "base-2", "base-3"],
        &pk_options(&serde_json::json!({"kind": "unsharded"})),
    );
    seed_generations(handle, &[(&[4], "gen1")]);
    close_dataset_ptr(handle);

    let predicate = filter_eq_int("id", 1);
    let value = expr_column_add_i64("id", 100);
    let (rc, transaction, updated_rows) = call_update(&uri, Some(&predicate), &[("id", &value)]);
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert_eq!(updated_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_lsm(&uri),
        rows(&[(2, "base-2"), (3, "base-3"), (4, "gen1-4"), (101, "base-1"),])
    );

    let predicate = filter_eq_int("id", 2);
    let new_id = expr_i64_literal(202);
    let new_tag = expr_string_literal("moved");
    let (rc, transaction, updated_rows) = call_update(
        &uri,
        Some(&predicate),
        &[("id", &new_id), ("tag", &new_tag)],
    );
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert_eq!(updated_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_lsm(&uri),
        rows(&[
            (3, "base-3"),
            (4, "gen1-4"),
            (101, "base-1"),
            (202, "moved"),
        ])
    );
    drop(temp);
}

#[test]
fn bucket_sharded_delete_routes_keys_with_the_sharding_column() {
    let (temp, uri, handle) = create_mem_wal_table(
        "delete-bucket",
        &[1, 2, 3, 4],
        &["a", "b", "c", "d"],
        &pk_options(&serde_json::json!({
            "kind": "bucket",
            "column": "tag",
            "num_buckets": 4
        })),
    );
    seed_generations(handle, &[(&[5, 6], "wal")]);
    close_dataset_ptr(handle);

    let filter = filter_eq_int("id", 5);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert_eq!(deleted_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_lsm(&uri),
        rows(&[(1, "a"), (2, "b"), (3, "c"), (4, "d"), (6, "wal-6"),])
    );
    drop(temp);
}

#[test]
fn no_primary_key_mem_wal_delete_and_update_compact_to_base() {
    let (temp, uri, handle) = create_mem_wal_table(
        "fallback",
        &[1, 2, 3],
        &["base-1", "base-2", "base-3"],
        &no_pk_options(),
    );
    seed_generations(handle, &[(&[4, 5], "wal")]);
    close_dataset_ptr(handle);
    assert_eq!(
        scan_base(&uri),
        rows(&[(1, "base-1"), (2, "base-2"), (3, "base-3")])
    );

    let filter = filter_eq_int("id", 4);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert!(!super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(deleted_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_base(&uri),
        rows(&[(1, "base-1"), (2, "base-2"), (3, "base-3"), (5, "wal-5"),])
    );

    let predicate = filter_eq_int("id", 5);
    let value = expr_string_literal("updated-5");
    let (rc, transaction, updated_rows) = call_update(&uri, Some(&predicate), &[("tag", &value)]);
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert!(!super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(updated_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        scan_base(&uri),
        rows(&[
            (1, "base-1"),
            (2, "base-2"),
            (3, "base-3"),
            (5, "updated-5"),
        ])
    );

    let filter = filter_eq_int("id", 999);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_EMPTY);
    assert!(transaction.is_null());
    assert_eq!(deleted_rows, 0);
    drop(temp);
}

#[test]
fn non_mem_wal_table_keeps_base_delete_and_update() {
    let (dir, handle) = write_id_tag_dataset(
        "hyleon-mem-wal-dml-plain",
        &[1, 2, 3],
        &["a", "b", "c"],
        false,
    );
    let temp = TempDir::from_path(dir);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
    let uri = temp.uri();

    let filter = filter_eq_int("id", 2);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert!(!super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(deleted_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(scan_base(&uri), rows(&[(1, "a"), (3, "c")]));

    let predicate = filter_eq_int("id", 1);
    let value = expr_string_literal("x");
    let (rc, transaction, updated_rows) = call_update(&uri, Some(&predicate), &[("tag", &value)]);
    assert_eq!(rc, LANCE_STATUS_DONE, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    assert!(!super::super::mem_wal_txn::is_pending(transaction));
    assert_eq!(updated_rows, 1);
    assert_eq!(
        commit_transaction(&uri, transaction),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(scan_base(&uri), rows(&[(1, "x"), (3, "c")]));

    let filter = filter_eq_int("id", 99);
    let (rc, transaction, deleted_rows) = call_delete(&uri, Some(&filter));
    assert_eq!(rc, LANCE_STATUS_EMPTY);
    assert!(transaction.is_null());
    assert_eq!(deleted_rows, 0);
    drop(temp);
}
