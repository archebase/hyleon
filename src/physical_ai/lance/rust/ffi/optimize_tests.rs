use super::*;
use std::ffi::{CStr, CString};
use std::path::{Path, PathBuf};
use std::ptr;

use arrow_array::cast::AsArray;
use arrow_array::types::Int64Type;
use arrow_array::{Int64Array, RecordBatchIterator};
use arrow_schema::{DataType, Field};
use lance::dataset::mem_wal::{ShardWriter, ShardWriterConfig};
use lance_io::utils::CachedFileSize;
use lance_table::format::overlay::{DataOverlayFile, OverlayCoverage};
use roaring::RoaringBitmap;

use super::super::dataset::{
    lance_dataset_latest_version_with_storage_options, lance_dataset_list_fragment_stats,
    lance_dataset_version, lance_free_fragment_stats_list,
};
use super::super::test_support::{take_last_error, temp_dir};
use super::super::types::DatasetHandle;
use crate::error::{lance_free_string, lance_last_error_code, lance_last_error_message};

fn schema(pk: bool) -> Arc<ArrowSchema> {
    let id = Field::new("id", DataType::Int64, false);
    let id = if pk {
        let metadata = [(
            String::from("lance-schema:unenforced-primary-key:position"),
            String::from("1"),
        )];
        id.with_metadata(metadata.into_iter().collect())
    } else {
        id
    };
    Arc::new(ArrowSchema::new(vec![
        id,
        Field::new("value", DataType::Int64, false),
    ]))
}

fn batch(schema: &Arc<ArrowSchema>, ids: &[i64], values: &[i64]) -> RecordBatch {
    RecordBatch::try_new(
        Arc::clone(schema),
        vec![
            Arc::new(Int64Array::from(ids.to_vec())),
            Arc::new(Int64Array::from(values.to_vec())),
        ],
    )
    .unwrap()
}

fn key_batch(schema: &Arc<ArrowSchema>, ids: &[i64]) -> RecordBatch {
    let field = schema.field_with_name("id").unwrap().clone();
    RecordBatch::try_new(
        Arc::new(ArrowSchema::new(vec![field])),
        vec![Arc::new(Int64Array::from(ids.to_vec()))],
    )
    .unwrap()
}

async fn setup(
    prefix: &str,
    pk: bool,
    ids: &[i64],
    values: &[i64],
    shard_byte: u8,
) -> (PathBuf, Dataset, Arc<ArrowSchema>, ShardId, ShardWriter) {
    let schema = schema(pk);
    let dir = temp_dir(prefix);
    let reader =
        RecordBatchIterator::new(vec![Ok(batch(&schema, ids, values))], Arc::clone(&schema));
    let uri = dir.to_string_lossy().to_string();
    let mut dataset = Dataset::write(reader, &uri, Some(WriteParams::default()))
        .await
        .unwrap();
    dataset
        .initialize_mem_wal()
        .unsharded()
        .execute()
        .await
        .unwrap();
    let shard_id = ShardId::from_bytes([shard_byte; 16]);
    let writer = dataset
        .mem_wal_writer(shard_id, ShardWriterConfig::new(shard_id))
        .await
        .unwrap();
    (dir, dataset, schema, shard_id, writer)
}

fn block_on<F: std::future::Future>(future: F) -> F::Output {
    runtime::block_on(future).unwrap()
}

fn pointer(dataset: Dataset) -> *mut c_void {
    Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>()
}

fn optimize(handle: *mut c_void, options: &str) -> Result<serde_json::Value, (i32, String)> {
    let options = CString::new(options).unwrap();
    let mut metrics: *mut c_char = ptr::null_mut();
    let rc =
        unsafe { lance_dataset_optimize_with_options(handle, options.as_ptr(), &raw mut metrics) };
    if rc != 0 {
        assert!(metrics.is_null());
        let message_ptr = lance_last_error_message();
        let message = if message_ptr.is_null() {
            String::new()
        } else {
            let text = unsafe { CStr::from_ptr(message_ptr) }
                .to_str()
                .unwrap()
                .to_string();
            unsafe { lance_free_string(message_ptr) };
            text
        };
        return Err((lance_last_error_code(), message));
    }
    let text = if metrics.is_null() {
        String::from("{}")
    } else {
        let text = unsafe { CStr::from_ptr(metrics) }
            .to_str()
            .unwrap()
            .to_string();
        unsafe { lance_free_string(metrics) };
        text
    };
    Ok(serde_json::from_str(&text).unwrap())
}

async fn reopen(dir: &Path) -> Dataset {
    Dataset::open(dir.to_string_lossy().as_ref()).await.unwrap()
}

async fn read_rows(dataset: &Dataset) -> Vec<(i64, i64)> {
    let mut scanner = dataset.scan();
    scanner.project(&["id", "value"]).unwrap();
    let batch = scanner.try_into_batch().await.unwrap();
    let ids = batch
        .column_by_name("id")
        .unwrap()
        .as_primitive::<Int64Type>()
        .values();
    let values = batch
        .column_by_name("value")
        .unwrap()
        .as_primitive::<Int64Type>()
        .values();
    let mut rows: Vec<(i64, i64)> = ids.iter().copied().zip(values.iter().copied()).collect();
    rows.sort_unstable();
    rows
}

async fn manifest_state(dataset: &Dataset, shard_id: ShardId) -> (u64, Vec<u64>) {
    let details = dataset.mem_wal_index_details().await.unwrap().unwrap();
    let compacted = details
        .compacted_sstables
        .iter()
        .find(|entry| entry.shard_id == shard_id)
        .map_or(0, |entry| entry.generation);
    let store = ShardManifestStore::new(
        dataset.object_store(None).await.unwrap(),
        &dataset.branch_location().path,
        &details.dir_id,
        shard_id,
        2,
    );
    let generations = store
        .latest()
        .await
        .unwrap()
        .unwrap()
        .sstables
        .iter()
        .map(|sstable| sstable.generation)
        .collect();
    (compacted, generations)
}

async fn put(writer: &ShardWriter, batch: RecordBatch) {
    writer.put(vec![batch]).await.unwrap();
}

async fn delete(writer: &ShardWriter, batch: RecordBatch) {
    writer.delete(vec![batch]).await.unwrap();
}

async fn flush(writer: &ShardWriter) {
    writer.force_freeze_active().await.unwrap();
    writer.wait_for_flush_drain().await.unwrap();
}

async fn read_state(dir: &Path, shard_id: ShardId) -> (Vec<(i64, i64)>, (u64, Vec<u64>)) {
    let dataset = reopen(dir).await;
    (
        read_rows(&dataset).await,
        manifest_state(&dataset, shard_id).await,
    )
}

#[test]
fn pk_mem_wal_optimize_limits_merges_deletes_and_is_idempotent() {
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("optimize-pk", true, &[1, 2, 3], &[10, 20, 30], 1).await;
        put(&writer, batch(&schema, &[1, 4], &[100, 40])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[4, 5], &[400, 50])).await;
        flush(&writer).await;
        delete(&writer, key_batch(&schema, &[2, 4])).await;
        put(&writer, batch(&schema, &[6], &[60])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let handle = pointer(dataset);
    let limited = optimize(
        handle,
        r#"{"max_mem_wal_generations":2,"index_maintenance":false}"#,
    )
    .unwrap();
    let mem_wal = limited.get("mem_wal_compaction").unwrap();
    assert_eq!(mem_wal["num_inserted_rows"].as_u64(), Some(2));
    assert_eq!(mem_wal["num_updated_rows"].as_u64(), Some(1));
    assert_eq!(mem_wal["num_deleted_rows"].as_u64(), Some(0));
    assert_eq!(mem_wal["num_attempts"].as_u64(), Some(1));
    let state = block_on(read_state(&dir, shard_id)).1;
    assert_eq!(state, (2, vec![3]));
    let full = optimize(handle, r#"{"index_maintenance":false}"#).unwrap();
    let mem_wal = full.get("mem_wal_compaction").unwrap();
    assert_eq!(mem_wal["num_inserted_rows"].as_u64(), Some(1));
    assert_eq!(mem_wal["num_updated_rows"].as_u64(), Some(0));
    assert_eq!(mem_wal["num_deleted_rows"].as_u64(), Some(2));
    assert_eq!(mem_wal["num_attempts"].as_u64(), Some(2));
    assert_eq!(mem_wal["num_skipped_duplicates"].as_u64(), Some(0));
    assert!(mem_wal["bytes_written"].as_u64().unwrap() > 0);
    assert!(mem_wal["num_files_written"].as_u64().unwrap() >= 1);
    let fragment = full.get("fragment_compaction").unwrap();
    for field in [
        "fragments_removed",
        "fragments_added",
        "files_removed",
        "files_added",
    ] {
        assert!(fragment.get(field).is_some(), "missing {field}");
    }
    assert!(full.get("index_maintenance").is_none());
    let expected = vec![(1, 100), (3, 30), (5, 50), (6, 60)];
    assert_eq!(
        block_on(read_state(&dir, shard_id)),
        (expected.clone(), (3, vec![]))
    );
    let second = optimize(handle, r#"{"index_maintenance":false}"#).unwrap();
    assert!(second.get("mem_wal_compaction").is_none());
    assert!(second.get("fragment_compaction").is_some());
    assert_eq!(
        block_on(read_state(&dir, shard_id)),
        (expected, (3, vec![]))
    );
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn append_only_mem_wal_optimize_merges_rows_without_metrics_key() {
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("optimize-append-only", false, &[1, 2], &[10, 20], 3).await;
        put(&writer, batch(&schema, &[3, 4], &[30, 40])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[5], &[50])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let handle = pointer(dataset);
    let options = r#"{"index_maintenance":false}"#;
    let metrics = optimize(handle, options).unwrap();
    assert!(metrics.get("mem_wal_compaction").is_none());
    assert!(metrics.get("fragment_compaction").is_some());
    let expected = vec![(1, 10), (2, 20), (3, 30), (4, 40), (5, 50)];
    assert_eq!(
        block_on(read_state(&dir, shard_id)),
        (expected, (2, vec![]))
    );
    let second = optimize(handle, options).unwrap();
    assert!(second.get("mem_wal_compaction").is_none());
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn mem_wal_optimize_with_visibility_compacts_only_visible_prefix() {
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("optimize-visibility", true, &[1, 2], &[10, 20], 4).await;
        put(&writer, batch(&schema, &[3], &[30])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[4], &[40])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let visibility = Arc::new(MemWalVisibility {
        visible_txids: std::collections::HashSet::default(),
        own_txid: None,
        visible_ranges: Vec::new(),
        visible_sstables: std::iter::once((shard_id.to_string(), 1)).collect(),
        ranges_active: true,
    });
    let handle = Box::into_raw(Box::new(
        DatasetHandle::new(Arc::new(dataset)).with_mem_wal_visibility(Some(visibility)),
    ))
    .cast::<c_void>();
    let metrics = optimize(
        handle,
        r#"{"mem_wal_compaction":true,"fragment_compaction":false,"index_maintenance":false,"retain_mem_wal_sstables":true}"#,
    )
    .unwrap();
    let mem_wal = metrics.get("mem_wal_compaction").unwrap();
    assert_eq!(mem_wal["num_inserted_rows"].as_u64(), Some(1));
    assert_eq!(
        block_on(async {
            let reopened = reopen(&dir).await;
            manifest_state(&reopened, shard_id).await
        }),
        (1, vec![1, 2])
    );
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn mem_wal_optimize_with_visibility_skips_an_invisible_middle_generation() {
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("optimize-visibility-gap", true, &[1, 2], &[10, 20], 6).await;
        put(&writer, batch(&schema, &[3], &[30])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[4], &[40])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[5], &[50])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let visibility = Arc::new(MemWalVisibility {
        visible_txids: std::collections::HashSet::default(),
        own_txid: None,
        visible_ranges: Vec::new(),
        visible_sstables: [(shard_id.to_string(), 1), (shard_id.to_string(), 3)]
            .into_iter()
            .collect(),
        ranges_active: true,
    });
    let handle = Box::into_raw(Box::new(
        DatasetHandle::new(Arc::new(dataset)).with_mem_wal_visibility(Some(visibility)),
    ))
    .cast::<c_void>();
    let metrics = optimize(
        handle,
        r#"{"mem_wal_compaction":true,"fragment_compaction":false,"index_maintenance":false,"retain_mem_wal_sstables":true,"require_full_mem_wal_visibility":true}"#,
    )
    .unwrap();
    let mem_wal = metrics.get("mem_wal_compaction").unwrap();
    assert_eq!(mem_wal["num_inserted_rows"].as_u64(), Some(2));
    assert_eq!(
        block_on(async {
            let reopened = reopen(&dir).await;
            manifest_state(&reopened, shard_id).await
        }),
        (3, vec![1, 2, 3])
    );
    assert_eq!(
        block_on(read_state(&dir, shard_id)).0,
        vec![(1, 10), (2, 20), (3, 30), (5, 50)]
    );
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn non_mem_wal_optimize_runs_fragment_and_index_stages_and_validates_options() {
    let schema = schema(false);
    let dir = temp_dir("optimize-plain");
    let uri = dir.to_string_lossy().to_string();
    let dataset = block_on(async {
        let reader = RecordBatchIterator::new(
            vec![Ok(batch(&schema, &[1, 2, 3, 4], &[10, 20, 30, 40]))],
            Arc::clone(&schema),
        );
        let mut dataset = Dataset::write(
            reader,
            &uri,
            Some(WriteParams {
                mode: WriteMode::Create,
                max_rows_per_file: 1,
                ..Default::default()
            }),
        )
        .await
        .unwrap();
        dataset
            .create_index(
                &["value"],
                lance_index::IndexType::BTree,
                Some(String::from("value_idx")),
                &lance_index::scalar::ScalarIndexParams::default(),
                true,
            )
            .await
            .unwrap();
        dataset
    });
    let handle = pointer(dataset);
    let (code, message) = optimize(handle, r#"{"unknown_key":1}"#).unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("unknown field"), "{message}");
    let (code, message) = optimize(
        handle,
        r#"{"index_mode":"append","num_indices_to_merge":2}"#,
    )
    .unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(
        message.contains("num_indices_to_merge is only valid"),
        "{message}"
    );
    let (code, message) = optimize(handle, r#"{"index_mode":"bogus"}"#).unwrap_err();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("unsupported optimize mode"), "{message}");
    let metrics = optimize(handle, r#"{"mem_wal_compaction":true}"#).unwrap();
    assert!(metrics.get("mem_wal_compaction").is_none());
    let fragment = metrics.get("fragment_compaction").unwrap();
    assert!(fragment["fragments_removed"].as_u64().unwrap() > 0);
    assert!(metrics.get("index_maintenance").is_none());
    assert_eq!(
        block_on(async { read_rows(&reopen(&dir).await).await }),
        vec![(1, 10), (2, 20), (3, 30), (4, 40)]
    );
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn mem_wal_detach_compacts_generations_removes_index_and_is_idempotent() {
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("detach", true, &[1, 2], &[10, 20], 5).await;
        put(&writer, batch(&schema, &[3, 4], &[30, 40])).await;
        flush(&writer).await;
        put(&writer, batch(&schema, &[5], &[50])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let before = block_on(manifest_state(&dataset, shard_id));
    assert_eq!(before, (0, vec![1, 2]));
    let handle = pointer(dataset);
    let rc = unsafe { lance_dataset_mem_wal_detach(handle) };
    assert_eq!(rc, 0);
    let (rows, has_mem_wal, has_mem_wal_index, version) = block_on(async {
        let dataset = reopen(&dir).await;
        let rows = read_rows(&dataset).await;
        let has_mem_wal = dataset.mem_wal_index_details().await.unwrap().is_some();
        let has_mem_wal_index = dataset
            .load_indices()
            .await
            .unwrap()
            .iter()
            .any(|index| index.name == MEM_WAL_INDEX_NAME);
        let version = dataset.manifest.version;
        (rows, has_mem_wal, has_mem_wal_index, version)
    });
    assert_eq!(rows, vec![(1, 10), (2, 20), (3, 30), (4, 40), (5, 50)]);
    assert!(!has_mem_wal);
    assert!(!has_mem_wal_index);
    let rc = unsafe { lance_dataset_mem_wal_detach(handle) };
    assert_eq!(rc, 0);
    let version_after = block_on(async { reopen(&dir).await.manifest.version });
    assert_eq!(version, version_after);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn mem_wal_detach_keeps_the_source_sstables_of_the_previous_version() {
    let (dir, dataset, shard_id, previous_version) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("detach-retain", true, &[1, 2], &[10, 20], 6).await;
        put(&writer, batch(&schema, &[3, 4], &[30, 40])).await;
        flush(&writer).await;
        writer.close().await.unwrap();
        let previous_version = reopen(&dir).await.manifest.version;
        (dir, dataset, shard_id, previous_version)
    });
    let before = block_on(manifest_state(&dataset, shard_id));
    assert_eq!(before, (0, vec![1]));
    let handle = pointer(dataset);
    let rc = unsafe { lance_dataset_mem_wal_detach(handle) };
    assert_eq!(rc, 0);
    let (detached_rows, previous_state, previous_mem_wal) = block_on(async {
        let latest = reopen(&dir).await;
        let detached_rows = read_rows(&latest).await;
        let previous = DatasetBuilder::from_uri(dir.to_string_lossy().as_ref())
            .with_version(previous_version)
            .load()
            .await
            .unwrap();
        let previous_state = manifest_state(&previous, shard_id).await;
        let previous_mem_wal = previous.mem_wal_index_details().await.unwrap().is_some();
        (detached_rows, previous_state, previous_mem_wal)
    });
    assert_eq!(detached_rows, vec![(1, 10), (2, 20), (3, 30), (4, 40)]);
    assert!(previous_mem_wal);
    assert_eq!(previous_state, (0, vec![1]));
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
#[ignore = "performance probe"]
fn mem_wal_optimize_performance_probe() {
    const BASE_ROWS: i64 = 500;
    const GENERATION_ROWS: i64 = 100;
    const GENERATIONS: usize = 20;
    let initial_ids: Vec<i64> = (0..BASE_ROWS).collect();
    let initial_values: Vec<i64> = initial_ids.iter().map(|id| id * 10).collect();
    let (dir, dataset, shard_id) = block_on(async {
        let (dir, dataset, schema, shard_id, writer) =
            setup("optimize-perf", true, &initial_ids, &initial_values, 7).await;
        for generation in 0..GENERATIONS {
            let generation_i64 = i64::try_from(generation).unwrap();
            let first_id = BASE_ROWS + generation_i64 * GENERATION_ROWS;
            let ids: Vec<i64> = (first_id..first_id + GENERATION_ROWS).collect();
            let values: Vec<i64> = ids.iter().map(|id| id * 10).collect();
            put(&writer, batch(&schema, &ids, &values)).await;
            flush(&writer).await;
        }
        writer.close().await.unwrap();
        (dir, dataset, shard_id)
    });
    let handle = pointer(dataset);
    let options = r#"{"index_maintenance":false}"#;
    let first_started = std::time::Instant::now();
    let first = optimize(handle, options).unwrap();
    let optimize_ms = first_started.elapsed().as_secs_f64() * 1000.0;
    let generations = i64::try_from(GENERATIONS).unwrap();
    assert_eq!(
        first["mem_wal_compaction"]["num_inserted_rows"].as_u64(),
        Some(u64::try_from(generations * GENERATION_ROWS).unwrap())
    );
    assert!(first.get("fragment_compaction").is_some());
    let expected_rows = usize::try_from(BASE_ROWS + generations * GENERATION_ROWS).unwrap();
    let (rows, base_fragments, state) = block_on(async {
        let dataset = reopen(&dir).await;
        let rows = read_rows(&dataset).await.len();
        let base_fragments = dataset.get_fragments().len();
        let state = manifest_state(&dataset, shard_id).await;
        (rows, base_fragments, state)
    });
    assert_eq!(rows, expected_rows);
    assert!((1..1 + GENERATIONS).contains(&base_fragments));
    assert_eq!(state, (u64::try_from(GENERATIONS).unwrap(), Vec::new()));
    println!(
            "rows={rows} generations={GENERATIONS} base_fragments={base_fragments} optimize_ms={optimize_ms:.2}"
        );
    let second_started = std::time::Instant::now();
    let second = optimize(handle, options).unwrap();
    let idempotent_ms = second_started.elapsed().as_secs_f64() * 1000.0;
    assert!(second.get("mem_wal_compaction").is_none());
    assert!(second.get("fragment_compaction").is_some());
    let (second_rows, second_fragments, second_state) = block_on(async {
        let dataset = reopen(&dir).await;
        let rows = read_rows(&dataset).await.len();
        let fragments = dataset.get_fragments().len();
        let state = manifest_state(&dataset, shard_id).await;
        (rows, fragments, state)
    });
    assert_eq!(second_rows, rows);
    assert_eq!(second_fragments, base_fragments);
    assert_eq!(second_state, state);
    println!(
            "idempotent_rows={second_rows} idempotent_generations=0 base_fragments={second_fragments} idempotent_ms={idempotent_ms:.2}"
        );
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

async fn write_fragment_dataset(prefix: &str, rows: i64) -> (PathBuf, Dataset) {
    let schema = schema(false);
    let dir = temp_dir(prefix);
    let uri = dir.to_string_lossy().to_string();
    let ids: Vec<i64> = (1..=rows).collect();
    let values: Vec<i64> = ids.iter().map(|id| id * 10).collect();
    let reader =
        RecordBatchIterator::new(vec![Ok(batch(&schema, &ids, &values))], Arc::clone(&schema));
    let dataset = Dataset::write(
        reader,
        &uri,
        Some(WriteParams {
            mode: WriteMode::Create,
            max_rows_per_file: 100,
            ..Default::default()
        }),
    )
    .await
    .unwrap();
    assert_eq!(
        dataset.manifest.fragments.len(),
        usize::try_from(rows / 100).unwrap()
    );
    (dir, dataset)
}

fn latest_version(uri: *const std::ffi::c_char) -> i64 {
    unsafe { lance_dataset_latest_version_with_storage_options(uri, ptr::null(), ptr::null(), 0) }
}

#[test]
fn fragment_compaction_rewrites_only_selected_fragments() {
    let (dir, dataset) = block_on(write_fragment_dataset("optimize-fragments-selected", 400));
    let before = dataset.manifest.fragments.as_ref().clone();
    let start_version = dataset.manifest.version;
    let handle = pointer(dataset);
    let metrics = optimize(
        handle,
        r#"{"fragments":[0,2],"mem_wal_compaction":false,"index_maintenance":false}"#,
    )
    .unwrap();
    let fragment = metrics.get("fragment_compaction").unwrap();
    assert_eq!(fragment["fragments_removed"].as_u64(), Some(2));
    assert_eq!(fragment["fragments_added"].as_u64(), Some(1));
    let (after, rows, version) = block_on(async {
        let dataset = reopen(&dir).await;
        let after = dataset.manifest.fragments.as_ref().clone();
        let rows = read_rows(&dataset).await;
        let version = dataset.manifest.version;
        (after, rows, version)
    });
    assert_eq!(
        after.iter().map(|f| f.id).collect::<Vec<_>>(),
        vec![1, 3, 4]
    );
    assert_eq!(after[0], before[1]);
    assert_eq!(after[1], before[3]);
    assert_eq!(after[2].physical_rows, Some(200));
    assert_eq!(
        unsafe { lance_dataset_version(handle) },
        i64::try_from(version).unwrap()
    );
    assert!(version > start_version);
    let expected: Vec<(i64, i64)> = (1..=400).map(|id| (id, id * 10)).collect();
    assert_eq!(rows, expected);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn fragment_compaction_empty_selection_reports_zero_metrics_and_keeps_version() {
    let (dir, dataset) = block_on(write_fragment_dataset("optimize-fragments-empty", 400));
    let before = dataset.manifest.fragments.as_ref().clone();
    let start_version = dataset.manifest.version;
    let handle = pointer(dataset);
    let metrics = optimize(
        handle,
        r#"{"fragments":[],"mem_wal_compaction":false,"index_maintenance":false}"#,
    )
    .unwrap();
    let fragment = metrics.get("fragment_compaction").unwrap();
    assert_eq!(fragment["fragments_removed"].as_u64(), Some(0));
    assert_eq!(fragment["fragments_added"].as_u64(), Some(0));
    assert_eq!(fragment["files_removed"].as_u64(), Some(0));
    assert_eq!(fragment["files_added"].as_u64(), Some(0));
    assert_eq!(
        unsafe { lance_dataset_version(handle) },
        i64::try_from(start_version).unwrap()
    );
    let (after, version) = block_on(async {
        let dataset = reopen(&dir).await;
        (
            dataset.manifest.fragments.as_ref().clone(),
            dataset.manifest.version,
        )
    });
    assert_eq!(version, start_version);
    assert_eq!(after, before);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn fragment_compaction_rejects_missing_and_invalid_fragment_ids() {
    let (dir, dataset) = block_on(write_fragment_dataset("optimize-fragments-invalid", 400));
    let start_version = dataset.manifest.version;
    let handle = pointer(dataset);
    for (options, expected) in [
        (
            r#"{"fragments":[99],"mem_wal_compaction":false,"index_maintenance":false}"#,
            "not in the dataset",
        ),
        (
            r#"{"fragments":[2,0],"mem_wal_compaction":false,"index_maintenance":false}"#,
            "ascending id order",
        ),
        (
            r#"{"fragments":[1,1],"mem_wal_compaction":false,"index_maintenance":false}"#,
            "ascending id order",
        ),
    ] {
        let (code, message) = optimize(handle, options).unwrap_err();
        assert_eq!(code, ErrorCode::DatasetOptimize as i32);
        assert!(message.contains(expected), "{message}");
        assert_eq!(
            unsafe { lance_dataset_version(handle) },
            i64::try_from(start_version).unwrap()
        );
    }
    let version = block_on(async { reopen(&dir).await.manifest.version });
    assert_eq!(version, start_version);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn optimize_options_pass_compaction_fields_and_fragments_through() {
    let options = CString::new(
        r#"{"target_rows_per_fragment":123,"max_rows_per_group":45,"max_bytes_per_file":6789,"materialize_deletions":false,"materialize_deletions_threshold":0.25,"num_threads":3,"batch_size":77,"defer_index_remap":true,"max_source_fragments":5,"max_source_rows":600,"max_source_bytes":7000,"max_overlays_per_fragment":0,"fragments":[3,1]}"#,
    )
    .unwrap();
    let parsed = parse_optimize_options_json(options.as_ptr()).unwrap();
    let compaction = &parsed.compaction;
    assert_eq!(compaction.target_rows_per_fragment, 123);
    assert_eq!(compaction.max_rows_per_group, 45);
    assert_eq!(compaction.max_bytes_per_file, Some(6789));
    assert!(!compaction.materialize_deletions);
    assert!((compaction.materialize_deletions_threshold - 0.25).abs() < f32::EPSILON);
    assert_eq!(compaction.num_threads, Some(3));
    assert_eq!(compaction.batch_size, Some(77));
    assert!(compaction.defer_index_remap);
    assert_eq!(compaction.max_source_fragments, Some(5));
    assert_eq!(compaction.max_source_rows, Some(600));
    assert_eq!(compaction.max_source_bytes, Some(7000));
    assert_eq!(compaction.max_overlays_per_fragment, Some(0));
    assert_eq!(parsed.fragments, Some(vec![3, 1]));
    let defaults = parse_optimize_options_json(ptr::null()).unwrap();
    assert_eq!(defaults.fragments, None);
    assert_eq!(defaults.compaction.max_overlays_per_fragment, Some(10));
}

#[test]
fn fragment_compaction_forwards_the_source_fragment_budget() {
    let (dir, dataset) = block_on(write_fragment_dataset("optimize-fragments-budget", 200));
    let start_version = dataset.manifest.version;
    let handle = pointer(dataset);
    let metrics = optimize(
        handle,
        r#"{"fragments":[0,1],"max_source_fragments":1,"mem_wal_compaction":false,"index_maintenance":false}"#,
    )
    .unwrap();
    let fragment = metrics.get("fragment_compaction").unwrap();
    assert_eq!(fragment["fragments_removed"].as_u64(), Some(0));
    assert_eq!(fragment["fragments_added"].as_u64(), Some(0));
    assert_eq!(
        unsafe { lance_dataset_version(handle) },
        i64::try_from(start_version).unwrap()
    );
    let version = block_on(async { reopen(&dir).await.manifest.version });
    assert_eq!(version, start_version);
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn fragment_stats_sum_base_and_overlay_sizes_with_completeness_flag() {
    let (_, mut dataset) = block_on(write_fragment_dataset("optimize-fragment-stats", 200));
    let manifest = Arc::make_mut(&mut dataset.manifest);
    let fragments = Arc::make_mut(&mut manifest.fragments);
    assert_eq!(fragments.len(), 2);
    assert_eq!(fragments[0].files.len(), 1);
    assert_eq!(fragments[1].files.len(), 1);
    for fragment in &mut *fragments {
        for file in &mut fragment.files {
            file.file_size_bytes = CachedFileSize::new(100);
        }
    }
    let overlay_file = {
        let mut file = fragments[0].files[0].clone();
        file.path = String::from("overlay.lance");
        file.file_size_bytes = CachedFileSize::new(25);
        file
    };
    fragments[0].overlays.push(DataOverlayFile {
        data_file: overlay_file,
        coverage: OverlayCoverage::dense(RoaringBitmap::from_iter([0u32])),
        committed_version: 1,
    });
    fragments[1].files[0].file_size_bytes = CachedFileSize::new(70);
    let unknown_overlay = {
        let mut file = fragments[1].files[0].clone();
        file.path = String::from("overlay-unknown.lance");
        file.file_size_bytes = CachedFileSize::unknown();
        file
    };
    fragments[1].overlays.push(DataOverlayFile {
        data_file: unknown_overlay,
        coverage: OverlayCoverage::dense(RoaringBitmap::from_iter([0u32])),
        committed_version: 1,
    });
    let handle = pointer(dataset);
    let mut len = 0usize;
    let stats_ptr = unsafe { lance_dataset_list_fragment_stats(handle, &raw mut len) };
    assert!(!stats_ptr.is_null());
    assert_eq!(len, 2);
    let stats = unsafe { std::slice::from_raw_parts(stats_ptr, len) };
    assert_eq!(stats[0].fragment_id, 0);
    assert_eq!(stats[0].num_rows, 100);
    assert_eq!(stats[0].disk_bytes, 125);
    assert_eq!(stats[0].disk_bytes_complete, 1);
    assert_eq!(stats[1].fragment_id, 1);
    assert_eq!(stats[1].num_rows, 100);
    assert_eq!(stats[1].disk_bytes, 70);
    assert_eq!(stats[1].disk_bytes_complete, 0);
    unsafe { lance_free_fragment_stats_list(stats_ptr, len) };
    drop(unsafe { Box::from_raw(handle.cast::<DatasetHandle>()) });
}

#[test]
fn latest_version_lists_manifest_versions_without_reading_manifests() {
    let schema = schema(false);
    let dir = temp_dir("optimize-latest-version");
    let uri = dir.to_string_lossy().to_string();
    let version = block_on(async {
        let reader = RecordBatchIterator::new(
            vec![Ok(batch(&schema, &[1, 2], &[10, 20]))],
            Arc::clone(&schema),
        );
        Dataset::write(reader, &uri, Some(WriteParams::default()))
            .await
            .unwrap();
        let reader =
            RecordBatchIterator::new(vec![Ok(batch(&schema, &[3], &[30]))], Arc::clone(&schema));
        Dataset::write(
            reader,
            &uri,
            Some(WriteParams {
                mode: WriteMode::Append,
                ..Default::default()
            }),
        )
        .await
        .unwrap()
        .manifest
        .version
    });
    let uri = CString::new(uri).unwrap();
    let latest = latest_version(uri.as_ptr());
    assert_eq!(latest, i64::try_from(version).unwrap());
    assert_eq!(lance_last_error_code(), 0);
    let missing_dir = temp_dir("optimize-latest-version-missing");
    let missing = CString::new(missing_dir.to_string_lossy().to_string()).unwrap();
    let rc = latest_version(missing.as_ptr());
    assert_eq!(rc, -1);
    let (code, message) = take_last_error();
    assert_ne!(code, 0);
    assert!(!message.is_empty());
    let rc = latest_version(ptr::null());
    assert_eq!(rc, -1);
    let (code, message) = take_last_error();
    assert_eq!(code, ErrorCode::InvalidArgument as i32);
    assert!(message.contains("uri is null"), "{message}");
}
