use std::ffi::CString;
use std::sync::Arc;

use arrow_array::{Float32Array, RecordBatch, RecordBatchIterator};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::{NewColumnTransform, WriteMode, WriteParams};
use lance::Dataset;

use super::*;
use crate::ffi::test_support::{
    is_null_filter_ir, mem_wal_writer_close, mem_wal_writer_flush, mem_wal_writer_put,
    no_pk_options, open_dataset_handle, open_writer,
};
use crate::runtime;

fn write_rows_dataset(uri: &str, rows: &[(i64, (f32, f32), &str)]) -> Dataset {
    let schema = search_schema();
    let batch = search_batch(&schema, rows);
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

fn assert_note_column_all_null(batches: &[RecordBatch]) {
    let mut rows = 0;
    for batch in batches {
        let note = batch.column_by_name("note").expect("note column");
        assert_eq!(note.data_type(), &DataType::Utf8);
        assert_eq!(note.null_count(), batch.num_rows());
        rows += batch.num_rows();
    }
    assert!(rows > 0);
}

fn metric_at(batch: &RecordBatch, name: &str, row: usize) -> Option<f32> {
    let column = batch
        .column_by_name(name)
        .unwrap_or_else(|| panic!("missing {name}"))
        .as_any()
        .downcast_ref::<Float32Array>()
        .unwrap();
    (!column.is_null(row)).then_some(column.value(row))
}

#[test]
#[allow(clippy::too_many_lines)]
fn mem_wal_search_no_primary_key_reads_old_generation_after_schema_add() {
    let dir = TempDir::new("nopk-schema");
    let uri = dir.uri();
    let dataset = write_search_dataset(&uri);
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(handle, no_pk_options()),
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
    let mut evolved = runtime::block_on(Dataset::open(&uri)).unwrap().unwrap();
    let added = Arc::new(ArrowSchema::new(vec![Field::new(
        "note",
        DataType::Utf8,
        true,
    )]));
    runtime::block_on(evolved.add_columns(NewColumnTransform::AllNulls(added), None, None))
        .unwrap()
        .unwrap();
    close_dataset_ptr(handle);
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
    assert_note_column_all_null(&vector_batches);
    let fts_batches = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        None,
    )));
    assert_eq!(sorted_ids(&fts_batches), vec![1, 3, 4]);
    assert_note_column_all_null(&fts_batches);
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
    assert_note_column_all_null(&hybrid_batches);
    let missing_filter = equality_filter_ir("note", "x");
    for batches in [
        drain(take_stream(knn_stream(
            reader,
            &vector_column,
            &query,
            5,
            Some(&missing_filter),
        ))),
        drain(take_stream(fts_stream(
            reader,
            &text_column,
            &text_query,
            10,
            Some(&missing_filter),
        ))),
        drain(take_stream(hybrid_stream(
            reader,
            &vector_column,
            &query,
            &text_column,
            &text_query,
            5,
            Some(&missing_filter),
        ))),
    ] {
        assert!(sorted_ids(&batches).is_empty());
    }
    let null_filter = is_null_filter_ir("note");
    let null_knn = drain(take_stream(knn_stream(
        reader,
        &vector_column,
        &query,
        5,
        Some(&null_filter),
    )));
    assert_eq!(sorted_ids(&null_knn), vec![1, 2, 3, 4, 5]);
    assert_note_column_all_null(&null_knn);
    let null_fts = drain(take_stream(fts_stream(
        reader,
        &text_column,
        &text_query,
        10,
        Some(&null_filter),
    )));
    assert_eq!(sorted_ids(&null_fts), vec![1, 3, 4]);
    assert_note_column_all_null(&null_fts);
    let null_hybrid = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        5,
        Some(&null_filter),
    )));
    assert_eq!(sorted_ids(&null_hybrid), vec![1, 2, 3, 4, 5]);
    assert_note_column_all_null(&null_hybrid);
    let text_filter = equality_filter_ir("text", "puppy four");
    assert_eq!(
        sorted_ids(&drain(take_stream(knn_stream(
            reader,
            &vector_column,
            &query,
            5,
            Some(&text_filter),
        )))),
        vec![4]
    );
    assert_eq!(
        sorted_ids(&drain(take_stream(fts_stream(
            reader,
            &text_column,
            &text_query,
            10,
            Some(&text_filter),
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
            Some(&text_filter),
        )))),
        vec![4]
    );
    close_dataset_ptr(reader);
}

fn duplicate_rows() -> Vec<(i64, (f32, f32), &'static str)> {
    let mut rows = Vec::new();
    for _ in 0..4 {
        rows.push((9, (0.2, 0.2), "puppy quiet"));
    }
    rows.push((1, (100.0, 100.0), "zzz one"));
    rows.push((2, (100.0, 100.0), "zzz two"));
    rows
}

fn duplicate_generation_rows() -> Vec<(i64, (f32, f32), &'static str)> {
    let mut rows = Vec::new();
    for _ in 0..4 {
        rows.push((9, (0.2, 0.2), "puppy quiet"));
    }
    for index in 0..50_u16 {
        rows.push((
            1000 + i64::from(index),
            (1000.0 + f32::from(index), 1000.0),
            "zzz filler",
        ));
    }
    rows
}

fn assert_duplicate_hybrid_rows(reader: *mut std::ffi::c_void) {
    let vector_column = CString::new("vec").unwrap();
    let text_column = CString::new("text").unwrap();
    let query: [f32; 2] = [0.0, 0.0];
    let text_query = CString::new("puppy").unwrap();
    let batches = drain(take_stream(hybrid_stream(
        reader,
        &vector_column,
        &query,
        &text_column,
        &text_query,
        1,
        None,
    )));
    let mut rows = 0;
    for batch in &batches {
        for row in 0..batch.num_rows() {
            let distance = metric_at(batch, "_distance", row);
            let score = metric_at(batch, "_score", row);
            let hybrid = metric_at(batch, "_hybrid_score", row).expect("hybrid score");
            assert!(
                distance.is_some() != score.is_some(),
                "duplicate rows must keep separate source identities: distance={distance:?} score={score:?}"
            );
            assert!((hybrid - 0.25).abs() < 1e-6, "hybrid score {hybrid}");
            rows += 1;
        }
    }
    assert_eq!(rows, 1);
}

#[test]
fn mem_wal_hybrid_no_primary_key_merges_duplicate_rows_by_source_identity() {
    let dir = TempDir::new("nopk-dup-gen");
    let uri = dir.uri();
    let dataset = write_rows_dataset(&uri, &duplicate_rows());
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(handle, no_pk_options()),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer(handle);
    let generation = search_batch(&writer_schema, &duplicate_generation_rows());
    assert_eq!(
        mem_wal_writer_put(writer, generation),
        0,
        "{:?}",
        take_last_error()
    );
    assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    let reader = open_dataset_handle(&uri);
    assert_duplicate_hybrid_rows(reader);
    close_dataset_ptr(reader);
    close_dataset_ptr(handle);
}

#[test]
fn mem_wal_hybrid_no_primary_key_merges_duplicate_rows_from_active_memtable() {
    let dir = TempDir::new("nopk-dup-mem");
    let uri = dir.uri();
    let dataset = write_rows_dataset(&uri, &duplicate_rows());
    let writer_schema = Arc::new(ArrowSchema::from(&dataset.schema().clone()));
    let handle = dataset_handle_ptr(dataset);
    assert_eq!(
        lance_mem_wal_initialize(handle, no_pk_options()),
        0,
        "{:?}",
        take_last_error()
    );
    let writer = open_writer(handle);
    let active = search_batch(&writer_schema, &duplicate_generation_rows());
    assert_eq!(
        mem_wal_writer_put(writer, active),
        0,
        "{:?}",
        take_last_error()
    );
    let reader = open_dataset_handle(&uri);
    assert_duplicate_hybrid_rows(reader);
    close_dataset_ptr(reader);
    assert_eq!(mem_wal_writer_close(writer), 0, "{:?}", take_last_error());
    close_dataset_ptr(handle);
}
