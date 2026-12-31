use std::collections::HashMap;
use std::ffi::c_void;
use std::ptr;
use std::sync::Arc;

use arrow::array::{Array, ArrayRef};
use arrow_array::{
    new_null_array, BooleanArray, Int64Array, RecordBatch, RecordBatchIterator, StringArray,
};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::{
    arrow_schema_with_field_ids, fence_shard, relax_non_pk_nullability, schema_with_tombstone,
    DatasetMemWalExt, ShardManifestStore, WalAppender,
};
use lance::dataset::{WriteMode, WriteParams};
use lance::Dataset;

use crate::error::{clear_last_error, lance_last_error_code, ErrorCode};
use crate::ffi::scan::{lance_create_dataset_stream_ir, DatasetScanOptions, ScanReadahead};
use crate::ffi::test_support::{
    close_dataset_ptr, dataset_handle_ptr, drain, equality_filter_ir, lance_mem_wal_initialize,
    mem_wal_writer_close, mem_wal_writer_flush, mem_wal_writer_put, open_dataset_handle,
    open_writer, take_last_error, take_stream, TempDir,
};
use crate::runtime;

use super::super::mem_wal_replay_cache::{
    memtables_resident_bytes, ReplayCache, ReplayCacheLimits,
};
use super::{
    lance_dataset_mem_wal_count_rows, lance_dataset_mem_wal_fragment_count,
    lance_dataset_mem_wal_live_bytes, load_state_with_cache,
};

const TEST_READAHEAD: ScanReadahead = ScanReadahead {
    fragment: 2,
    batch: 8,
};

fn simple_schema() -> Arc<ArrowSchema> {
    Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]))
}

fn simple_batch(ids: &[i64], prefix: &str) -> RecordBatch {
    let schema = simple_schema();
    let tags: Vec<String> = ids.iter().map(|id| format!("{prefix}-{id}")).collect();
    RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(ids.to_vec())),
            Arc::new(StringArray::from(tags)),
        ],
    )
    .unwrap()
}

fn extra_schema() -> Arc<ArrowSchema> {
    Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
        Field::new("extra", DataType::Utf8, true),
    ]))
}

fn extra_base_batch(rows: &[(i64, &str, &str)]) -> RecordBatch {
    let schema = extra_schema();
    RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(
                rows.iter().map(|(id, _, _)| *id).collect::<Vec<_>>(),
            )),
            Arc::new(StringArray::from(
                rows.iter().map(|(_, tag, _)| *tag).collect::<Vec<_>>(),
            )),
            Arc::new(StringArray::from(
                rows.iter().map(|(_, _, extra)| *extra).collect::<Vec<_>>(),
            )),
        ],
    )
    .unwrap()
}

fn write_dataset(uri: &str, schema: Arc<ArrowSchema>, batch: RecordBatch) -> Dataset {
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

fn write_simple_base(uri: &str, ids: &[i64]) -> Dataset {
    write_dataset(uri, simple_schema(), simple_batch(ids, "base"))
}

#[allow(clippy::needless_pass_by_value)]
fn open_stream(dataset: *mut c_void) -> *mut c_void {
    let options = DatasetScanOptions {
        limit: -1,
        offset: 0,
        readahead: TEST_READAHEAD,
    };
    unsafe {
        lance_create_dataset_stream_ir(dataset, ptr::null(), 0, ptr::null(), 0, &raw const options)
    }
}

fn sorted_simple_rows(batches: &[RecordBatch]) -> Vec<(i64, String)> {
    let mut rows = Vec::new();
    for batch in batches {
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
        for row in 0..batch.num_rows() {
            rows.push((ids.value(row), tags.value(row).to_string()));
        }
    }
    rows.sort();
    rows
}

fn sorted_extra_rows(batches: &[RecordBatch]) -> Vec<(i64, String, Option<String>)> {
    let mut rows = Vec::new();
    for batch in batches {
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
        let extras = batch
            .column_by_name("extra")
            .expect("extra column")
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        for row in 0..num_rows(batch) {
            rows.push((
                ids.value(row),
                tags.value(row).to_string(),
                (!extras.is_null(row)).then(|| extras.value(row).to_string()),
            ));
        }
    }
    rows.sort();
    rows
}

fn num_rows(batch: &RecordBatch) -> usize {
    batch.num_rows()
}

fn relaxed_schema(dataset: &Dataset) -> Arc<ArrowSchema> {
    let base = arrow_schema_with_field_ids(dataset.schema());
    let tombstoned = schema_with_tombstone(&base);
    let pk_columns: Vec<String> = dataset
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect();
    relax_non_pk_nullability(&tombstoned, &pk_columns)
}

fn relaxed_batch(
    schema: &Arc<ArrowSchema>,
    rows: &[(i64, Option<&str>, Option<&str>, bool)],
) -> RecordBatch {
    let mut columns: Vec<ArrayRef> = Vec::with_capacity(schema.fields().len());
    for field in schema.fields() {
        columns.push(match field.name().as_str() {
            "id" => Arc::new(Int64Array::from(
                rows.iter().map(|(id, _, _, _)| *id).collect::<Vec<_>>(),
            )),
            "tag" => {
                let values: Vec<Option<&str>> = rows.iter().map(|(_, tag, _, _)| *tag).collect();
                Arc::new(StringArray::from(values))
            }
            "extra" => {
                let values: Vec<Option<&str>> =
                    rows.iter().map(|(_, _, extra, _)| *extra).collect();
                Arc::new(StringArray::from(values))
            }
            "_tombstone" => Arc::new(BooleanArray::from(
                rows.iter()
                    .map(|(_, _, _, tombstone)| *tombstone)
                    .collect::<Vec<_>>(),
            )),
            _ => new_null_array(field.data_type(), rows.len()),
        });
    }
    RecordBatch::try_new(Arc::clone(schema), columns).unwrap()
}

fn old_schema_without_extra(dataset: &Dataset) -> Arc<ArrowSchema> {
    let base = arrow_schema_with_field_ids(dataset.schema());
    let id = base.field_with_name("id").unwrap().clone();
    let tag = base.field_with_name("tag").unwrap().clone();
    Arc::new(ArrowSchema::new_with_metadata(
        vec![id, tag],
        base.metadata().clone(),
    ))
}

fn create_replay_shard(
    prefix: &str,
    base_ids: &[i64],
) -> (
    TempDir,
    Arc<Dataset>,
    lance_index::mem_wal::MemWalIndexDetails,
    lance_index::mem_wal::ShardId,
    WalAppender,
) {
    let dir = TempDir::new(prefix);
    let uri = dir.uri();
    let dataset = write_simple_base(&uri, base_ids);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"]
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    close_dataset_ptr(handle);
    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
    let shard_id = lance_index::mem_wal::ShardId::from_u128(rand::random::<u128>());
    let spec_id = details
        .sharding_specs
        .first()
        .map_or(0, |spec| spec.spec_id);
    let manifest_store = ShardManifestStore::new(
        Arc::clone(&store),
        &location.path,
        &details.dir_id,
        shard_id,
        2,
    );
    runtime::block_on(manifest_store.initialize_shard(spec_id, HashMap::new()))
        .unwrap()
        .unwrap();
    let appender = runtime::block_on(WalAppender::open(
        Arc::clone(&store),
        location.path,
        &details.dir_id,
        shard_id,
        spec_id,
    ))
    .unwrap()
    .unwrap();
    (dir, dataset, details, shard_id, appender)
}

fn scan_state_rows(
    state: &super::MemWalReadSnapshot,
    dataset: &Arc<Dataset>,
) -> Vec<(i64, String)> {
    let pk_columns = super::primary_key_columns(dataset);
    let batch = runtime::block_on(
        state
            .scanner(Arc::clone(dataset), pk_columns)
            .try_into_batch(),
    )
    .unwrap()
    .unwrap();
    sorted_simple_rows(&[batch])
}

fn assert_state_rows(
    state: &super::MemWalReadSnapshot,
    dataset: &Arc<Dataset>,
    expected: &[(i64, &str)],
) {
    let expected = expected
        .iter()
        .map(|(id, tag)| (*id, (*tag).to_string()))
        .collect::<Vec<_>>();
    assert_eq!(scan_state_rows(state, dataset), expected);
}

fn append_rows(
    appender: &WalAppender,
    schema: &Arc<ArrowSchema>,
    rows: &[(i64, Option<&str>, Option<&str>, bool)],
) {
    runtime::block_on(appender.append(vec![relaxed_batch(schema, rows)]))
        .unwrap()
        .unwrap();
}

fn assert_stats(cache: &ReplayCache, expected: (u64, u64, u64)) {
    let stats = cache.stats();
    assert_eq!((stats.resets, stats.hits, stats.decoded_entries), expected);
}

fn advance_manifest(
    manifest_store: &ShardManifestStore,
    change: impl Fn(&mut lance_index::mem_wal::ShardManifest),
) {
    let current = runtime::block_on(manifest_store.refresh_latest())
        .unwrap()
        .unwrap()
        .unwrap();
    runtime::block_on(
        manifest_store.commit_update(current.writer_epoch, |manifest| {
            let mut next = manifest.clone();
            next.version += 1;
            change(&mut next);
            next
        }),
    )
    .unwrap()
    .unwrap();
}

#[test]
fn active_writer_memtables_are_readable_from_another_handle_and_close_cleans_registry() {
    let dir = TempDir::new("active");
    let uri = dir.uri();
    let dataset = write_simple_base(&uri, &[1, 2]);
    let base_fragments = i64::try_from(dataset.fragments().len()).expect("fragment count fits");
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
    let writer = open_writer(handle);
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[2, 3], "live")),
        0,
        "{:?}",
        take_last_error()
    );

    let symlink = dir.path().parent().unwrap().join(format!(
        "hyleon-mem-wal-replay-link-{}",
        rand::random::<u64>()
    ));
    std::os::unix::fs::symlink(dir.path(), &symlink).unwrap();
    let linked_uri = symlink.to_string_lossy().into_owned();
    let reader = open_dataset_handle(&linked_uri);
    let batches = drain(take_stream(open_stream(reader)));
    assert_eq!(
        sorted_simple_rows(&batches),
        vec![
            (1, "base-1".to_string()),
            (2, "live-2".to_string()),
            (3, "live-3".to_string()),
        ]
    );
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 3);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 1
    );
    close_dataset_ptr(reader);
    std::fs::remove_file(&symlink).unwrap();

    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    let reader = open_dataset_handle(&uri);
    let batches = drain(take_stream(open_stream(reader)));
    assert_eq!(
        sorted_simple_rows(&batches),
        vec![
            (1, "base-1".to_string()),
            (2, "live-2".to_string()),
            (3, "live-3".to_string()),
        ]
    );
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 3);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 1
    );
    close_dataset_ptr(reader);
    close_dataset_ptr(handle);
}

#[test]
#[allow(clippy::too_many_lines)]
fn manifest_without_sstables_replays_wal_entries_with_tombstones_schema_conform_and_filter() {
    let dir = TempDir::new("replay");
    let uri = dir.uri();
    let dataset = write_dataset(
        &uri,
        extra_schema(),
        extra_base_batch(&[
            (1, "base-1", "extra-1"),
            (2, "base-2", "extra-2"),
            (5, "base-5", "extra-5"),
        ]),
    );
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"]
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    close_dataset_ptr(handle);

    let dataset = runtime::block_on(Dataset::open(&uri)).unwrap().unwrap();
    let base_fragments = i64::try_from(dataset.fragments().len()).expect("fragment count fits");
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
    let shard_id: lance_index::mem_wal::ShardId =
        lance_index::mem_wal::ShardId::from_u128(rand::random::<u128>());
    let spec_id = details
        .sharding_specs
        .first()
        .map_or(0, |spec| spec.spec_id);
    let manifest_store = ShardManifestStore::new(
        Arc::clone(&store),
        &location.path,
        &details.dir_id,
        shard_id,
        2,
    );
    runtime::block_on(manifest_store.initialize_shard(spec_id, HashMap::new()))
        .unwrap()
        .unwrap();

    let schema = relaxed_schema(&dataset);
    let old_schema = old_schema_without_extra(&dataset);
    let old_batch = RecordBatch::try_new(
        Arc::clone(&old_schema),
        vec![
            Arc::new(Int64Array::from(vec![6])),
            Arc::new(StringArray::from(vec!["wal-6-old"])),
        ],
    )
    .unwrap();
    let first = WalAppender::open(
        Arc::clone(&store),
        location.path.clone(),
        &details.dir_id,
        shard_id,
        spec_id,
    );
    let first = runtime::block_on(first).unwrap().unwrap();
    runtime::block_on(first.append(vec![old_batch]))
        .unwrap()
        .unwrap();
    let first_epoch = first.writer_epoch();
    drop(first);
    runtime::block_on(fence_shard(
        Arc::clone(&store),
        &location.path,
        &details.dir_id,
        shard_id,
        first_epoch + 1,
    ))
    .unwrap()
    .unwrap();

    let second = runtime::block_on(WalAppender::open(
        Arc::clone(&store),
        location.path.clone(),
        &details.dir_id,
        shard_id,
        spec_id,
    ))
    .unwrap()
    .unwrap();
    let entry_one = relaxed_batch(
        &schema,
        &[
            (2, Some("wal-2"), None, false),
            (3, Some("wal-3"), None, false),
        ],
    );
    runtime::block_on(second.append(vec![entry_one]))
        .unwrap()
        .unwrap();
    let entry_two = relaxed_batch(
        &schema,
        &[
            (1, None, None, true),
            (3, Some("wal-3-new"), None, false),
            (4, Some("wal-4"), Some("extra-4"), false),
        ],
    );
    runtime::block_on(second.append(vec![entry_two]))
        .unwrap()
        .unwrap();
    drop(second);
    let wal_dir =
        lance::dataset::mem_wal::util::shard_wal_path(&location.path, &details.dir_id, &shard_id);
    let listed = runtime::block_on(store.list_with_delimiter(Some(&wal_dir)))
        .unwrap()
        .unwrap();
    let expected_wal: u64 = listed.objects.iter().map(|object| object.size).sum();
    assert!(expected_wal > 0);

    let reader = open_dataset_handle(&uri);
    let batches = drain(take_stream(open_stream(reader)));
    assert_eq!(
        sorted_extra_rows(&batches),
        vec![
            (2, "wal-2".to_string(), None),
            (3, "wal-3-new".to_string(), None),
            (4, "wal-4".to_string(), Some("extra-4".to_string())),
            (5, "base-5".to_string(), Some("extra-5".to_string())),
            (6, "wal-6-old".to_string(), None),
        ]
    );
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 5);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 1
    );
    let replay = runtime::block_on(super::load_state(&dataset, &details))
        .unwrap()
        .unwrap();
    let replay_bytes: u64 = replay
        .in_memory
        .values()
        .map(|memtables| u64::try_from(memtables_resident_bytes(memtables)).unwrap())
        .sum();
    assert!(replay_bytes > 0);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_live_bytes(reader) },
        i64::try_from(expected_wal + replay_bytes).unwrap()
    );
    close_dataset_ptr(reader);

    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let columns = vec!["tag".to_string()];
    let projected = super::super::mem_wal_read::scan_mem_wal_data(
        Arc::clone(&dataset),
        Some(&columns),
        None,
        None,
        None,
    )
    .unwrap();
    let projected_schema = projected.schema();
    let names: Vec<&str> = projected_schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect();
    assert_eq!(names, vec!["tag"]);
    let filter = crate::filter_ir::parse_filter_ir(&equality_filter_ir("tag", "wal-4")).unwrap();
    let filtered = super::super::mem_wal_read::scan_mem_wal_data(
        Arc::clone(&dataset),
        None,
        Some(filter),
        None,
        None,
    )
    .unwrap();
    assert_eq!(
        sorted_extra_rows(&[filtered]),
        vec![(4, "wal-4".to_string(), Some("extra-4".to_string()))]
    );
}

#[test]
fn flushed_generations_and_memory_layers_report_counts_and_fragments() {
    let dir = TempDir::new("counts");
    let uri = dir.uri();
    let dataset = write_simple_base(&uri, &[100]);
    let base_fragments = i64::try_from(dataset.fragments().len()).expect("fragment count fits");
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
    let reader = open_dataset_handle(&uri);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 1);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments
    );
    assert_eq!(unsafe { lance_dataset_mem_wal_live_bytes(reader) }, 0);
    close_dataset_ptr(reader);

    let writer = open_writer(handle);
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[1], "gen1")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[2], "gen2")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    let reader = open_dataset_handle(&uri);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 3);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 2
    );
    close_dataset_ptr(reader);

    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[3], "live")),
        0,
        "{:?}",
        take_last_error()
    );
    let reader = open_dataset_handle(&uri);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 4);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 3
    );
    let batches = drain(take_stream(open_stream(reader)));
    assert_eq!(
        sorted_simple_rows(&batches),
        vec![
            (1, "gen1-1".to_string()),
            (2, "gen2-2".to_string()),
            (3, "live-3".to_string()),
            (100, "base-100".to_string()),
        ]
    );
    close_dataset_ptr(reader);
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
fn mem_wal_count_bindings_report_errors_for_plain_and_null_datasets() {
    let dir = TempDir::new("plain");
    let uri = dir.uri();
    write_simple_base(&uri, &[1]);
    let plain = open_dataset_handle(&uri);
    clear_last_error();
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(plain) }, -1);
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetCountRows as i32);
    clear_last_error();
    assert_eq!(unsafe { lance_dataset_mem_wal_fragment_count(plain) }, -1);
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
    clear_last_error();
    assert_eq!(unsafe { lance_dataset_mem_wal_live_bytes(plain) }, -1);
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
    close_dataset_ptr(plain);

    clear_last_error();
    assert_eq!(
        unsafe { lance_dataset_mem_wal_count_rows(ptr::null_mut()) },
        -1
    );
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    clear_last_error();
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(ptr::null_mut()) },
        -1
    );
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    clear_last_error();
    assert_eq!(
        unsafe { lance_dataset_mem_wal_live_bytes(ptr::null_mut()) },
        -1
    );
    assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
}

#[test]
fn replay_cache_reuses_parsed_entries_and_refreshes_incrementally() {
    let (_dir, dataset, details, _shard_id, appender) = create_replay_shard("incremental", &[1]);
    let schema = relaxed_schema(&dataset);
    let cache = ReplayCache::new(ReplayCacheLimits::default());
    let load = || {
        runtime::block_on(load_state_with_cache(&dataset, &details, &cache, None))
            .unwrap()
            .unwrap()
    };
    append_rows(
        &appender,
        &schema,
        &[(2, Some("v1"), None, false), (3, Some("v3"), None, false)],
    );
    let first = load();
    assert_state_rows(&first, &dataset, &[(1, "base-1"), (2, "v1"), (3, "v3")]);
    assert_stats(&cache, (1, 0, 1));
    let second = load();
    assert_state_rows(&second, &dataset, &[(1, "base-1"), (2, "v1"), (3, "v3")]);
    assert_stats(&cache, (1, 1, 1));
    append_rows(
        &appender,
        &schema,
        &[(2, Some("v2"), None, false), (3, None, None, true)],
    );
    let third = load();
    assert_state_rows(&third, &dataset, &[(1, "base-1"), (2, "v2")]);
    assert_stats(&cache, (1, 2, 2));
    assert_state_rows(&first, &dataset, &[(1, "base-1"), (2, "v1"), (3, "v3")]);
}

#[test]
fn replay_cache_resets_when_manifest_advances() {
    let (_dir, dataset, details, shard_id, appender) = create_replay_shard("manifest", &[1]);
    let schema = relaxed_schema(&dataset);
    append_rows(&appender, &schema, &[(2, Some("wal-2"), None, false)]);
    let cache = ReplayCache::new(ReplayCacheLimits::default());
    let load = || {
        runtime::block_on(load_state_with_cache(&dataset, &details, &cache, None))
            .unwrap()
            .unwrap()
    };
    let first = load();
    assert_state_rows(&first, &dataset, &[(1, "base-1"), (2, "wal-2")]);
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
    let manifest_store =
        ShardManifestStore::new(store, &location.path, &details.dir_id, shard_id, 2);
    advance_manifest(&manifest_store, |next| next.current_generation += 1);
    let second = load();
    assert_state_rows(&second, &dataset, &[(1, "base-1"), (2, "wal-2")]);
    assert_stats(&cache, (2, 0, 2));
    advance_manifest(&manifest_store, |next| {
        next.replay_after_wal_entry_position = 1;
    });
    let third = load();
    assert!(third.in_memory.is_empty());
    assert_state_rows(&third, &dataset, &[(1, "base-1")]);
    assert_stats(&cache, (3, 0, 2));
}

#[test]
fn concurrent_replay_queries_share_cache_and_keep_snapshots_immutable() {
    let (_dir, dataset, details, _shard_id, appender) = create_replay_shard("concurrent", &[1]);
    let schema = relaxed_schema(&dataset);
    append_rows(&appender, &schema, &[(2, Some("v1"), None, false)]);
    let cache = ReplayCache::new(ReplayCacheLimits::default());
    let states = runtime::block_on(async {
        futures::future::try_join_all(
            (0..8).map(|_| load_state_with_cache(&dataset, &details, &cache, None)),
        )
        .await
    })
    .unwrap()
    .unwrap();
    for state in &states {
        assert_state_rows(state, &dataset, &[(1, "base-1"), (2, "v1")]);
    }
    assert_stats(&cache, (1, 7, 1));
    append_rows(&appender, &schema, &[(3, Some("v3"), None, false)]);
    let next_states = runtime::block_on(async {
        futures::future::try_join_all(
            (0..8).map(|_| load_state_with_cache(&dataset, &details, &cache, None)),
        )
        .await
    })
    .unwrap()
    .unwrap();
    for state in &next_states {
        assert_state_rows(state, &dataset, &[(1, "base-1"), (2, "v1"), (3, "v3")]);
    }
    assert_stats(&cache, (1, 15, 2));
    assert_state_rows(&states[0], &dataset, &[(1, "base-1"), (2, "v1")]);
}

#[test]
fn live_bytes_includes_live_memtable_resident_bytes() {
    let dir = TempDir::new("livebytes");
    let uri = dir.uri();
    let dataset = write_simple_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {
                    "durable_write": false,
                    "max_wal_flush_interval_ms": 3_600_000
                }
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer(handle);
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[1, 2], "live")),
        0,
        "{:?}",
        take_last_error()
    );
    let reader = open_dataset_handle(&uri);
    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let live = runtime::block_on(super::super::mem_wal_registry::live_in_memory_memtables(
        &dataset,
        &details.dir_id,
    ))
    .unwrap()
    .unwrap();
    let resident: u64 = live
        .values()
        .map(|memtables| u64::try_from(memtables_resident_bytes(memtables)).unwrap())
        .sum();
    assert!(resident > 0);
    let bytes = unsafe { lance_dataset_mem_wal_live_bytes(reader) };
    assert!(bytes >= i64::try_from(resident).unwrap());
    close_dataset_ptr(reader);
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
fn replay_skips_wal_entries_whose_generation_is_already_flushed() {
    let dir = TempDir::new("covered");
    let uri = dir.uri();
    let dataset = write_simple_base(&uri, &[1]);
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
    let writer = open_writer(handle);
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[2], "gen1")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(
        mem_wal_writer_put(writer, simple_batch(&[3], "gen2")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);

    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let shard_id = *runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap()
        .first()
        .expect("shard");
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let location = dataset.branch_location();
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
        .expect("manifest");
    assert_eq!(manifest.current_generation, 3);
    advance_manifest(&manifest_store, |next| {
        next.replay_after_wal_entry_position = 0;
    });

    let state = runtime::block_on(super::load_state(&dataset, &details))
        .unwrap()
        .unwrap();
    assert!(
        state.in_memory.is_empty(),
        "both generations are in SSTables; replay must not rebuild them"
    );
    assert_state_rows(
        &state,
        &dataset,
        &[(1, "base-1"), (2, "gen1-2"), (3, "gen2-3")],
    );
}
