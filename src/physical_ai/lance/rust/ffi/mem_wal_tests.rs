use std::ffi::{c_char, c_void, CStr};
use std::ptr;
use std::sync::Arc;

use arrow_array::{Int64Array, RecordBatch, RecordBatchIterator, StringArray};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::{DatasetMemWalExt, LsmScanner, ShardManifestStore, ShardSnapshot};
use lance::dataset::{WriteMode, WriteParams};
use lance::Dataset;

use super::mem_wal_writer::*;
use super::*;
use crate::error::ErrorCode;
use crate::ffi::test_support::{
    assert_last_error_is, close_dataset_ptr, dataset_handle_ptr, ids_of, keys_batch,
    lance_mem_wal_initialize, mem_wal_writer_close, mem_wal_writer_delete, mem_wal_writer_flush,
    mem_wal_writer_put, open_writer_with_options, row_batch, table_schema, take_last_error,
    TempDir,
};
use crate::runtime;

fn write_base(uri: &str, ids: &[i64]) -> Dataset {
    let schema = table_schema();
    let tags: Vec<String> = ids.iter().map(|id| format!("base-{id}")).collect();
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(ids.to_vec())),
            Arc::new(StringArray::from(tags)),
        ],
    )
    .unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)], schema);
    runtime::block_on(Dataset::write(
        reader,
        uri,
        Some(WriteParams {
            mode: WriteMode::Create,
            ..Default::default()
        }),
    ))
    .unwrap()
    .unwrap()
}

fn status_text(dataset: *mut c_void) -> String {
    let mut out: *mut c_char = ptr::null_mut();
    let rc = unsafe { lance_dataset_mem_wal_status(dataset, &raw mut out) };
    assert_eq!(rc, 0, "{:?}", take_last_error());
    let text = unsafe { CStr::from_ptr(out) }
        .to_string_lossy()
        .into_owned();
    unsafe { crate::error::lance_free_string(out) };
    text
}

fn status(dataset: *mut c_void) -> serde_json::Value {
    serde_json::from_str(&status_text(dataset)).unwrap()
}

fn read_lsm(uri: &str, pk_columns: &[&str]) -> RecordBatch {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let shard_ids = runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap();
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
    let mut snapshots = Vec::new();
    for shard_id in shard_ids {
        let manifest_store = ShardManifestStore::new(
            Arc::clone(&store),
            &location.path,
            &details.dir_id,
            shard_id,
            2,
        );
        let manifest = runtime::block_on(manifest_store.latest())
            .unwrap()
            .unwrap()
            .expect("shard manifest");
        let mut snapshot = ShardSnapshot::new(manifest.shard_id)
            .with_spec_id(manifest.shard_spec_id)
            .with_current_generation(manifest.current_generation);
        for sstable in &manifest.sstables {
            snapshot = snapshot.with_sstable(sstable.generation, sstable.path.clone());
        }
        snapshots.push(snapshot);
    }
    let pk_columns: Vec<String> = pk_columns.iter().map(|name| (*name).to_string()).collect();
    let scanner = LsmScanner::new(Arc::new(dataset), snapshots, pk_columns)
        .with_mem_wal_dir_id(&details.dir_id);
    runtime::block_on(scanner.try_into_batch())
        .unwrap()
        .unwrap()
}

fn shard_count(uri: &str) -> usize {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap()
        .len()
}

#[test]
fn status_reports_disabled_and_enabled() {
    let dir = TempDir::new("status");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(status_text(handle), "{\"enabled\":false}");
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({"sharding": {"kind": "unsharded"}})
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let status = status(handle);
    assert_eq!(status["enabled"], true);
    assert!(!status["dir_id"].as_str().unwrap().is_empty());
    assert_eq!(status["num_shards"], 1);
    assert_eq!(
        status["sharding_specs"][0]["fields"][0]["transform"],
        "unsharded"
    );
    assert_eq!(status["maintained_indexes"], serde_json::json!([]));
    assert_eq!(status["maintain_all_indexes"], true);
    assert_eq!(status["primary_key_columns"], serde_json::json!([]));
    assert_eq!(status["compacted_sstables"], serde_json::json!([]));
    assert!(status["writer_config_defaults"].is_object());
    close_dataset_ptr(handle);
}

#[test]
fn initialize_supports_bucket_sharding_and_primary_key_columns() {
    let dir = TempDir::new("bucket-init");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    let rc = lance_mem_wal_initialize(
        handle,
        serde_json::json!({
            "sharding": {"kind": "bucket", "column": "id", "num_buckets": 4},
            "primary_key_columns": ["id"],
            "writer_config_defaults": {
                "durable_write": false,
                "max_wal_buffer_size": 4096,
                "max_wal_flush_interval_ms": 10,
                "max_memtable_rows": 1000
            }
        }),
    );
    assert_eq!(rc, 0, "{:?}", take_last_error());
    let status = status(handle);
    assert_eq!(status["enabled"], true);
    assert_eq!(status["num_shards"], 4);
    assert_eq!(
        status["sharding_specs"][0]["fields"][0]["transform"],
        "bucket"
    );
    assert_eq!(
        status["sharding_specs"][0]["fields"][0]["parameters"]["num_buckets"],
        "4"
    );
    assert_eq!(status["primary_key_columns"], serde_json::json!(["id"]));
    assert_eq!(status["writer_config_defaults"]["durable_write"], "false");
    assert_eq!(
        status["writer_config_defaults"]["max_wal_buffer_size"],
        "4096"
    );
    assert_eq!(
        status["writer_config_defaults"]["max_memtable_rows"],
        "1000"
    );
    close_dataset_ptr(handle);
}

#[test]
fn initialize_rejects_invalid_primary_key_before_committing_metadata() {
    let dir = TempDir::new("bad-pk");
    let uri = dir.uri();
    let schema = Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, true),
        Field::new("tag", DataType::Utf8, false),
    ]));
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(vec![1i64])),
            Arc::new(StringArray::from(vec!["a"])),
        ],
    )
    .unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(batch)], schema);
    let dataset = runtime::block_on(Dataset::write(
        reader,
        &uri,
        Some(WriteParams {
            mode: WriteMode::Create,
            ..Default::default()
        }),
    ))
    .unwrap()
    .unwrap();
    let handle = dataset_handle_ptr(dataset);
    let rc = lance_mem_wal_initialize(
        handle,
        serde_json::json!({
            "sharding": {"kind": "unsharded"},
            "primary_key_columns": ["id"]
        }),
    );
    assert_eq!(rc, -1);
    assert_last_error_is(ErrorCode::MemWalInit, "non-nullable");
    assert_eq!(status(handle)["enabled"], false);
    close_dataset_ptr(handle);
}

#[test]
fn writer_routes_bucket_shards_flushes_and_reads_back() {
    let dir = TempDir::new("bucket-write");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "bucket", "column": "id", "num_buckets": 4},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {
                    "durable_write": false,
                    "max_wal_flush_interval_ms": 10
                }
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer_with_options(handle, serde_json::json!({}));
    let ids: Vec<i64> = (1..=9).collect();
    assert_eq!(
        mem_wal_writer_put(writer, row_batch(&ids, "row")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    let counts = shard_count(&uri);
    assert!(
        (2..=4).contains(&counts),
        "expected several shards, got {counts}"
    );
    let mut expected = ids;
    expected.push(100);
    expected.sort_unstable();
    assert_eq!(ids_of(&read_lsm(&uri, &["id"])), expected);
    assert_eq!(
        mem_wal_writer_delete(writer, keys_batch(&[1, 2])),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(
        ids_of(&read_lsm(&uri, &["id"])),
        vec![3, 4, 5, 6, 7, 8, 9, 100]
    );
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
fn delete_without_primary_key_is_rejected_by_lance() {
    let dir = TempDir::new("no-pk-delete");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "writer_config_defaults": {"durable_write": false}
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer_with_options(handle, serde_json::json!({}));
    assert_eq!(mem_wal_writer_delete(writer, row_batch(&[1], "row")), -1);
    assert_last_error_is(
        ErrorCode::MemWalWriterDelete,
        "delete requires a primary key",
    );
    assert_eq!(status(handle)["primary_key_columns"], serde_json::json!([]));
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
fn writer_handles_share_entry_and_reopen_after_close() {
    let dir = TempDir::new("reuse");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {"durable_write": false}
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let first = open_writer_with_options(handle, serde_json::json!({}));
    let second = open_writer_with_options(handle, serde_json::json!({}));
    let key = {
        let first_handle = unsafe { mem_wal_writer_handle(first).unwrap() };
        let second_handle = unsafe { mem_wal_writer_handle(second).unwrap() };
        assert!(Arc::ptr_eq(&first_handle.entry, &second_handle.entry));
        first_handle.entry.key.clone()
    };
    assert_eq!(
        mem_wal_writer_put(first, row_batch(&[1], "row")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(second), 0, "{:?}", take_last_error());
    assert_eq!(ids_of(&read_lsm(&uri, &["id"])), vec![1, 100]);
    assert_eq!(mem_wal_writer_close(first), 0, "{:?}", take_last_error());
    assert_eq!(
        mem_wal_writer_put(second, row_batch(&[2], "row")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(second), 0, "{:?}", take_last_error());
    assert_eq!(ids_of(&read_lsm(&uri, &["id"])), vec![1, 2, 100]);
    assert_eq!(mem_wal_writer_close(second), 0, "{:?}", take_last_error());
    assert!(!registry_contains(&key));
    let reopened = open_writer_with_options(handle, serde_json::json!({}));
    assert_eq!(mem_wal_writer_flush(reopened), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(reopened), 0, "{:?}", take_last_error());
    assert!(!registry_contains(&key));
    close_dataset_ptr(handle);
}

#[test]
fn writer_open_applies_defaults_then_runtime_overrides() {
    let dir = TempDir::new("overrides");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {
                    "durable_write": false,
                    "max_wal_buffer_size": 4096,
                    "max_memtable_rows": 1000
                }
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer_with_options(handle, serde_json::json!({}));
    {
        let entry = &unsafe { mem_wal_writer_handle(writer).unwrap() }.entry;
        assert!(!entry.base_config.durable_write);
        assert_eq!(entry.base_config.max_wal_buffer_size, 4096);
        assert_eq!(entry.base_config.max_memtable_rows, 1000);
    }
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    let writer = open_writer_with_options(
        handle,
        serde_json::json!({
            "shard_writer": {
                "durable_write": true,
                "max_wal_buffer_size": 2048
            },
            "session_key": "session-a"
        }),
    );
    {
        let handle_ref = unsafe { mem_wal_writer_handle(writer).unwrap() };
        let entry = &handle_ref.entry;
        assert!(entry.base_config.durable_write);
        assert_eq!(entry.base_config.max_wal_buffer_size, 2048);
        assert_eq!(entry.base_config.max_memtable_rows, 1000);
        assert_eq!(entry.session_key.as_deref(), Some("session-a"));
    }
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
fn writer_open_rejects_uninitialized_and_manual_sharding() {
    let dir = TempDir::new("open-errors");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    let writer = unsafe { lance_mem_wal_writer_open(handle, ptr::null()) };
    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::MemWalWriterOpen, "not initialized");
    assert_eq!(
        lance_mem_wal_initialize(handle, serde_json::json!({"sharding": {"kind": "manual"}})),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(status(handle)["sharding_specs"], serde_json::json!([]));
    let writer = unsafe { lance_mem_wal_writer_open(handle, ptr::null()) };
    assert!(writer.is_null());
    assert_last_error_is(ErrorCode::MemWalWriterOpen, "manual sharding");
    close_dataset_ptr(handle);
}

#[test]
fn deterministic_shard_ids_are_stable_and_distinct() {
    let values = vec![("bucket".to_string(), vec![0u8, 0, 0, 1])];
    let first = deterministic_shard_id("dir-a", 1, &values);
    assert_eq!(first, deterministic_shard_id("dir-a", 1, &values));
    assert_eq!(first.len(), 36);
    assert_ne!(first, deterministic_shard_id("dir-b", 1, &values));
    assert_ne!(first, deterministic_shard_id("dir-a", 2, &values));
    assert_ne!(
        first,
        deterministic_shard_id("dir-a", 1, &[("bucket".to_string(), vec![0u8, 0, 0, 2])])
    );
}

#[test]
fn concurrent_writer_handles_put_and_flush_without_losing_rows() {
    let dir = TempDir::new("concurrent");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {
                    "durable_write": false,
                    "max_wal_flush_interval_ms": 10
                }
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let first = open_writer_with_options(handle, serde_json::json!({}));
    let second = open_writer_with_options(handle, serde_json::json!({}));
    let key = {
        let first_handle = unsafe { mem_wal_writer_handle(first).unwrap() };
        let second_handle = unsafe { mem_wal_writer_handle(second).unwrap() };
        assert!(Arc::ptr_eq(&first_handle.entry, &second_handle.entry));
        first_handle.entry.key.clone()
    };
    let barrier = std::sync::Barrier::new(2);
    std::thread::scope(|scope| {
        let first_usize = first as usize;
        let second_usize = second as usize;
        let first_barrier = &barrier;
        let second_barrier = &barrier;
        let first_thread = scope.spawn(move || {
            let writer = first_usize as *mut c_void;
            first_barrier.wait();
            for round in 0..5i64 {
                let ids: Vec<i64> = (0..4).map(|offset| 1 + round * 4 + offset).collect();
                assert_eq!(
                    mem_wal_writer_put(writer, row_batch(&ids, "first")),
                    0,
                    "{:?}",
                    take_last_error()
                );
                assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
            }
        });
        let second_thread = scope.spawn(move || {
            let writer = second_usize as *mut c_void;
            second_barrier.wait();
            for round in 0..5i64 {
                let ids: Vec<i64> = (0..4).map(|offset| 101 + round * 4 + offset).collect();
                assert_eq!(
                    mem_wal_writer_put(writer, row_batch(&ids, "second")),
                    0,
                    "{:?}",
                    take_last_error()
                );
                assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
            }
        });
        first_thread.join().unwrap();
        second_thread.join().unwrap();
    });
    let mut expected: Vec<i64> = (1..=20)
        .chain(101..=120)
        .chain(std::iter::once(100))
        .collect();
    expected.sort_unstable();
    let read = read_lsm(&uri, &["id"]);
    assert_eq!(read.num_rows(), expected.len());
    assert_eq!(ids_of(&read), expected);
    assert_eq!(mem_wal_writer_close(first), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(second), 0, "{:?}", take_last_error());
    assert!(!registry_contains(&key));
    close_dataset_ptr(handle);
}
