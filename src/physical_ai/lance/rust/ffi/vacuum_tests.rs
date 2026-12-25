use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::path::{Path, PathBuf};
use std::ptr;
use std::sync::Arc;

use arrow_array::{Array, Int64Array, RecordBatch, RecordBatchIterator, StringArray};
use arrow_schema::{DataType, Field, Schema as ArrowSchema, Schema};
use lance::dataset::mem_wal::util::wal_entry_filename;
use lance::dataset::mem_wal::{
    DatasetMemWalExt, ShardManifestStore, ShardWriter, ShardWriterConfig,
};
use lance::dataset::transaction::{Operation, Transaction};
use lance::dataset::{CommitBuilder, Dataset, WriteMode, WriteParams};
use lance_table::system_index::mem_wal::{CompactedSsTable, ShardId, ShardManifest, ShardStatus};

use crate::error::{clear_last_error, ErrorCode};
use crate::ffi::test_support::{take_string, TempDir};
use crate::runtime;

use super::super::dataset::lance_close_dataset;
use super::super::types::DatasetHandle;
use super::*;

fn schema() -> Arc<Schema> {
    Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]))
}

fn batch(ids: impl IntoIterator<Item = i64>) -> RecordBatch {
    let schema = schema();
    let ids = ids.into_iter().collect::<Vec<_>>();
    let tags = ids.iter().map(|id| format!("tag-{id}")).collect::<Vec<_>>();
    let tags = tags.iter().map(String::as_str).collect::<Vec<_>>();
    RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(ids)),
            Arc::new(StringArray::from(tags)),
        ],
    )
    .unwrap()
}

fn create_dataset(temp: &TempDir) -> Dataset {
    let schema = schema();
    let reader = RecordBatchIterator::new(vec![Ok(batch([1, 2]))].into_iter(), schema);
    runtime::block_on(Dataset::write(
        reader,
        &temp.uri(),
        Some(WriteParams {
            mode: WriteMode::Create,
            ..WriteParams::default()
        }),
    ))
    .unwrap()
    .unwrap()
}

fn initialize_mem_wal(mut dataset: Dataset) -> (Dataset, String) {
    let dir_id = runtime::block_on(async {
        dataset
            .initialize_mem_wal()
            .unsharded()
            .execute()
            .await
            .unwrap();
        dataset
            .mem_wal_index_details()
            .await
            .unwrap()
            .expect("MemWAL details")
            .dir_id
    })
    .unwrap();
    (dataset, dir_id)
}

fn open_writer(dataset: &Dataset, shard_id: ShardId) -> ShardWriter {
    runtime::block_on(dataset.mem_wal_writer(shard_id, ShardWriterConfig::new(shard_id)))
        .unwrap()
        .unwrap()
}

fn flush_batch(writer: &ShardWriter, ids: impl IntoIterator<Item = i64>) -> ShardManifest {
    runtime::block_on(async {
        writer.put(vec![batch(ids)]).await.unwrap();
        writer.force_freeze_active().await.unwrap();
        writer.wait_for_flush_drain().await.unwrap();
        writer.manifest().await.unwrap().expect("shard manifest")
    })
    .unwrap()
}

fn remove_sstables_up_to(
    dataset: &Dataset,
    dir_id: &str,
    shard_id: ShardId,
    keep_above: u64,
) -> ShardManifest {
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let base_path = dataset.branch_location().path;
    runtime::block_on(async {
        let store = ShardManifestStore::new(
            store,
            &base_path,
            dir_id,
            shard_id,
            SHARD_MANIFEST_SCAN_BATCH_SIZE,
        );
        let latest = store.latest().await.unwrap().unwrap();
        let (epoch, _) = store.claim_epoch(latest.shard_spec_id).await.unwrap();
        store
            .commit_update(epoch, |current| ShardManifest {
                version: current.next_version(),
                sstables: current
                    .sstables
                    .iter()
                    .filter(|sstable| sstable.generation > keep_above)
                    .cloned()
                    .collect(),
                ..current.clone()
            })
            .await
            .unwrap()
    })
    .unwrap()
}

fn mark_compacted(dataset: Dataset, dir_id: &str, shard_id: ShardId, generation: u64) -> Dataset {
    let version = dataset.version().version;
    runtime::block_on(
        CommitBuilder::new(Arc::new(dataset)).execute(Transaction::new(
            version,
            Operation::UpdateMemWalState {
                compacted_sstables: vec![CompactedSsTable::new(shard_id, generation)],
                dir_id: dir_id.to_string(),
            },
            None,
        )),
    )
    .unwrap()
    .unwrap()
}

fn seal_shard(dataset: &Dataset, dir_id: &str, shard_id: ShardId) -> ShardManifest {
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let base_path = dataset.branch_location().path;
    runtime::block_on(async {
        let store = ShardManifestStore::new(
            store,
            &base_path,
            dir_id,
            shard_id,
            SHARD_MANIFEST_SCAN_BATCH_SIZE,
        );
        let latest = store.latest().await.unwrap().unwrap();
        let (epoch, _) = store.claim_epoch(latest.shard_spec_id).await.unwrap();
        store
            .commit_update(epoch, |current| ShardManifest {
                version: current.next_version(),
                status: ShardStatus::Sealed,
                ..current.clone()
            })
            .await
            .unwrap()
    })
    .unwrap()
}

fn handle(dataset: Dataset) -> *mut c_void {
    Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>()
}

fn run_vacuum(handle: *mut c_void, options: &str) -> (i32, Option<serde_json::Value>) {
    let options = CString::new(options).unwrap();
    let mut metrics: *mut c_char = ptr::null_mut();
    clear_last_error();
    let rc =
        unsafe { lance_dataset_vacuum_with_options(handle, options.as_ptr(), &raw mut metrics) };
    let metrics = if metrics.is_null() {
        None
    } else {
        Some(serde_json::from_str(&take_string(metrics)).unwrap())
    };
    (rc, metrics)
}

fn shard_dir(temp: &TempDir, dir_id: &str, shard_id: ShardId) -> PathBuf {
    temp.path()
        .join(format!("_{dir_id}_mem_wal"))
        .join(shard_id.to_string())
}

fn generation_dirs(dir: &Path) -> Vec<String> {
    let mut names = std::fs::read_dir(dir)
        .unwrap()
        .map(|entry| entry.unwrap().file_name().to_string_lossy().to_string())
        .filter(|name| parse_generation_dir(name).is_some())
        .collect::<Vec<_>>();
    names.sort();
    names
}

fn generation_dirs_for(dir: &Path, generation: u64) -> Vec<String> {
    generation_dirs(dir)
        .into_iter()
        .filter(|name| parse_generation_dir(name) == Some(generation))
        .collect()
}

fn ipc_bytes(metadata: HashMap<String, String>) -> Vec<u8> {
    let schema = Arc::new(ArrowSchema::new_with_metadata(
        arrow_schema::Fields::empty(),
        metadata,
    ));
    let mut buffer = Vec::new();
    let mut writer = arrow_ipc::writer::StreamWriter::try_new(&mut buffer, &schema).unwrap();
    writer.finish().unwrap();
    buffer
}

#[test]
fn vacuum_without_mem_wal_keeps_the_cleanup_metrics() {
    let temp = TempDir::new("hyleon-vacuum-plain");
    let dataset = create_dataset(&temp);
    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert!(metrics.get("bytes_removed").is_some(), "{metrics}");
    assert!(metrics.get("old_versions").is_some(), "{metrics}");
    assert!(
        metrics.get("mem_wal_generations_removed").is_none(),
        "{metrics}"
    );
    assert!(metrics.get("mem_wal_bytes_removed").is_none(), "{metrics}");
    assert!(
        metrics.get("mem_wal_wal_entries_removed").is_none(),
        "{metrics}"
    );
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_rejects_invalid_cleanup_options() {
    let temp = TempDir::new("hyleon-vacuum-options");
    let handle = handle(create_dataset(&temp));

    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":-1}"#);
    assert_eq!(rc, -1);
    assert!(metrics.is_none());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::InvalidArgument as i32
    );
    assert_eq!(
        take_string(crate::error::lance_last_error_message()),
        "older_than_seconds must be >= 0"
    );

    let (rc, metrics) = run_vacuum(handle, r#"{"retain_n_versions":0}"#);
    assert_eq!(rc, -1);
    assert!(metrics.is_none());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::InvalidArgument as i32
    );
    assert_eq!(
        take_string(crate::error::lance_last_error_message()),
        "retain_n_versions must be > 0"
    );

    let (rc, metrics) = run_vacuum(handle, r#"{"unknown_key":1}"#);
    assert_eq!(rc, -1);
    assert!(metrics.is_none());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::InvalidArgument as i32
    );
    assert!(take_string(crate::error::lance_last_error_message()).contains("options_json parse"));

    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_removes_compacted_generations_and_keeps_uncompacted_ones() {
    let temp = TempDir::new("hyleon-vacuum-generations");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(1);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let writer = open_writer(&dataset, shard_id);
    let manifest = flush_batch(&writer, [10, 11]);
    assert_eq!(manifest.current_generation, 2);
    assert_eq!(manifest.sstables.len(), 1);
    let manifest = flush_batch(&writer, [12, 13]);
    assert_eq!(manifest.current_generation, 3);
    assert_eq!(manifest.sstables.len(), 2);
    runtime::block_on(writer.close()).unwrap().unwrap();

    remove_sstables_up_to(&dataset, &dir_id, shard_id, 1);
    let dataset = mark_compacted(dataset, &dir_id, shard_id, 1);
    assert_eq!(generation_dirs_for(&shard_path, 1).len(), 1);
    assert_eq!(generation_dirs_for(&shard_path, 2).len(), 1);

    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_generations_removed"], 1);
    assert!(metrics["mem_wal_bytes_removed"].as_u64().unwrap() > 0);
    assert_eq!(metrics["mem_wal_wal_entries_removed"], 1);
    assert!(generation_dirs_for(&shard_path, 1).is_empty());
    assert_eq!(generation_dirs_for(&shard_path, 2).len(), 1);
    let wal_path = shard_path.join("wal");
    assert!(!wal_path.join(wal_entry_filename(1)).exists());
    assert!(wal_path.join(wal_entry_filename(2)).exists());
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_keeps_generations_needed_by_retained_versions() {
    let temp = TempDir::new("hyleon-vacuum-retained");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(2);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let writer = open_writer(&dataset, shard_id);
    let manifest = flush_batch(&writer, [20, 21]);
    assert_eq!(manifest.sstables.len(), 1);
    runtime::block_on(writer.close()).unwrap().unwrap();
    remove_sstables_up_to(&dataset, &dir_id, shard_id, 1);
    let dataset = mark_compacted(dataset, &dir_id, shard_id, 1);
    assert_eq!(generation_dirs_for(&shard_path, 1).len(), 1);

    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":3153600000}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_generations_removed"], 0);
    assert_eq!(generation_dirs_for(&shard_path, 1).len(), 1);

    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_generations_removed"], 1);
    assert!(generation_dirs_for(&shard_path, 1).is_empty());
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_keeps_wal_entries_after_the_replay_cursor() {
    let temp = TempDir::new("hyleon-vacuum-wal");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(3);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let writer = open_writer(&dataset, shard_id);
    flush_batch(&writer, [30, 31]);
    runtime::block_on(writer.put(vec![batch([32, 33])]))
        .unwrap()
        .unwrap();
    let wal_path = shard_path.join("wal");
    assert!(wal_path.join(wal_entry_filename(1)).exists());
    assert!(wal_path.join(wal_entry_filename(2)).exists());

    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_wal_entries_removed"], 1);
    assert_eq!(metrics["mem_wal_generations_removed"], 0);
    assert!(!wal_path.join(wal_entry_filename(1)).exists());
    assert!(wal_path.join(wal_entry_filename(2)).exists());
    runtime::block_on(writer.close()).unwrap().unwrap();
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_skips_sealed_shards_and_unknown_wal_files() {
    let temp = TempDir::new("hyleon-vacuum-sealed");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(4);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let writer = open_writer(&dataset, shard_id);
    let manifest = flush_batch(&writer, [40, 41]);
    assert_eq!(manifest.sstables.len(), 1);
    runtime::block_on(writer.close()).unwrap().unwrap();
    remove_sstables_up_to(&dataset, &dir_id, shard_id, 1);
    let dataset = mark_compacted(dataset, &dir_id, shard_id, 1);
    seal_shard(&dataset, &dir_id, shard_id);
    let wal_path = shard_path.join("wal");
    let sentinel = ipc_bytes(HashMap::from([(
        "fence_sentinel".to_string(),
        "true".to_string(),
    )]));
    std::fs::write(wal_path.join(wal_entry_filename(1)), sentinel).unwrap();
    std::fs::write(wal_path.join("unknown.file"), b"unknown").unwrap();
    assert_eq!(generation_dirs_for(&shard_path, 1).len(), 1);

    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_generations_removed"], 0);
    assert_eq!(metrics["mem_wal_wal_entries_removed"], 0);
    assert_eq!(generation_dirs_for(&shard_path, 1).len(), 1);
    assert!(wal_path.join(wal_entry_filename(1)).exists());
    assert!(wal_path.join("unknown.file").exists());
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn fence_sentinels_and_unknown_files_are_skipped() {
    let sentinel = ipc_bytes(HashMap::from([(
        "fence_sentinel".to_string(),
        "true".to_string(),
    )]));
    assert!(wal_file_is_sentinel_or_unknown(&sentinel));
    let entry = ipc_bytes(HashMap::from([(
        "writer_epoch".to_string(),
        "1".to_string(),
    )]));
    assert!(!wal_file_is_sentinel_or_unknown(&entry));
    assert!(wal_file_is_sentinel_or_unknown(b"not an ipc stream"));
    assert_eq!(parse_wal_entry_position(&wal_entry_filename(7)), Some(7));
    assert_eq!(parse_wal_entry_position(&wal_entry_filename(0)), None);
    assert_eq!(parse_wal_entry_position("unknown.arrow"), None);
    assert_eq!(parse_generation_dir("abcdef12_gen_9"), Some(9));
    assert_eq!(parse_generation_dir("manifest"), None);
    assert_eq!(parse_generation_dir("_gen_9"), None);
    assert_eq!(parse_generation_dir("abcdef12_gen_x"), None);
}

fn ids_of_scan(dataset: Dataset) -> Vec<i64> {
    let batch = super::super::mem_wal_read::scan_mem_wal_data(
        Arc::new(dataset),
        Some(&[String::from("id")]),
        None,
        None,
        None,
    )
    .unwrap();
    let mut ids = batch
        .column(0)
        .as_any()
        .downcast_ref::<Int64Array>()
        .unwrap()
        .values()
        .to_vec();
    ids.sort_unstable();
    ids
}

#[test]
fn vacuum_keeps_an_open_writers_unflushed_rows_and_flushes_them_after() {
    let temp = TempDir::new("hyleon-vacuum-active-writer");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(5);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let scan_source = dataset.clone();
    let writer = open_writer(&dataset, shard_id);
    runtime::block_on(writer.put(vec![batch([50, 51])]))
        .unwrap()
        .unwrap();
    let wal_path = shard_path.join("wal");
    assert!(wal_path.join(wal_entry_filename(1)).exists());

    let handle = handle(dataset);
    for options in [
        r#"{"older_than_seconds":0}"#,
        r#"{"older_than_seconds":0,"delete_unverified":true}"#,
    ] {
        let (rc, metrics) = run_vacuum(handle, options);
        assert_eq!(rc, 0);
        let metrics = metrics.expect("metrics");
        assert_eq!(metrics["mem_wal_generations_removed"], 0);
        assert_eq!(metrics["mem_wal_wal_entries_removed"], 0);
        assert!(wal_path.join(wal_entry_filename(1)).exists());
    }

    runtime::block_on(async {
        writer.force_freeze_active().await.unwrap();
        writer.wait_for_flush_drain().await.unwrap();
    })
    .unwrap();
    runtime::block_on(writer.close()).unwrap().unwrap();
    assert_eq!(ids_of_scan(scan_source), vec![1, 2, 50, 51]);
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_keeps_an_uncommitted_generation_directory() {
    let temp = TempDir::new("hyleon-vacuum-inflight-generation");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(6);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let writer = open_writer(&dataset, shard_id);
    flush_batch(&writer, [60, 61]);
    runtime::block_on(writer.close()).unwrap().unwrap();
    remove_sstables_up_to(&dataset, &dir_id, shard_id, 1);
    let dataset = mark_compacted(dataset, &dir_id, shard_id, 2);
    let inflight = shard_path.join("inflight_gen_2");
    std::fs::create_dir_all(&inflight).unwrap();
    std::fs::write(inflight.join("in_progress.bin"), b"pending").unwrap();

    let handle = handle(dataset);
    let (rc, metrics) = run_vacuum(
        handle,
        r#"{"older_than_seconds":0,"delete_unverified":true}"#,
    );
    assert_eq!(rc, 0);
    let metrics = metrics.expect("metrics");
    assert_eq!(metrics["mem_wal_generations_removed"], 1);
    assert!(generation_dirs_for(&shard_path, 1).is_empty());
    assert_eq!(generation_dirs_for(&shard_path, 2).len(), 1);
    assert!(inflight.join("in_progress.bin").exists());
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_keeps_the_wal_anchor_so_a_successor_fences_an_open_writer() {
    let temp = TempDir::new("hyleon-vacuum-wal-anchor");
    let dataset = create_dataset(&temp);
    let (dataset, dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(7);
    let shard_path = shard_dir(&temp, &dir_id, shard_id);
    let wal_path = shard_path.join("wal");
    let first = open_writer(&dataset, shard_id);
    flush_batch(&first, [70, 71]);

    let handle = handle(dataset.clone());
    let (rc, metrics) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
    assert_eq!(rc, 0);
    assert_eq!(metrics.expect("metrics")["mem_wal_wal_entries_removed"], 0);
    assert!(wal_path.join(wal_entry_filename(1)).exists());

    let second = open_writer(&dataset, shard_id);
    assert!(wal_path.join(wal_entry_filename(2)).exists());
    let sentinel = std::fs::read(wal_path.join(wal_entry_filename(2))).unwrap();
    assert!(wal_file_is_sentinel_or_unknown(&sentinel));
    let outcome = runtime::block_on(first.put(vec![batch([72, 73])])).unwrap();
    assert!(
        outcome.is_err(),
        "a fenced active writer must not acknowledge new rows"
    );

    runtime::block_on(second.close()).unwrap().unwrap();
    let _ = runtime::block_on(first.close());
    unsafe { lance_close_dataset(handle) };
}

#[test]
fn vacuum_and_an_active_writer_flush_do_not_lose_rows() {
    let temp = TempDir::new("hyleon-vacuum-concurrent-flush");
    let dataset = create_dataset(&temp);
    let (dataset, _dir_id) = initialize_mem_wal(dataset);
    let shard_id = ShardId::from_u128(8);
    let scan_source = dataset.clone();
    let handle = handle(dataset.clone());
    let writer_dataset = dataset;
    let barrier = Arc::new(std::sync::Barrier::new(2));
    let writer_barrier = Arc::clone(&barrier);
    let writer_thread = std::thread::spawn(move || {
        let writer = open_writer(&writer_dataset, shard_id);
        writer_barrier.wait();
        for round in 0..4i64 {
            let ids = [100 + round * 10, 101 + round * 10];
            runtime::block_on(writer.put(vec![batch(ids)]))
                .unwrap()
                .unwrap();
            runtime::block_on(writer.force_freeze_active())
                .unwrap()
                .unwrap();
            runtime::block_on(writer.wait_for_flush_drain())
                .unwrap()
                .unwrap();
        }
        runtime::block_on(writer.close()).unwrap().unwrap();
    });
    barrier.wait();
    for _ in 0..16 {
        let (rc, _) = run_vacuum(handle, r#"{"older_than_seconds":0}"#);
        assert_eq!(rc, 0);
    }
    writer_thread.join().unwrap();

    let mut expected = vec![1, 2];
    for round in 0..4i64 {
        expected.push(100 + round * 10);
        expected.push(101 + round * 10);
    }
    expected.sort_unstable();
    assert_eq!(ids_of_scan(scan_source), expected);
    unsafe { lance_close_dataset(handle) };
}
