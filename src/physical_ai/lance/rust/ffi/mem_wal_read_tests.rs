use std::ffi::{c_char, c_void, CString};
use std::ptr;
use std::sync::Arc;

use arrow::array::Array;
use arrow_array::{Int64Array, RecordBatch, RecordBatchIterator, StringArray};
use lance::dataset::mem_wal::{DatasetMemWalExt, ShardManifestStore};
use lance::dataset::transaction::{Operation, Transaction};
use lance::dataset::{CommitBuilder, WriteMode, WriteParams};
use lance::Dataset;
use lance_index::mem_wal::CompactedSsTable;

use crate::error::{clear_last_error, lance_last_error_code, ErrorCode};
use crate::ffi::mem_wal::mem_wal_writer::write_batches_to_mem_wal;
use crate::ffi::scan::{lance_create_dataset_stream_ir, DatasetScanOptions, ScanReadahead};
use crate::ffi::schema_evolution::lance_dataset_update_field_metadata;
use crate::ffi::test_support::{
    close_dataset_ptr, dataset_handle_ptr, drain, equality_filter_ir, keys_batch,
    lance_mem_wal_initialize, last_error_message, mem_wal_writer_close, mem_wal_writer_delete,
    mem_wal_writer_flush, mem_wal_writer_put, open_dataset_handle, open_writer, row_batch,
    table_schema, take_last_error, take_stream, TempDir,
};
use crate::ffi::types::StreamHandle;
use crate::runtime;

const TEST_READAHEAD: ScanReadahead = ScanReadahead {
    fragment: 2,
    batch: 8,
};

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

fn open_stream(
    dataset: *mut c_void,
    columns: &[&str],
    filter_ir: Option<&[u8]>,
    limit: i64,
    offset: i64,
) -> *mut c_void {
    let owned: Vec<CString> = columns
        .iter()
        .map(|name| CString::new(*name).unwrap())
        .collect();
    let ptrs: Vec<*const c_char> = owned.iter().map(|name| name.as_ptr()).collect();
    let (filter_ptr, filter_len) =
        filter_ir.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    let options = DatasetScanOptions {
        limit,
        offset,
        readahead: TEST_READAHEAD,
    };
    unsafe {
        lance_create_dataset_stream_ir(
            dataset,
            if ptrs.is_empty() {
                ptr::null()
            } else {
                ptrs.as_ptr()
            },
            ptrs.len(),
            filter_ptr,
            filter_len,
            &raw const options,
        )
    }
}

fn rows_in_order(batches: &[RecordBatch]) -> Vec<(i64, String)> {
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
    rows
}

fn sorted_rows(batches: &[RecordBatch]) -> Vec<(i64, String)> {
    let mut rows = rows_in_order(batches);
    rows.sort();
    rows
}

fn sorted_tags(batches: &[RecordBatch]) -> Vec<String> {
    let mut tags = Vec::new();
    for batch in batches {
        let column = batch
            .column_by_name("tag")
            .expect("tag column")
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        tags.extend((0..batch.num_rows()).map(|row| column.value(row).to_string()));
    }
    tags.sort();
    tags
}

fn ids_in_order(batches: &[RecordBatch]) -> Vec<i64> {
    let mut ids = Vec::new();
    for batch in batches {
        let column = batch
            .column_by_name("id")
            .expect("id column")
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        ids.extend(column.values().iter().copied());
    }
    ids
}

fn mark_compacted(uri: &str, generation: u64) {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let shard_ids = runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap();
    let compacted = shard_ids
        .into_iter()
        .map(|shard_id| CompactedSsTable::new(shard_id, generation))
        .collect();
    let transaction = Transaction::new(
        dataset.manifest.version,
        Operation::UpdateMemWalState {
            compacted_sstables: compacted,
            dir_id: details.dir_id,
        },
        None,
    );
    runtime::block_on(CommitBuilder::new(Arc::new(dataset)).execute(transaction))
        .unwrap()
        .unwrap();
}

fn seed(uri: &str) {
    let dataset = write_base(uri, &[1, 2, 3, 4]);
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
        mem_wal_writer_put(writer, row_batch(&[2, 5], "gen1")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(
        mem_wal_writer_delete(writer, keys_batch(&[3])),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(
        mem_wal_writer_put(writer, row_batch(&[6], "gen2")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

fn expected_seed_rows() -> Vec<(i64, String)> {
    vec![
        (1, "base-1".to_string()),
        (2, "gen1-2".to_string()),
        (4, "base-4".to_string()),
        (5, "gen1-5".to_string()),
        (6, "gen2-6".to_string()),
    ]
}

#[test]
fn merges_base_and_flushed_generations_with_tombstones() {
    let dir = TempDir::new("merge");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    let batches = drain(take_stream(open_stream(dataset, &[], None, -1, 0)));
    assert_eq!(sorted_rows(&batches), expected_seed_rows());
    let schema = batches[0].schema();
    let names: Vec<&str> = schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect();
    assert_eq!(names, vec!["id", "tag"]);

    close_dataset_ptr(dataset);
}

#[test]
fn projects_only_the_requested_columns() {
    let dir = TempDir::new("projection");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    let batches = drain(take_stream(open_stream(dataset, &["tag"], None, -1, 0)));
    let mut expected: Vec<String> = expected_seed_rows()
        .into_iter()
        .map(|(_, tag)| tag)
        .collect();
    expected.sort();
    assert_eq!(sorted_tags(&batches), expected);
    for batch in &batches {
        let schema = batch.schema();
        let names: Vec<&str> = schema
            .fields()
            .iter()
            .map(|field| field.name().as_str())
            .collect();
        assert_eq!(names, vec!["tag"]);
    }

    close_dataset_ptr(dataset);
}

#[test]
fn filters_rows_after_dedup_and_tombstones() {
    let dir = TempDir::new("filter");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    let filter = equality_filter_ir("tag", "gen1-2");
    let batches = drain(take_stream(open_stream(dataset, &[], Some(&filter), -1, 0)));
    assert_eq!(sorted_rows(&batches), vec![(2, "gen1-2".to_string())]);

    let filter = equality_filter_ir("tag", "base-3");
    let batches = drain(take_stream(open_stream(dataset, &[], Some(&filter), -1, 0)));
    assert!(batches.iter().all(|batch| batch.num_rows() == 0));

    close_dataset_ptr(dataset);
}

#[test]
fn applies_limit_and_offset_after_merging() {
    let dir = TempDir::new("limit");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    let full = rows_in_order(&drain(take_stream(open_stream(dataset, &[], None, -1, 0))));
    assert_eq!(full.len(), 5);

    let limited = rows_in_order(&drain(take_stream(open_stream(dataset, &[], None, 2, 1))));
    assert_eq!(limited, full[1..3]);

    let offset_only = rows_in_order(&drain(take_stream(open_stream(dataset, &[], None, -1, 2))));
    assert_eq!(offset_only, full[2..]);

    close_dataset_ptr(dataset);
}

#[test]
fn rejects_a_limit_below_minus_one_and_a_negative_offset() {
    let dir = TempDir::new("limit-invalid");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    clear_last_error();
    let stream = open_stream(dataset, &[], None, -2, 0);
    assert!(stream.is_null());
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
    assert_eq!(last_error_message(), "limit must be >= -1");

    clear_last_error();
    let stream = open_stream(dataset, &[], None, -1, -1);
    assert!(stream.is_null());
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
    assert_eq!(last_error_message(), "offset must be non-negative");

    close_dataset_ptr(dataset);
}

#[test]
fn excludes_compacted_generations() {
    let dir = TempDir::new("compacted");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[1, 2]);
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
        mem_wal_writer_put(writer, row_batch(&[3], "gen1")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);

    let dataset = runtime::block_on(Dataset::open(&uri)).unwrap().unwrap();
    let details = runtime::block_on(dataset.mem_wal_index_details())
        .unwrap()
        .unwrap()
        .expect("mem_wal index");
    let shard_ids = runtime::block_on(dataset.list_mem_wal_latest_shard_ids())
        .unwrap()
        .unwrap();
    let shard_id = *shard_ids.first().expect("shard");
    let store = runtime::block_on(dataset.object_store(None))
        .unwrap()
        .unwrap();
    let manifest_store = ShardManifestStore::new(
        Arc::clone(&store),
        &dataset.branch_location().path,
        &details.dir_id,
        shard_id,
        2,
    );
    let manifest = runtime::block_on(manifest_store.latest())
        .unwrap()
        .unwrap()
        .expect("manifest");
    let generation = manifest
        .sstables
        .iter()
        .map(|sstable| sstable.generation)
        .max()
        .expect("sstable");
    let transaction = Transaction::new(
        dataset.manifest.version,
        Operation::UpdateMemWalState {
            compacted_sstables: vec![CompactedSsTable::new(shard_id, generation)],
            dir_id: details.dir_id,
        },
        None,
    );
    runtime::block_on(CommitBuilder::new(Arc::new(dataset)).execute(transaction))
        .unwrap()
        .unwrap();

    let dataset_handle = open_dataset_handle(&uri);
    let stream = take_stream(open_stream(dataset_handle, &[], None, -1, 0));
    assert!(matches!(stream, StreamHandle::Lance(_)));
    let batches = drain(stream);
    assert_eq!(
        sorted_rows(&batches),
        vec![(1, "base-1".to_string()), (2, "base-2".to_string())]
    );
    let stream = take_stream(open_stream(dataset_handle, &["_rowid"], None, -1, 0));
    assert!(matches!(stream, StreamHandle::Lance(_)));
    let batches = drain(stream);
    assert!(!batches.is_empty());
    let mut rows = 0;
    for batch in &batches {
        assert_eq!(batch.num_columns(), 1);
        let schema = batch.schema();
        assert_eq!(schema.field(0).name().as_str(), "_rowid");
        assert_eq!(batch.column(0).null_count(), 0);
        rows += batch.num_rows();
    }
    assert_eq!(rows, 2);
    close_dataset_ptr(dataset_handle);
}

#[test]
fn non_mem_wal_dataset_keeps_the_lance_stream_path() {
    let dir = TempDir::new("plain");
    let uri = dir.uri();
    write_base(&uri, &[1, 2, 3]);
    let dataset = open_dataset_handle(&uri);

    let stream = take_stream(open_stream(dataset, &[], None, -1, 0));
    assert!(matches!(stream, StreamHandle::Lance(_)));
    let batches = drain(stream);
    assert_eq!(
        sorted_rows(&batches),
        vec![
            (1, "base-1".to_string()),
            (2, "base-2".to_string()),
            (3, "base-3".to_string()),
        ]
    );

    close_dataset_ptr(dataset);
}

#[test]
fn scan_mem_wal_data_applies_columns_filter_and_limit() {
    let dir = TempDir::new("batch");
    let uri = dir.uri();
    seed(&uri);
    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());

    let batch = super::scan_mem_wal_data(Arc::clone(&dataset), None, None, None, None).unwrap();
    assert_eq!(sorted_rows(&[batch]), expected_seed_rows());

    let columns = vec!["tag".to_string()];
    let batch =
        super::scan_mem_wal_data(Arc::clone(&dataset), Some(&columns), None, None, None).unwrap();
    let schema = batch.schema();
    let names: Vec<&str> = schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect();
    assert_eq!(names, vec!["tag"]);
    let mut expected: Vec<String> = expected_seed_rows()
        .into_iter()
        .map(|(_, tag)| tag)
        .collect();
    expected.sort();
    assert_eq!(sorted_tags(&[batch]), expected);

    let filter = crate::filter_ir::parse_filter_ir(&equality_filter_ir("tag", "gen1-2")).unwrap();
    let batch =
        super::scan_mem_wal_data(Arc::clone(&dataset), None, Some(filter), Some(1), None).unwrap();
    assert_eq!(sorted_rows(&[batch]), vec![(2, "gen1-2".to_string())]);

    let full =
        rows_in_order(&[
            super::scan_mem_wal_data(Arc::clone(&dataset), None, None, None, None).unwrap(),
        ]);
    let limited = rows_in_order(&[super::scan_mem_wal_data(
        Arc::clone(&dataset),
        None,
        None,
        Some(2),
        Some(1),
    )
    .unwrap()]);
    assert_eq!(limited, full[1..3]);

    let plain_dir = TempDir::new("batch-plain");
    let plain_uri = plain_dir.uri();
    write_base(&plain_uri, &[1]);
    let plain = Arc::new(
        runtime::block_on(Dataset::open(&plain_uri))
            .unwrap()
            .unwrap(),
    );
    let err = super::scan_mem_wal_data(plain, None, None, None, None).unwrap_err();
    assert!(matches!(err.code, ErrorCode::DatasetScan));
    assert!(err.message.contains("not enabled"), "{}", err.message);
}

#[test]
fn primary_key_metadata_survives_initialize_and_mem_wal_write_scan() {
    let dir = TempDir::new("sql-pk-flow");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[100]);
    let handle = dataset_handle_ptr(dataset);
    let field = CString::new("id").unwrap();
    let key = CString::new("lance-schema:unenforced-primary-key:position").unwrap();
    let value = CString::new("1").unwrap();
    let rc = unsafe {
        lance_dataset_update_field_metadata(handle, field.as_ptr(), key.as_ptr(), value.as_ptr())
    };
    assert_eq!(rc, 0, "{:?}", take_last_error());
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "bucket", "column": "id", "num_buckets": 4},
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
    close_dataset_ptr(handle);

    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    assert_eq!(dataset.schema().unenforced_primary_key().len(), 1);
    write_batches_to_mem_wal(
        Arc::clone(&dataset),
        vec![row_batch(&[1, 2], "row")],
        ErrorCode::MemWalWriterPut,
        "test insert",
    )
    .unwrap();

    let handle = open_dataset_handle(&uri);
    let batches = drain(take_stream(open_stream(handle, &[], None, -1, 0)));
    assert_eq!(
        sorted_rows(&batches),
        vec![
            (1, "row-1".to_string()),
            (2, "row-2".to_string()),
            (100, "base-100".to_string()),
        ]
    );
    close_dataset_ptr(handle);
}

#[test]
fn no_pk_mem_wal_scans_base_and_generations_with_filter_and_limit() {
    let dir = TempDir::new("no-pk");
    let uri = dir.uri();
    let dataset = write_base(&uri, &[1, 2]);
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "unsharded"},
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
        mem_wal_writer_put(writer, row_batch(&[3, 4], "gen1")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(
        mem_wal_writer_put(writer, row_batch(&[5], "gen2")),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);

    let handle = open_dataset_handle(&uri);
    let full = drain(take_stream(open_stream(handle, &[], None, -1, 0)));
    assert_eq!(
        sorted_rows(&full),
        vec![
            (1, "base-1".to_string()),
            (2, "base-2".to_string()),
            (3, "gen1-3".to_string()),
            (4, "gen1-4".to_string()),
            (5, "gen2-5".to_string()),
        ]
    );

    let filter = equality_filter_ir("tag", "gen1-4");
    let batches = drain(take_stream(open_stream(
        handle,
        &["id"],
        Some(&filter),
        -1,
        0,
    )));
    let schema = batches[0].schema();
    let names: Vec<&str> = schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect();
    assert_eq!(names, vec!["id"]);
    assert_eq!(ids_in_order(&batches), vec![4]);

    let ordered = rows_in_order(&full);
    let limited = rows_in_order(&drain(take_stream(open_stream(handle, &[], None, 2, 1))));
    assert_eq!(limited, ordered[1..3]);
    let offset_only = rows_in_order(&drain(take_stream(open_stream(handle, &[], None, -1, 2))));
    assert_eq!(offset_only, ordered[2..]);

    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let batch = super::scan_mem_wal_data(dataset, None, None, Some(2), Some(1)).unwrap();
    assert_eq!(rows_in_order(&[batch]), ordered[1..3]);

    mark_compacted(&uri, 1);
    close_dataset_ptr(handle);
    let handle = open_dataset_handle(&uri);
    let batches = drain(take_stream(open_stream(handle, &[], None, -1, 0)));
    assert_eq!(
        sorted_rows(&batches),
        vec![
            (1, "base-1".to_string()),
            (2, "base-2".to_string()),
            (5, "gen2-5".to_string()),
        ]
    );
    close_dataset_ptr(handle);
}

#[test]
fn mem_wal_rejects_invalid_filter_ir_and_system_column_projection() {
    let dir = TempDir::new("rejections");
    let uri = dir.uri();
    seed(&uri);
    let dataset = open_dataset_handle(&uri);

    clear_last_error();
    let stream = open_stream(dataset, &[], Some(b"LFT1\x02"), -1, 0);
    assert!(stream.is_null());
    assert_eq!(lance_last_error_code(), ErrorCode::FilterIrRejected as i32);
    let message = last_error_message();
    assert!(
        message.starts_with("lance_create_dataset_stream_ir: filter_ir"),
        "unexpected message: {message}"
    );

    clear_last_error();
    let stream = open_stream(dataset, &["_rowid"], None, -1, 0);
    assert!(stream.is_null());
    assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
    let message = last_error_message();
    assert!(message.contains("_rowid"), "unexpected message: {message}");

    close_dataset_ptr(dataset);
}

#[test]
fn point_lookup_uses_the_primary_key_column_type_for_the_shard() {
    use crate::ffi::test_support::integer_equality_filter_ir;
    use crate::ffi::types::{DatasetHandle, MemWalVisibility};
    use arrow_array::Int32Array;
    use arrow_schema::{DataType, Field, Schema};

    let dir = TempDir::new("int32-pk-point-lookup");
    let uri = dir.uri();
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int32, false),
        Field::new("tag", DataType::Utf8, false),
    ]));
    let base = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int32Array::from(vec![7])),
            Arc::new(StringArray::from(vec!["base-7"])),
        ],
    )
    .unwrap();
    let reader = RecordBatchIterator::new(vec![Ok(base)], schema.clone());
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
    assert_eq!(
        lance_mem_wal_initialize(
            handle,
            serde_json::json!({
                "sharding": {"kind": "bucket", "column": "id", "num_buckets": 16},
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
    close_dataset_ptr(handle);

    let dataset = Arc::new(runtime::block_on(Dataset::open(&uri)).unwrap().unwrap());
    let wal_row = RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int32Array::from(vec![42])),
            Arc::new(StringArray::from(vec!["wal-42"])),
        ],
    )
    .unwrap();
    write_batches_to_mem_wal(
        Arc::clone(&dataset),
        vec![wal_row],
        ErrorCode::MemWalWriterPut,
        "test insert",
    )
    .unwrap();
    let visibility = Arc::new(MemWalVisibility::default());
    let handle = Box::into_raw(Box::new(
        DatasetHandle::new(dataset).with_mem_wal_visibility(Some(visibility)),
    ))
    .cast::<c_void>();

    let ids = |batches: &[RecordBatch]| -> Vec<i32> {
        let mut ids = Vec::new();
        for batch in batches {
            let column = batch
                .column_by_name("id")
                .expect("id column")
                .as_any()
                .downcast_ref::<Int32Array>()
                .unwrap();
            ids.extend(column.values().iter().copied());
        }
        ids.sort_unstable();
        ids
    };
    let full = drain(take_stream(open_stream(handle, &[], None, -1, 0)));
    assert_eq!(ids(&full), vec![7, 42]);
    let filter = integer_equality_filter_ir("id", 42);
    let lookup = drain(take_stream(open_stream(handle, &[], Some(&filter), -1, 0)));
    assert_eq!(ids(&lookup), vec![42]);
    close_dataset_ptr(handle);
}
