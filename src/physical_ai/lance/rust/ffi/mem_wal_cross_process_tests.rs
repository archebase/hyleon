use std::ffi::c_void;
use std::io::{BufRead, BufReader, Write};
use std::process::{Command, Stdio};
use std::ptr;
use std::sync::Arc;

use arrow_array::{Int64Array, RecordBatch, RecordBatchIterator, StringArray};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::{Dataset, WriteMode, WriteParams};

use crate::ffi::scan::{lance_create_dataset_stream_ir, DatasetScanOptions, ScanReadahead};
use crate::ffi::test_support::{
    close_dataset_ptr, drain, lance_mem_wal_initialize, last_error_message, mem_wal_writer_put,
    open_dataset_handle, open_writer, take_last_error, TempDir,
};
use crate::ffi::types::StreamHandle;
use crate::ffi::util::take_handle;
use crate::runtime;

const CHILD_ENV: &str = "HYLEON_MEM_WAL_CROSS_PROCESS_CHILD";
const TEST_READAHEAD: ScanReadahead = ScanReadahead {
    fragment: 2,
    batch: 8,
};

fn schema() -> Arc<ArrowSchema> {
    Arc::new(ArrowSchema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]))
}

fn batch(id: i64, tag: &str) -> RecordBatch {
    RecordBatch::try_new(
        schema(),
        vec![
            Arc::new(Int64Array::from(vec![id])),
            Arc::new(StringArray::from(vec![tag])),
        ],
    )
    .unwrap()
}

fn write_base(uri: &str) -> Dataset {
    let schema = schema();
    let reader = RecordBatchIterator::new(vec![Ok(batch(100, "base"))], schema);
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

fn rows(batches: &[RecordBatch]) -> Vec<(i64, String)> {
    let mut rows = Vec::new();
    for batch in batches {
        let ids = batch
            .column_by_name("id")
            .unwrap()
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        let tags = batch
            .column_by_name("tag")
            .unwrap()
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

#[test]
fn cross_process_wal_only_writer_is_visible_without_generation_flush() {
    if let Ok(uri) = std::env::var(CHILD_ENV) {
        child_writer(&uri);
        return;
    }
    let dir = TempDir::new("wal_only");
    let uri = dir.uri();
    let _base = write_base(&uri);
    let setup = open_dataset_handle(&uri);
    assert_eq!(
        lance_mem_wal_initialize(
            setup,
            serde_json::json!({
                "sharding": {"kind": "bucket", "column": "id", "num_buckets": 16},
                "primary_key_columns": ["id"],
                "writer_config_defaults": {"durable_write": true}
            })
        ),
        0,
        "{:?}",
        take_last_error()
    );
    close_dataset_ptr(setup);
    let exe = std::env::current_exe().unwrap();
    let mut child = Command::new(exe)
        .arg("cross_process_wal_only_writer_is_visible_without_generation_flush")
        .arg("--nocapture")
        .env(CHILD_ENV, &uri)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    let stdout = child.stdout.take().unwrap();
    let mut child_stdout = BufReader::new(stdout);
    let mut ready = false;
    let mut line = String::new();
    loop {
        line.clear();
        if child_stdout.read_line(&mut line).unwrap() == 0 {
            break;
        }
        if line.trim() == "CHILD_READY" {
            ready = true;
            break;
        }
    }
    if !ready {
        let _ = child.kill();
        let _ = child.wait();
        panic!("child writer did not become ready");
    }
    let reader = open_dataset_handle(&uri);
    assert!(!reader.is_null(), "{}", last_error_message());
    let stream = open_stream(reader);
    assert!(!stream.is_null(), "{}", last_error_message());
    let stream = match unsafe { take_handle::<StreamHandle>(stream, "stream handle") } {
        Ok(handle) => *handle,
        Err(err) => panic!("stream handle: {}", err.message),
    };
    let found = rows(&drain(stream));
    eprintln!("CROSS_PROCESS_ROWS={found:?}");
    assert!(found.contains(&(1, "wal-only".to_string())), "{found:?}");
    assert!(found.contains(&(100, "base".to_string())), "{found:?}");
    child.stdin.as_mut().unwrap().write_all(b"go\n").unwrap();
    let mut ready = false;
    loop {
        line.clear();
        if child_stdout.read_line(&mut line).unwrap() == 0 {
            break;
        }
        if line.trim() == "CHILD_READY_2" {
            ready = true;
            break;
        }
    }
    if !ready {
        let _ = child.kill();
        let _ = child.wait();
        panic!("child writer did not write the second WAL entry");
    }
    let stream = open_stream(reader);
    assert!(!stream.is_null(), "{}", last_error_message());
    let stream = match unsafe { take_handle::<StreamHandle>(stream, "stream handle") } {
        Ok(handle) => *handle,
        Err(err) => panic!("stream handle: {}", err.message),
    };
    let found = rows(&drain(stream));
    let _ = child.kill();
    let _ = child.wait();
    close_dataset_ptr(reader);
    eprintln!("CROSS_PROCESS_ROWS_AFTER_INCREMENTAL={found:?}");
    assert!(found.contains(&(1, "wal-only".to_string())), "{found:?}");
    assert!(found.contains(&(2, "wal-only-2".to_string())), "{found:?}");
    assert!(found.contains(&(100, "base".to_string())), "{found:?}");
    drop(dir);
}

fn child_writer(uri: &str) {
    let dataset = open_dataset_handle(uri);
    let writer = open_writer(dataset);
    assert!(!writer.is_null(), "{:?}", take_last_error());
    let rc = mem_wal_writer_put(writer, batch(1, "wal-only"));
    assert_eq!(rc, 0, "{:?}", take_last_error());
    println!("CHILD_READY");
    std::io::stdout().flush().unwrap();
    let mut line = String::new();
    let _ = std::io::stdin().read_line(&mut line);
    let rc = mem_wal_writer_put(writer, batch(2, "wal-only-2"));
    assert_eq!(rc, 0, "{:?}", take_last_error());
    println!("CHILD_READY_2");
    std::io::stdout().flush().unwrap();
    let mut line = String::new();
    let _ = std::io::stdin().read_line(&mut line);
    close_dataset_ptr(dataset);
}
