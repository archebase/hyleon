use std::collections::HashMap;
use std::ffi::{c_void, CString};
use std::ptr;
use std::sync::Arc;

use arrow::array::{Array, ArrayRef};
use arrow_array::builder::{FixedSizeListBuilder, Float32Builder};
use arrow_array::{
    new_null_array, BooleanArray, Float32Array, Int64Array, RecordBatch, RecordBatchIterator,
    StringArray,
};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::{
    arrow_schema_with_field_ids, relax_non_pk_nullability, schema_with_tombstone, DatasetMemWalExt,
    ShardManifestStore, WalAppender,
};
use lance::dataset::{WriteMode, WriteParams};
use lance::Dataset;

use crate::error::ErrorCode;
use crate::ffi::arrow_export::lance_free_schema;
use crate::ffi::knn::{
    lance_create_knn_stream_ir, lance_explain_knn_scan_ir, lance_get_knn_schema,
};
use crate::ffi::search::{
    lance_create_fts_stream_ir, lance_create_hybrid_stream_ir, lance_get_fts_schema,
};
use crate::ffi::test_support::{
    close_dataset_ptr, dataset_handle_ptr, drain, equality_filter_ir, lance_mem_wal_initialize,
    last_error_message, mem_wal_writer_close, mem_wal_writer_flush, mem_wal_writer_put,
    open_dataset_handle, open_writer, take_last_error, take_stream, take_string, TempDir,
};
use crate::ffi::types::SchemaHandle;
use crate::runtime;

use super::super::mem_wal_replay::{
    lance_dataset_mem_wal_count_rows, lance_dataset_mem_wal_fragment_count,
};

fn search_schema() -> Arc<ArrowSchema> {
    Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new(
            "vec",
            DataType::FixedSizeList(Arc::new(Field::new("item", DataType::Float32, true)), 2),
            false,
        ),
        Field::new("text", DataType::Utf8, false),
    ]))
}

fn vector_array(field: &Field, vectors: &[(f32, f32)]) -> ArrayRef {
    let (dim, child) = match field.data_type() {
        DataType::FixedSizeList(child, dim) => (*dim, child.clone()),
        other => panic!("unexpected vector type {other:?}"),
    };
    let mut builder = FixedSizeListBuilder::new(Float32Builder::new(), dim).with_field(child);
    for (x, y) in vectors {
        builder.values().append_value(*x);
        builder.values().append_value(*y);
        builder.append(true);
    }
    Arc::new(builder.finish())
}

fn search_batch(schema: &Arc<ArrowSchema>, rows: &[(i64, (f32, f32), &str)]) -> RecordBatch {
    let mut columns: Vec<ArrayRef> = Vec::with_capacity(schema.fields().len());
    for field in schema.fields() {
        columns.push(match field.name().as_str() {
            "id" => Arc::new(Int64Array::from(
                rows.iter().map(|(id, _, _)| *id).collect::<Vec<_>>(),
            )),
            "vec" => vector_array(
                field,
                &rows.iter().map(|(_, vec, _)| *vec).collect::<Vec<_>>(),
            ),
            "text" => Arc::new(StringArray::from(
                rows.iter().map(|(_, _, text)| *text).collect::<Vec<_>>(),
            )),
            "_tombstone" => Arc::new(BooleanArray::from(vec![false; rows.len()])),
            _ => new_null_array(field.data_type(), rows.len()),
        });
    }
    RecordBatch::try_new(Arc::clone(schema), columns).unwrap()
}

fn base_rows() -> [(i64, (f32, f32), &'static str); 3] {
    [
        (1, (0.0, 0.0), "puppy one"),
        (2, (1.0, 0.0), "kitten two"),
        (3, (0.0, 1.0), "puppy three"),
    ]
}

fn write_search_dataset(uri: &str) -> Dataset {
    let schema = search_schema();
    let batch = search_batch(&schema, &base_rows());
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

#[allow(clippy::needless_pass_by_value)]
fn mem_wal_options() -> serde_json::Value {
    serde_json::json!({
        "sharding": {"kind": "unsharded"},
        "primary_key_columns": ["id"],
        "writer_config_defaults": {
            "durable_write": false,
            "max_wal_flush_interval_ms": 10
        }
    })
}

fn take_schema(ptr: *mut c_void) -> Arc<ArrowSchema> {
    assert!(!ptr.is_null(), "{}", last_error_message());
    let schema = unsafe { &*(ptr as *const SchemaHandle) }.clone();
    unsafe { lance_free_schema(ptr) };
    schema
}

fn ids_with_metric(batches: &[RecordBatch], metric: &str) -> Vec<(i64, Option<f32>)> {
    let mut rows = Vec::new();
    for batch in batches {
        let ids = batch
            .column_by_name("id")
            .expect("id column")
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        let values = batch
            .column_by_name(metric)
            .unwrap_or_else(|| panic!("batch missing {metric}"))
            .as_any()
            .downcast_ref::<Float32Array>()
            .unwrap();
        for row in 0..batch.num_rows() {
            rows.push((
                ids.value(row),
                (!values.is_null(row)).then(|| values.value(row)),
            ));
        }
    }
    rows.sort_by_key(|(id, _)| *id);
    rows
}

fn sorted_ids(batches: &[RecordBatch]) -> Vec<i64> {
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
    ids.sort_unstable();
    ids
}

fn query_pointer(query: &[f32]) -> (*const f32, usize) {
    (query.as_ptr(), query.len())
}

fn knn_stream(
    dataset: *mut c_void,
    vector_column: &CString,
    query: &[f32],
    k: u64,
    filter_ir: Option<&[u8]>,
) -> *mut c_void {
    let (query_ptr, query_len) = query_pointer(query);
    let (filter_ptr, filter_len) =
        filter_ir.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    unsafe {
        lance_create_knn_stream_ir(
            dataset,
            vector_column.as_ptr(),
            query_ptr,
            query_len,
            k,
            0,
            0,
            filter_ptr,
            filter_len,
            0,
            1,
        )
    }
}

fn fts_stream(
    dataset: *mut c_void,
    text_column: &CString,
    query: &CString,
    k: u64,
    filter_ir: Option<&[u8]>,
) -> *mut c_void {
    let (filter_ptr, filter_len) =
        filter_ir.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    unsafe {
        lance_create_fts_stream_ir(
            dataset,
            text_column.as_ptr(),
            query.as_ptr(),
            k,
            filter_ptr,
            filter_len,
            0,
        )
    }
}

fn hybrid_stream(
    dataset: *mut c_void,
    vector_column: &CString,
    query: &[f32],
    text_column: &CString,
    text_query: &CString,
    k: u64,
    filter_ir: Option<&[u8]>,
) -> *mut c_void {
    let (query_ptr, query_len) = query_pointer(query);
    let (filter_ptr, filter_len) =
        filter_ir.map_or((ptr::null(), 0), |bytes| (bytes.as_ptr(), bytes.len()));
    unsafe {
        lance_create_hybrid_stream_ir(
            dataset,
            vector_column.as_ptr(),
            query_ptr,
            query_len,
            text_column.as_ptr(),
            text_query.as_ptr(),
            k,
            0,
            0,
            filter_ptr,
            filter_len,
            0,
            0,
            0.5,
            4,
        )
    }
}

#[test]
#[allow(clippy::too_many_lines)]
fn mem_wal_vector_fts_and_hybrid_search_include_base_and_active_memtable() {
    let dir = TempDir::new("active");
    let uri = dir.uri();
    let dataset = write_search_dataset(&uri);
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(handle, mem_wal_options()),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer(handle);
    let active = search_batch(
        &writer_schema,
        &[
            (2, (0.5, 0.0), "puppy two updated"),
            (4, (0.1, 0.0), "puppy four"),
        ],
    );
    assert_eq!(
        mem_wal_writer_put(writer, active),
        0,
        "{:?}",
        take_last_error()
    );

    let reader = open_dataset_handle(&uri);
    let vector_column = CString::new("vec").unwrap();
    let text_column = CString::new("text").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let text_query = CString::new("puppy").unwrap();

    let schema_ptr = unsafe {
        lance_get_knn_schema(
            reader,
            vector_column.as_ptr(),
            query.as_ptr(),
            query.len(),
            4,
            0,
            0,
            0,
            1,
        )
    };
    let schema = take_schema(schema_ptr);
    assert!(schema.field_with_name("_distance").is_ok());
    assert!(schema.field_with_name("vec").is_ok());

    let vector_batches = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&vector_batches), vec![1, 2, 3, 4]);
    let distance = ids_with_metric(&vector_batches, "_distance")
        .into_iter()
        .find(|(id, _)| *id == 1)
        .unwrap()
        .1
        .unwrap();
    assert!(distance.abs() < f32::EPSILON);

    let filter = equality_filter_ir("text", "puppy four");
    let filtered = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&filtered), vec![4]);

    let fts_schema = take_schema(unsafe {
        lance_get_fts_schema(reader, text_column.as_ptr(), text_query.as_ptr(), 10, 0)
    });
    assert!(fts_schema.field_with_name("_score").is_ok());
    let fts_batches = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&fts_batches), vec![1, 2, 3, 4]);
    let fts_filtered = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&fts_filtered), vec![4]);

    let hybrid_batches = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&hybrid_batches), vec![1, 2, 3, 4]);
    assert!(hybrid_batches
        .iter()
        .all(|batch| batch.schema().field_with_name("_hybrid_score").is_ok()));
    let hybrid_filtered = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        4,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&hybrid_filtered), vec![4]);

    let plan = unsafe {
        lance_explain_knn_scan_ir(
            reader,
            vector_column.as_ptr(),
            query.as_ptr(),
            query.len(),
            4,
            0,
            0,
            ptr::null(),
            0,
            0,
            1,
            0,
        )
    };
    assert!(!plan.is_null(), "{}", last_error_message());
    let plan_text = take_string(plan);
    assert!(!plan_text.is_empty());

    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 4);
    close_dataset_ptr(reader);
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}

#[test]
#[allow(clippy::too_many_lines)]
fn mem_wal_search_sees_wal_rows_when_no_sstable_exists() {
    let dir = TempDir::new("wal");
    let uri = dir.uri();
    let dataset = write_search_dataset(&uri);
    let base_fragments = i64::try_from(dataset.fragments().len()).expect("fragment count fits");
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(handle, mem_wal_options()),
        0,
        "{:?}",
        take_last_error()
    );
    close_dataset_ptr(handle);

    let dataset = runtime::block_on(Dataset::open(&uri)).unwrap().unwrap();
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
    let base = arrow_schema_with_field_ids(dataset.schema());
    let tombstoned = schema_with_tombstone(&base);
    let pk_columns = vec!["id".to_string()];
    let relaxed = relax_non_pk_nullability(&tombstoned, &pk_columns);
    let wal_batch = search_batch(&relaxed, &[(2, (0.2, 0.0), "puppy wal")]);
    let appender = runtime::block_on(WalAppender::open(
        Arc::clone(&store),
        location.path,
        &details.dir_id,
        shard_id,
        spec_id,
    ))
    .unwrap()
    .unwrap();
    runtime::block_on(appender.append(vec![wal_batch]))
        .unwrap()
        .unwrap();
    drop(appender);

    let reader = open_dataset_handle(&uri);
    let vector_column = CString::new("vec").unwrap();
    let text_column = CString::new("text").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let text_query = CString::new("puppy").unwrap();
    let vector_batches = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&vector_batches), vec![1, 2, 3]);
    let fts_batches = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&fts_batches), vec![1, 2, 3]);
    let hybrid_batches = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&hybrid_batches), vec![1, 2, 3]);
    let filter = equality_filter_ir("text", "puppy wal");
    let filtered = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&filtered), vec![2]);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 3);
    assert_eq!(
        unsafe { lance_dataset_mem_wal_fragment_count(reader) },
        base_fragments + 1
    );
    close_dataset_ptr(reader);
}

#[test]
#[allow(clippy::too_many_lines)]
fn mem_wal_search_supports_no_primary_key_base_and_active_generation() {
    let dir = TempDir::new("nopk");
    let uri = dir.uri();
    let dataset = write_search_dataset(&uri);
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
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
    let reader = open_dataset_handle(&uri);
    let vector_column = CString::new("vec").unwrap();
    let text_column = CString::new("text").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let text_query = CString::new("puppy").unwrap();
    let base_vector = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        3,
        None,
    )));
    assert_eq!(sorted_ids(&base_vector), vec![1, 2, 3]);
    let base_fts = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&base_fts), vec![1, 3]);
    let base_hybrid = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        3,
        None,
    )));
    assert_eq!(sorted_ids(&base_hybrid), vec![1, 2, 3]);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 3);
    close_dataset_ptr(reader);

    let writer = open_writer(handle);
    let active = search_batch(&writer_schema, &[(4, (0.2, 0.0), "puppy four")]);
    assert_eq!(
        mem_wal_writer_put(writer, active),
        0,
        "{:?}",
        take_last_error()
    );
    let reader = open_dataset_handle(&uri);
    let vector_batches = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&vector_batches), vec![1, 2, 3, 4]);
    let fts_batches = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&fts_batches), vec![1, 3, 4]);
    let hybrid_batches = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        4,
        None,
    )));
    assert_eq!(sorted_ids(&hybrid_batches), vec![1, 2, 3, 4]);
    let filter = equality_filter_ir("text", "puppy four");
    let filtered = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        4,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&filtered), vec![4]);
    let filtered_hybrid = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        4,
        Some(&filter),
    )));
    assert_eq!(sorted_ids(&filtered_hybrid), vec![4]);
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 4);
    close_dataset_ptr(reader);
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);

    let plain_dir = TempDir::new("plain");
    let plain_uri = plain_dir.uri();
    write_search_dataset(&plain_uri);
    let plain = open_dataset_handle(&plain_uri);
    let plain_batches = drain(take_stream(knn_stream(
        plain,
        &vector_column,
        &query,
        2,
        None,
    )));
    let plain_ids = sorted_ids(&plain_batches);
    assert_eq!(plain_ids.len(), 2);
    assert!(plain_ids.contains(&1));
    close_dataset_ptr(plain);
}

#[test]
#[allow(clippy::too_many_lines)]
fn mem_wal_search_supports_no_primary_key_flushed_generation_and_empty_results() {
    let dir = TempDir::new("nopkgen");
    let uri = dir.uri();
    let dataset = write_search_dataset(&uri);
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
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
    let generation = search_batch(
        &writer_schema,
        &[
            (4, (0.2, 0.0), "puppy four"),
            (5, (0.9, 0.0), "kitten five"),
        ],
    );
    assert_eq!(
        mem_wal_writer_put(writer, generation),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());

    let reader = open_dataset_handle(&uri);
    let vector_column = CString::new("vec").unwrap();
    let text_column = CString::new("text").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let text_query = CString::new("puppy").unwrap();
    let vector_batches = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        5,
        None,
    )));
    assert_eq!(sorted_ids(&vector_batches), vec![1, 2, 3, 4, 5]);
    let fts_batches = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&fts_batches), vec![1, 3, 4]);
    let hybrid_batches = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        5,
        None,
    )));
    assert_eq!(sorted_ids(&hybrid_batches), vec![1, 2, 3, 4, 5]);
    let filter = equality_filter_ir("text", "puppy four");
    assert_eq!(
        sorted_ids(&drain(take_stream(knn_stream(
            reader,
            &vector_column,
            &query,
            5,
            Some(&filter),
        )))),
        vec![4]
    );
    assert_eq!(
        sorted_ids(&drain(take_stream(fts_stream(
            reader,
            &text_column,
            &text_query,
            10,
            Some(&filter),
        )))),
        vec![4]
    );
    assert_eq!(
        sorted_ids(&drain(take_stream(hybrid_stream(
            reader,
            &vector_column,
            &query,
            &text_column,
            &text_query,
            5,
            Some(&filter),
        )))),
        vec![4]
    );
    let missing = equality_filter_ir("text", "missing");
    assert!(sorted_ids(&drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        5,
        Some(&missing),
    ))))
    .is_empty());
    assert!(sorted_ids(&drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        Some(&missing),
    ))))
    .is_empty());
    assert!(sorted_ids(&drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        5,
        Some(&missing),
    ))))
    .is_empty());
    assert_eq!(unsafe { lance_dataset_mem_wal_count_rows(reader) }, 5);

    let missing_column = CString::new("missing").unwrap();
    let missing_knn = knn_stream(reader, &missing_column, &query, 2, None);
    assert!(missing_knn.is_null());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::KnnStreamCreate as i32
    );
    let missing_fts = fts_stream(reader, &missing_column, &text_query, 10, None);
    assert!(missing_fts.is_null());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::FtsStreamCreate as i32
    );
    close_dataset_ptr(reader);
    close_dataset_ptr(handle);
}

#[test]
fn mem_wal_search_reports_unsupported_vector_columns() {
    let dir = TempDir::new("badvec");
    let uri = dir.uri();
    let schema = Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("vec", DataType::Utf8, false),
    ]));
    let batch = RecordBatch::try_new(
        Arc::clone(&schema),
        vec![
            Arc::new(Int64Array::from(vec![1])),
            Arc::new(StringArray::from(vec!["not a vector"])),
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
    assert_eq!(
        lance_mem_wal_initialize(handle, mem_wal_options()),
        0,
        "{:?}",
        take_last_error()
    );
    let reader = open_dataset_handle(&uri);
    let vector_column = CString::new("vec").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let schema_ptr = unsafe {
        lance_get_knn_schema(
            reader,
            vector_column.as_ptr(),
            query.as_ptr(),
            query.len(),
            1,
            0,
            0,
            0,
            1,
        )
    };
    assert!(schema_ptr.is_null());
    assert_eq!(
        crate::error::lance_last_error_code(),
        ErrorCode::KnnSchema as i32
    );
    assert!(last_error_message().contains("fixed-size vector column"));
    close_dataset_ptr(reader);
    close_dataset_ptr(handle);
}

#[path = "mem_wal_search_extra_tests.rs"]
mod extra;
