use std::collections::HashMap;
use std::ffi::{c_void, CString};
use std::path::{Path, PathBuf};
use std::ptr;
use std::sync::Arc;

use arrow::array::{ArrayRef, StructArray};
use arrow::ffi::{FFI_ArrowArray, FFI_ArrowSchema};
use arrow_array::RecordBatch;
use lance::dataset::mem_wal::util::sstable_uri;
use lance::dataset::mem_wal::{DatasetMemWalExt, LsmScanner, ShardManifestStore, ShardSnapshot};
use lance::Dataset;

use crate::error::ErrorCode;
use crate::ffi::mem_wal::lance_dataset_mem_wal_initialize;
use crate::ffi::test_support::{
    ids_of, keys_batch, row_batch, table_schema, take_last_error, write_id_tag_dataset, TempDir,
};
use crate::ffi::types::DatasetHandle;
use crate::ffi::write::{
    lance_close_writer, lance_commit_transaction_with_storage_options, lance_free_transaction,
    lance_open_uncommitted_writer_with_storage_options, lance_open_writer_with_storage_options,
    lance_writer_finish, lance_writer_finish_uncommitted, lance_writer_write_batch,
};
use crate::runtime;

use super::*;

fn create_table(prefix: &str, ids: &[i64], options: &serde_json::Value) -> (TempDir, String) {
    let tags: Vec<String> = ids.iter().map(|id| format!("base-{id}")).collect();
    let tag_refs: Vec<&str> = tags.iter().map(String::as_str).collect();
    let (dir, handle) = write_id_tag_dataset(prefix, ids, &tag_refs, false);
    let temp = TempDir::from_path(dir);
    let text = CString::new(options.to_string()).unwrap();
    let rc = unsafe { lance_dataset_mem_wal_initialize(handle, text.as_ptr()) };
    assert_eq!(rc, 0, "{:?}", take_last_error());
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
    let uri = temp.uri();
    (temp, uri)
}

fn open_append_writer(path: &Path, uncommitted: bool) -> *mut c_void {
    let schema = table_schema();
    let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();
    let path = CString::new(path.to_str().unwrap()).unwrap();
    let mode = CString::new("append").unwrap();
    let writer = unsafe {
        if uncommitted {
            lance_open_uncommitted_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        } else {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        }
    };
    assert!(!writer.is_null(), "{:?}", take_last_error());
    writer
}

fn write_batch(writer: *mut c_void, batch: &RecordBatch) {
    let array: ArrayRef = Arc::new(StructArray::from(batch.clone()));
    let data = array.to_data();
    let mut ffi_array = FFI_ArrowArray::new(&data);
    let rc = unsafe { lance_writer_write_batch(writer, (&raw mut ffi_array).cast::<c_void>()) };
    assert_eq!(rc, 0, "{:?}", take_last_error());
}

fn finish_uncommitted(writer: *mut c_void) -> *mut c_void {
    let mut transaction: *mut c_void = ptr::null_mut();
    let rc = unsafe { lance_writer_finish_uncommitted(writer, &raw mut transaction) };
    assert_eq!(rc, 0, "{:?}", take_last_error());
    assert!(!transaction.is_null());
    transaction
}

fn commit(path: &Path, transaction: *mut c_void) -> i32 {
    let path = CString::new(path.to_str().unwrap()).unwrap();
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

fn scan_mem_wal(uri: &str, pk_columns: &[&str]) -> RecordBatch {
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

fn sstable_paths(uri: &str) -> (usize, Vec<PathBuf>) {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let shard_ids = runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap();
    let shard_count = shard_ids.len();
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
    let mut paths = Vec::new();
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
        for sstable in &manifest.sstables {
            assert!(sstable.generation > 0);
            paths.push(PathBuf::from(sstable_uri(
                uri,
                &details.dir_id,
                &shard_id,
                &sstable.path,
            )));
        }
    }
    (shard_count, paths)
}

fn sstable_ids(uri: &str) -> Vec<i64> {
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
    let mut ids = Vec::new();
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
        for sstable in &manifest.sstables {
            let generation_uri = sstable_uri(uri, &details.dir_id, &shard_id, &sstable.path);
            let generation = runtime::block_on(Dataset::open(&generation_uri))
                .unwrap()
                .unwrap();
            let batch = runtime::block_on(async {
                let mut scanner = generation.scan();
                scanner.project(&["id"]).unwrap();
                scanner.try_into_batch().await.unwrap()
            })
            .unwrap();
            ids.extend(ids_of(&batch));
        }
    }
    ids.sort_unstable();
    ids
}

fn assert_sstables_exist(paths: &[PathBuf]) {
    for path in paths {
        assert!(
            path.is_dir(),
            "missing sstable directory {}",
            path.display()
        );
        assert!(
            std::fs::read_dir(path).unwrap().next().is_some(),
            "empty sstable directory {}",
            path.display()
        );
    }
}

fn mem_wal_options(sharding: &serde_json::Value, primary_key: bool) -> serde_json::Value {
    let mut options = serde_json::json!({
        "sharding": sharding,
        "writer_config_defaults": {"durable_write": false}
    });
    if primary_key {
        options["primary_key_columns"] = serde_json::json!(["id"]);
    }
    options
}

#[test]
fn unsharded_primary_key_append_commits_and_reads_back() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-pk",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1, 2], "row"));
    write_batch(writer, &row_batch(&[3], "row"));
    let transaction = finish_uncommitted(writer);
    assert!(is_pending(transaction));
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );

    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 1);
    assert!(!paths.is_empty());
    assert_sstables_exist(&paths);
    assert_eq!(ids_of(&scan_mem_wal(&uri, &["id"])), vec![1, 2, 3, 100]);
}

#[test]
fn no_primary_key_append_commits_and_reads_back() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-no-pk",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), false),
    );
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1, 2], "row"));
    write_batch(writer, &row_batch(&[3], "row"));
    let transaction = finish_uncommitted(writer);
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );

    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 1);
    assert!(!paths.is_empty());
    assert_sstables_exist(&paths);
    assert_eq!(sstable_ids(&uri), vec![1, 2, 3]);
    let base = runtime::block_on(Dataset::open(&uri)).unwrap().unwrap();
    let batch = runtime::block_on(async {
        let mut scanner = base.scan();
        scanner.project(&["id"]).unwrap();
        scanner.try_into_batch().await.unwrap()
    })
    .unwrap();
    assert_eq!(ids_of(&batch), vec![100]);
}

#[test]
fn bucket_sharding_routes_committed_rows_across_shards() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-bucket",
        &[100],
        &mem_wal_options(
            &serde_json::json!({"kind": "bucket", "column": "id", "num_buckets": 4}),
            true,
        ),
    );
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1, 2, 3, 4], "row"));
    write_batch(writer, &row_batch(&[5, 6, 7, 8, 9], "row"));
    let transaction = finish_uncommitted(writer);
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );

    let (shard_count, paths) = sstable_paths(&uri);
    assert!((2..=4).contains(&shard_count), "shards: {shard_count}");
    assert!(!paths.is_empty());
    assert_sstables_exist(&paths);
    assert_eq!(
        ids_of(&scan_mem_wal(&uri, &["id"])),
        vec![1, 2, 3, 4, 5, 6, 7, 8, 9, 100]
    );
}

#[test]
fn committed_append_finish_writes_to_mem_wal() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-committed",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );
    let writer = open_append_writer(dir.path(), false);
    write_batch(writer, &row_batch(&[1, 2], "row"));
    write_batch(writer, &row_batch(&[3], "row"));
    assert_eq!(
        unsafe { lance_writer_finish(writer) },
        0,
        "{:?}",
        take_last_error()
    );

    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 1);
    assert!(!paths.is_empty());
    assert_eq!(ids_of(&scan_mem_wal(&uri, &["id"])), vec![1, 2, 3, 100]);
}

#[test]
fn freeing_pending_transaction_does_not_write() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-rollback",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1, 2], "row"));
    write_batch(writer, &row_batch(&[3], "row"));
    let transaction = finish_uncommitted(writer);
    unsafe { lance_free_transaction(transaction) };

    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 0);
    assert!(paths.is_empty());
    assert_eq!(ids_of(&scan_mem_wal(&uri, &["id"])), vec![100]);
}

#[test]
fn empty_append_and_close_do_not_write() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-empty",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );

    let writer = open_append_writer(dir.path(), false);
    assert_eq!(
        unsafe { lance_writer_finish(writer) },
        0,
        "{:?}",
        take_last_error()
    );
    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 0);
    assert!(paths.is_empty());

    let writer = open_append_writer(dir.path(), true);
    let transaction = finish_uncommitted(writer);
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );
    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 0);
    assert!(paths.is_empty());

    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1], "row"));
    unsafe { lance_close_writer(writer) };
    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 0);
    assert!(paths.is_empty());
    assert_eq!(ids_of(&scan_mem_wal(&uri, &["id"])), vec![100]);
}

#[test]
fn regular_append_stays_on_the_base_transaction_path() {
    let (dir, handle) =
        write_id_tag_dataset("hyleon-mem-wal-txn-regular", &[100], &["base-100"], false);
    let dir = TempDir::from_path(dir);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1, 2], "row"));
    let transaction = finish_uncommitted(writer);
    assert!(!is_pending(transaction));
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );

    let dataset = runtime::block_on(Dataset::open(dir.path().to_str().unwrap()))
        .unwrap()
        .unwrap();
    assert_eq!(dataset.version().version, 2);
    let batch = runtime::block_on(async {
        let mut scanner = dataset.scan();
        scanner.project(&["id"]).unwrap();
        scanner.try_into_batch().await.unwrap()
    })
    .unwrap();
    assert_eq!(ids_of(&batch), vec![1, 2, 100]);
}

#[test]
fn pending_commit_failure_consumes_the_transaction() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-failure",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );
    let writer = open_append_writer(dir.path(), true);
    write_batch(writer, &row_batch(&[1], "row"));
    let transaction = finish_uncommitted(writer);
    let wrong = dir.path().join("missing");
    assert_eq!(commit(&wrong, transaction), -1);
    let (code, message) = take_last_error();
    assert_eq!(
        code,
        ErrorCode::DatasetCommitTransaction as i32,
        "{message}"
    );
    assert!(message.contains("does not match"), "{message}");
    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 0);
    assert!(paths.is_empty());
}

#[test]
fn pending_delete_removes_rows_on_commit() {
    let (dir, uri) = create_table(
        "hyleon-mem-wal-txn-delete",
        &[100],
        &mem_wal_options(&serde_json::json!({"kind": "unsharded"}), true),
    );
    let pending = MemWalPendingTxn {
        path: dir.uri(),
        storage_options: HashMap::new(),
        schema: table_schema(),
        ops: vec![
            MemWalWriteOp::Put(row_batch(&[1, 2, 3], "row")),
            MemWalWriteOp::Delete(keys_batch(&[2])),
        ],
    };
    let transaction = register_pending(Box::new(pending));
    assert!(is_pending(transaction));
    assert_eq!(
        commit(dir.path(), transaction),
        0,
        "{:?}",
        take_last_error()
    );

    let (shard_count, paths) = sstable_paths(&uri);
    assert_eq!(shard_count, 1);
    assert!(!paths.is_empty());
    assert_sstables_exist(&paths);
    assert_eq!(ids_of(&scan_mem_wal(&uri, &["id"])), vec![1, 3, 100]);
}

#[test]
fn remove_sstables_rejects_null_path() {
    let rc = unsafe {
        crate::ffi::mem_wal_txn::lance_mem_wal_remove_sstables(
            std::ptr::null(),
            std::ptr::null(),
            std::ptr::null(),
            0,
            std::ptr::null_mut(),
            std::ptr::null(),
        )
    };
    assert_eq!(rc, -1);
}
