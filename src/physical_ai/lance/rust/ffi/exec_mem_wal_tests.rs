use std::ffi::c_void;
use std::sync::Arc;

use arrow::array::{Array, ArrayRef};
use arrow_array::{Int64Array, RecordBatch, RecordBatchIterator, StringArray};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::{WriteMode, WriteParams};
use lance::deps::datafusion;
use lance::Dataset;

use crate::ffi::test_support::{
    close_dataset_ptr, dataset_handle_ptr, keys_batch, lance_mem_wal_initialize,
    mem_wal_writer_close, mem_wal_writer_delete, mem_wal_writer_flush, mem_wal_writer_put,
    open_dataset_handle, open_writer, take_last_error, take_stream, unsharded_mem_wal_options,
    TempDir,
};
use crate::ffi::types::DatasetHandle;
use crate::ir_encode::{push_len, push_string, push_u32};
use crate::runtime;

use super::{
    build_exec_df, decode_exec_filter, decode_exec_ir, lance_create_dataset_exec_stream_ir,
};

const BASE_ROWS: &[(i64, &str, i64)] = &[
    (1, "a", 10),
    (2, "b", 20),
    (3, "a", 30),
    (4, "b", 40),
    (5, "a", 50),
    (6, "b", 60),
    (7, "a", 70),
    (8, "b", 80),
];

const GENERATION_ROWS: &[(i64, &str, i64)] = &[(2, "z", 200), (5, "c", 500)];
const ACTIVE_ROWS: &[(i64, &str, i64)] = &[(4, "a", 400), (9, "z", 900)];

fn table_schema() -> Arc<ArrowSchema> {
    Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("category", DataType::Utf8, false),
        Field::new("amount", DataType::Int64, false),
    ]))
}

fn batch_rows(rows: &[(i64, &str, i64)]) -> RecordBatch {
    let ids: Vec<i64> = rows.iter().map(|(id, _, _)| *id).collect();
    let categories: Vec<&str> = rows.iter().map(|(_, category, _)| *category).collect();
    let amounts: Vec<i64> = rows.iter().map(|(_, _, amount)| *amount).collect();
    RecordBatch::try_new(
        table_schema(),
        vec![
            Arc::new(Int64Array::from(ids)),
            Arc::new(StringArray::from(categories)),
            Arc::new(Int64Array::from(amounts)),
        ],
    )
    .unwrap()
}

fn write_base(uri: &str, rows: &[(i64, &str, i64)]) -> Dataset {
    let schema = table_schema();
    let batch = batch_rows(rows);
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

struct ActiveTable {
    _dir: TempDir,
    dataset: *mut c_void,
    writer: *mut c_void,
    setup: *mut c_void,
}

impl ActiveTable {
    fn new(prefix: &str) -> Self {
        let dir = TempDir::new(prefix);
        let uri = dir.uri();
        let setup = dataset_handle_ptr(write_base(&uri, BASE_ROWS));
        assert_eq!(
            lance_mem_wal_initialize(setup, unsharded_mem_wal_options()),
            0,
            "{:?}",
            take_last_error()
        );
        let writer = open_writer(setup);
        assert_eq!(
            mem_wal_writer_put(writer, batch_rows(GENERATION_ROWS)),
            0,
            "{:?}",
            take_last_error()
        );
        assert_eq!(
            mem_wal_writer_delete(writer, keys_batch(&[3])),
            0,
            "{:?}",
            take_last_error()
        );
        assert_eq!(mem_wal_writer_flush(writer), 0, "{:?}", take_last_error());
        assert_eq!(
            mem_wal_writer_put(writer, batch_rows(ACTIVE_ROWS)),
            0,
            "{:?}",
            take_last_error()
        );
        let dataset = open_dataset_handle(&uri);
        Self {
            _dir: dir,
            dataset,
            writer,
            setup,
        }
    }
}

impl Drop for ActiveTable {
    fn drop(&mut self) {
        close_dataset_ptr(self.dataset);
        if !self.writer.is_null() {
            let _ = mem_wal_writer_close(self.writer);
        }
        close_dataset_ptr(self.setup);
    }
}

struct GroupSpec<'a> {
    output: &'a str,
    column: &'a str,
    type_tag: u8,
}

struct AggSpec<'a> {
    func: u8,
    output: &'a str,
    column: Option<&'a str>,
    type_tag: u8,
}

struct OrderSpec<'a> {
    column: &'a str,
    asc: bool,
    nulls_first: bool,
}

fn exec_ir(
    projection: &[&str],
    groups: &[GroupSpec<'_>],
    aggs: &[AggSpec<'_>],
    order_by: &[OrderSpec<'_>],
) -> Vec<u8> {
    let mut out = b"LEX1".to_vec();
    push_u32(&mut out, 4);
    push_u32(&mut out, 0);
    push_u32(&mut out, 0);
    push_len(&mut out, projection.len());
    for name in projection {
        push_string(&mut out, name);
    }
    push_len(&mut out, groups.len());
    for group in groups {
        push_string(&mut out, group.output);
        out.push(1);
        push_string(&mut out, group.column);
        out.push(group.type_tag);
    }
    push_len(&mut out, aggs.len());
    for agg in aggs {
        out.push(agg.func);
        push_string(&mut out, agg.output);
        push_len(&mut out, usize::from(agg.column.is_some()));
        if let Some(column) = agg.column {
            out.push(1);
            push_string(&mut out, column);
        }
        out.push(agg.type_tag);
    }
    push_len(&mut out, order_by.len());
    for order in order_by {
        push_string(&mut out, order.column);
        out.push(u8::from(order.asc));
        out.push(u8::from(order.nulls_first));
    }
    out
}

fn id_group_ir() -> Vec<u8> {
    exec_ir(
        &["id", "category", "amount"],
        &[
            GroupSpec {
                output: "id",
                column: "id",
                type_tag: 2,
            },
            GroupSpec {
                output: "category",
                column: "category",
                type_tag: 6,
            },
        ],
        &[AggSpec {
            func: 1,
            output: "amount",
            column: Some("amount"),
            type_tag: 2,
        }],
        &[OrderSpec {
            column: "id",
            asc: true,
            nulls_first: false,
        }],
    )
}

fn category_group_ir() -> Vec<u8> {
    exec_ir(
        &["category", "amount"],
        &[GroupSpec {
            output: "category",
            column: "category",
            type_tag: 6,
        }],
        &[
            AggSpec {
                func: 1,
                output: "total",
                column: Some("amount"),
                type_tag: 2,
            },
            AggSpec {
                func: 3,
                output: "rows",
                column: None,
                type_tag: 2,
            },
        ],
        &[OrderSpec {
            column: "category",
            asc: true,
            nulls_first: false,
        }],
    )
}

fn global_agg_ir() -> Vec<u8> {
    exec_ir(
        &["amount"],
        &[],
        &[
            AggSpec {
                func: 3,
                output: "rows",
                column: None,
                type_tag: 2,
            },
            AggSpec {
                func: 1,
                output: "total",
                column: Some("amount"),
                type_tag: 2,
            },
        ],
        &[],
    )
}

fn run_exec(dataset: *mut c_void, ir: &[u8], threads: i64) -> Vec<RecordBatch> {
    let handle =
        unsafe { lance_create_dataset_exec_stream_ir(dataset, ir.as_ptr(), ir.len(), threads) };
    let mut stream = take_stream(handle);
    let mut batches = Vec::new();
    loop {
        match stream.next_batch() {
            Ok(Some(batch)) => batches.push(batch),
            Ok(None) => break,
            Err(err) => panic!("exec stream failed: {err}"),
        }
    }
    batches
}

fn cell_text(column: &ArrayRef, row: usize) -> String {
    match column.data_type() {
        DataType::Int64 => {
            let Some(values) = column.as_any().downcast_ref::<Int64Array>() else {
                panic!("expected Int64 array");
            };
            values.value(row).to_string()
        }
        DataType::Utf8 => {
            let Some(values) = column.as_any().downcast_ref::<StringArray>() else {
                panic!("expected Utf8 array");
            };
            values.value(row).to_string()
        }
        other => panic!("unexpected column type: {other:?}"),
    }
}

fn row_values(batches: &[RecordBatch]) -> Vec<Vec<String>> {
    let mut rows = Vec::new();
    for batch in batches {
        for row in 0..batch.num_rows() {
            let mut cells = Vec::with_capacity(batch.num_columns());
            for column in batch.columns() {
                cells.push(cell_text(column, row));
            }
            rows.push(cells);
        }
    }
    rows
}

fn expected(rows: &[&[&str]]) -> Vec<Vec<String>> {
    rows.iter()
        .map(|row| row.iter().map(|cell| (*cell).to_string()).collect())
        .collect()
}

fn assert_threads_match(dataset: *mut c_void, ir: &[u8], expected_rows: &[&[&str]]) {
    let expected_rows = expected(expected_rows);
    let mut reference_schema: Option<Arc<ArrowSchema>> = None;
    for threads in [1_i64, 2, 4] {
        let batches = run_exec(dataset, ir, threads);
        let rows = row_values(&batches);
        assert_eq!(rows, expected_rows, "threads={threads}");
        let schema = batches
            .first()
            .map(RecordBatch::schema)
            .expect("exec output has batches");
        for batch in &batches {
            assert_eq!(
                batch.schema().as_ref(),
                schema.as_ref(),
                "threads={threads}"
            );
        }
        if let Some(reference) = &reference_schema {
            assert_eq!(schema.as_ref(), reference.as_ref(), "threads={threads}");
        } else {
            reference_schema = Some(schema);
        }
    }
}

#[test]
fn parallel_mem_wal_exec_matches_single_partition() {
    let table = ActiveTable::new("parallel");

    assert_threads_match(
        table.dataset,
        &id_group_ir(),
        &[
            &["1", "a", "10"],
            &["2", "z", "200"],
            &["4", "a", "400"],
            &["5", "c", "500"],
            &["6", "b", "60"],
            &["7", "a", "70"],
            &["8", "b", "80"],
            &["9", "z", "900"],
        ],
    );
    assert_threads_match(
        table.dataset,
        &category_group_ir(),
        &[
            &["a", "480", "3"],
            &["b", "140", "2"],
            &["c", "500", "1"],
            &["z", "1100", "2"],
        ],
    );
    assert_threads_match(table.dataset, &global_agg_ir(), &[&["8", "2220"]]);
}

#[test]
fn mem_wal_exec_plan_uses_target_partitions() {
    let table = ActiveTable::new("plan");
    let ir = id_group_ir();
    runtime::block_on(async {
        let decoded = decode_exec_ir(&ir).unwrap();
        let filter = decode_exec_filter(&decoded.filter_ir).unwrap();
        let handle = unsafe { &*(table.dataset as *const DatasetHandle) };
        let df = build_exec_df(handle, &decoded, filter, 4).await.unwrap();
        let plan = df.create_physical_plan().await.unwrap();
        let text = datafusion::physical_plan::displayable(plan.as_ref())
            .indent(true)
            .to_string();
        assert!(
            text.contains("StreamingTableExec: partition_sizes=4"),
            "unexpected plan: {text}"
        );
        let schema_df = build_exec_df(handle, &decoded, None, 0).await.unwrap();
        let schema_plan = schema_df.create_physical_plan().await.unwrap();
        let schema_text = datafusion::physical_plan::displayable(schema_plan.as_ref())
            .indent(true)
            .to_string();
        assert!(
            schema_text.contains("StreamingTableExec: partition_sizes=1"),
            "unexpected schema plan: {schema_text}"
        );
    })
    .unwrap();
}

#[test]
fn mem_wal_exec_without_fresh_sources_falls_back_to_base_without_duplicates() {
    let dir = TempDir::new("fallback");
    let uri = dir.uri();
    let setup = dataset_handle_ptr(write_base(&uri, BASE_ROWS));
    assert_eq!(
        lance_mem_wal_initialize(setup, unsharded_mem_wal_options()),
        0,
        "{:?}",
        take_last_error()
    );
    let dataset = open_dataset_handle(&uri);

    assert_threads_match(
        dataset,
        &id_group_ir(),
        &[
            &["1", "a", "10"],
            &["2", "b", "20"],
            &["3", "a", "30"],
            &["4", "b", "40"],
            &["5", "a", "50"],
            &["6", "b", "60"],
            &["7", "a", "70"],
            &["8", "b", "80"],
        ],
    );

    close_dataset_ptr(dataset);
    close_dataset_ptr(setup);
}
