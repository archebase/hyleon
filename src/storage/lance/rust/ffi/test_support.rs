use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr};
use std::path::{Path, PathBuf};
use std::sync::Arc;

use arrow_array::{Int64Array, LargeBinaryArray, RecordBatch, RecordBatchIterator, StringArray};
use arrow_schema::{DataType, Field, Schema};
use lance::dataset::{WriteMode, WriteParams};
use lance::io::{ObjectStore as LanceObjectStore, ObjectStoreParams, ObjectStoreRegistry};
use lance::Dataset;

use crate::error::{lance_free_string, lance_last_error_code, lance_last_error_message, ErrorCode};
use crate::ir_encode::{push_len_prefixed, push_u32};
use crate::runtime;

use super::types::DatasetHandle;

pub const JSON_EXTENSION_KEY: &str = "ARROW:extension:name";
pub const JSON_EXTENSION_NAME: &str = "lance.json";
pub const SCHEMA_METADATA_KEY: &str = "hyleon.test.schema_key";
pub const SCHEMA_METADATA_VALUE: &str = "schema_value";
pub const FIELD_METADATA_KEY: &str = "hyleon.test.field_key";
pub const FIELD_METADATA_VALUE: &str = "field_value";

pub fn header_integer_constant(name: &str) -> Option<i64> {
    include_str!("../../../include/duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp")
        .lines()
        .find_map(|line| {
            let mut fields = line.split(['=', ';', ',']).map(str::trim);
            let declarator = fields.next()?;
            if declarator.rsplit(char::is_whitespace).next()? != name {
                return None;
            }
            fields.next()?.parse().ok()
        })
}

pub fn assert_header_integer_constant(name: &str, value: i64) {
    assert_eq!(
        header_integer_constant(name),
        Some(value),
        "include/lance_ffi.hpp does not declare `{name} = {value}`"
    );
}

pub type ExpectedField<'a> = (&'a str, DataType, bool);

pub fn assert_schema_fields(actual: &Schema, expected: &[ExpectedField<'_>]) {
    assert_eq!(
        actual.fields().len(),
        expected.len(),
        "expected {} column(s), got {}: {:?}",
        expected.len(),
        actual.fields().len(),
        actual
            .fields()
            .iter()
            .map(|field| field.name().as_str())
            .collect::<Vec<_>>()
    );
    for (index, (field, (name, data_type, nullable))) in
        actual.fields().iter().zip(expected).enumerate()
    {
        assert_eq!(field.name(), name, "column {index} has the wrong name");
        assert_eq!(
            field.data_type(),
            data_type,
            "column `{name}` has the wrong type"
        );
        assert_eq!(
            field.is_nullable(),
            *nullable,
            "column `{name}` has the wrong nullability"
        );
    }
}

pub fn temp_dir(prefix: &str) -> PathBuf {
    std::env::temp_dir().join(format!("{prefix}-{}", rand::random::<u64>()))
}

pub struct TempDir(PathBuf);

impl TempDir {
    pub fn new(prefix: &str) -> Self {
        Self(temp_dir(prefix))
    }

    pub fn from_path(path: PathBuf) -> Self {
        Self(path)
    }

    pub fn uri(&self) -> String {
        self.0.to_string_lossy().into_owned()
    }

    pub fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn write_test_dataset(
    prefix: &str,
    schema: Arc<Schema>,
    batch: RecordBatch,
    params: WriteParams,
) -> (PathBuf, Dataset) {
    let dir = temp_dir(prefix);
    let uri = dir.to_string_lossy().to_string();
    let reader = RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema);
    let dataset = runtime::block_on(Dataset::write(reader, &uri, Some(params)))
        .unwrap()
        .unwrap();
    (dir, dataset)
}

fn dataset_handle(dataset: Dataset) -> *mut c_void {
    Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>()
}

pub fn write_id_tag_dataset(
    prefix: &str,
    ids: &[i64],
    tags: &[&str],
    stable_row_ids: bool,
) -> (PathBuf, *mut c_void) {
    write_id_tag_dataset_with(prefix, ids, tags, stable_row_ids, |_| {})
}

pub fn write_id_tag_dataset_with(
    prefix: &str,
    ids: &[i64],
    tags: &[&str],
    stable_row_ids: bool,
    mutate: impl FnOnce(&mut Dataset),
) -> (PathBuf, *mut c_void) {
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]));
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(ids.to_vec())),
            Arc::new(StringArray::from(tags.to_vec())),
        ],
    )
    .unwrap();
    let params = WriteParams {
        mode: WriteMode::Create,
        enable_stable_row_ids: stable_row_ids,
        ..WriteParams::default()
    };
    let (dir, mut dataset) = write_test_dataset(prefix, schema, batch, params);
    mutate(&mut dataset);
    (dir, dataset_handle(dataset))
}

pub fn write_numbered_rows_dataset(
    prefix: &str,
    rows: i64,
    stable_row_ids: bool,
) -> (PathBuf, *mut c_void) {
    let ids = (0..rows).collect::<Vec<i64>>();
    let tags = (0..rows)
        .map(|value| format!("tag-{value}"))
        .collect::<Vec<String>>();
    let tags = tags.iter().map(String::as_str).collect::<Vec<&str>>();
    write_id_tag_dataset(prefix, &ids, &tags, stable_row_ids)
}

pub fn write_numbered_rows_dataset_with_files(
    prefix: &str,
    rows: i64,
    max_rows_per_file: usize,
    stable_row_ids: bool,
) -> (PathBuf, *mut c_void) {
    let schema = Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]));
    let batch = RecordBatch::try_new(
        Arc::clone(&schema),
        vec![
            Arc::new(Int64Array::from_iter_values(0..rows)),
            Arc::new(StringArray::from_iter_values(
                (0..rows).map(|value| format!("tag-{value}")),
            )),
        ],
    )
    .unwrap();
    let params = WriteParams {
        mode: WriteMode::Create,
        enable_stable_row_ids: stable_row_ids,
        max_rows_per_file,
        ..WriteParams::default()
    };
    let (dir, dataset) = write_test_dataset(prefix, schema, batch, params);
    (dir, dataset_handle(dataset))
}

pub fn write_deleted_row_dataset(
    prefix: &str,
    ids: &[i64],
    tags: &[&str],
    stable_row_ids: bool,
    predicate: &str,
) -> (PathBuf, *mut c_void) {
    write_id_tag_dataset_with(prefix, ids, tags, stable_row_ids, |dataset| {
        let _ = runtime::block_on(dataset.delete(predicate)).unwrap();
    })
}

pub fn write_json_metadata_dataset(prefix: &str) -> (PathBuf, *mut c_void) {
    let mut schema_metadata = HashMap::new();
    schema_metadata.insert(
        SCHEMA_METADATA_KEY.to_string(),
        SCHEMA_METADATA_VALUE.to_string(),
    );

    let mut id_metadata = HashMap::new();
    id_metadata.insert(
        FIELD_METADATA_KEY.to_string(),
        FIELD_METADATA_VALUE.to_string(),
    );

    let mut doc_metadata = HashMap::new();
    doc_metadata.insert(
        JSON_EXTENSION_KEY.to_string(),
        JSON_EXTENSION_NAME.to_string(),
    );

    let schema = Arc::new(Schema::new_with_metadata(
        vec![
            Field::new("id", DataType::Int64, false).with_metadata(id_metadata),
            Field::new("tag", DataType::Utf8, false),
            Field::new("doc", DataType::LargeBinary, true).with_metadata(doc_metadata),
        ],
        schema_metadata,
    ));

    let ids = Int64Array::from(vec![1, 2]);
    let tags = StringArray::from(vec!["a", "b"]);
    let docs = LargeBinaryArray::from_iter_values([&b"{}"[..], &b"{\"a\":1}"[..]]);
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![Arc::new(ids), Arc::new(tags), Arc::new(docs)],
    )
    .unwrap();
    let params = WriteParams {
        mode: WriteMode::Create,
        ..WriteParams::default()
    };
    let (dir, dataset) = write_test_dataset(prefix, schema, batch, params);
    (dir, dataset_handle(dataset))
}

pub fn write_stable_row_id_dataset(prefix: &str, rows: i64) -> (PathBuf, Dataset) {
    let schema = Arc::new(Schema::new(vec![Field::new("id", DataType::Int64, false)]));
    let ids = Int64Array::from_iter_values(0..rows);
    let batch = RecordBatch::try_new(schema.clone(), vec![Arc::new(ids)]).unwrap();
    let params = WriteParams {
        mode: WriteMode::Create,
        enable_stable_row_ids: true,
        max_rows_per_file: 3,
        ..WriteParams::default()
    };
    write_test_dataset(prefix, schema, batch, params)
}

fn not_found_fixture_schema() -> Arc<Schema> {
    let mut schema_metadata = HashMap::new();
    schema_metadata.insert(
        SCHEMA_METADATA_KEY.to_string(),
        SCHEMA_METADATA_VALUE.to_string(),
    );
    let mut id_metadata = HashMap::new();
    id_metadata.insert(
        FIELD_METADATA_KEY.to_string(),
        FIELD_METADATA_VALUE.to_string(),
    );
    Arc::new(Schema::new_with_metadata(
        vec![
            Field::new("id", DataType::Int64, false).with_metadata(id_metadata),
            Field::new("tag", DataType::Utf8, false),
        ],
        schema_metadata,
    ))
}

fn not_found_fixture_reader() -> impl arrow_array::RecordBatchReader {
    let schema = not_found_fixture_schema();
    let batch = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(vec![1, 2])),
            Arc::new(StringArray::from(vec!["a", "b"])),
        ],
    )
    .unwrap();
    RecordBatchIterator::new(vec![Ok(batch)].into_iter(), schema)
}

pub fn open_dataset_over_a_deleted_store(prefix: &str) -> (PathBuf, *mut c_void) {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/not-found-fixture");
    std::fs::create_dir_all(&root).unwrap();
    let dir = root.join(format!("{prefix}-{}", rand::random::<u64>()));
    let uri = dir.to_string_lossy().to_string();
    let resolved = runtime::block_on(LanceObjectStore::from_uri_and_params(
        Arc::new(ObjectStoreRegistry::default()),
        &uri,
        &ObjectStoreParams::default(),
    ));
    let object_store = match resolved.map_err(|err| err.to_string()) {
        Ok(Ok((object_store, _path))) => object_store,
        Ok(Err(err)) => panic!("the fixture resolves a local store: {err}"),
        Err(err) => panic!("the fixture resolves a local store: {err}"),
    };

    let mut dataset = runtime::block_on(Dataset::write(
        not_found_fixture_reader(),
        &uri,
        Some(WriteParams {
            mode: WriteMode::Create,
            ..WriteParams::default()
        }),
    ))
    .unwrap()
    .unwrap();
    runtime::block_on(dataset.checkout_latest())
        .unwrap()
        .unwrap();

    std::fs::remove_dir_all(&dir).unwrap();
    let orphan_version = dataset.version().version + 1;
    std::fs::create_dir_all(dir.join("_manifests")).unwrap();
    std::fs::write(
        dir.join("_manifests")
            .join(format!("{}.manifest", u64::MAX - orphan_version)),
        b"orphaned manifest",
    )
    .unwrap();
    drop(object_store);

    let handle = DatasetHandle::new(Arc::new(dataset));
    (dir, Box::into_raw(Box::new(handle)).cast::<c_void>())
}

pub fn close_dataset(dataset: *mut c_void, dir: impl AsRef<Path>) {
    assert!(!dataset.is_null(), "dataset handle is null");
    drop(unsafe { Box::from_raw(dataset.cast::<DatasetHandle>()) });
    let _ = std::fs::remove_dir_all(dir);
}

fn last_error_text() -> (i32, String) {
    let code = lance_last_error_code();
    let message = lance_last_error_message();
    let text = if message.is_null() {
        String::new()
    } else {
        let value = unsafe { CStr::from_ptr(message) }
            .to_string_lossy()
            .into_owned();
        unsafe { lance_free_string(message) };
        value
    };
    (code, text)
}

pub fn last_error_message() -> String {
    let message = lance_last_error_message();
    assert!(!message.is_null(), "no last error message");
    let text = unsafe { CStr::from_ptr(message) }
        .to_string_lossy()
        .into_owned();
    unsafe { lance_free_string(message) };
    text
}

pub fn last_error() -> String {
    let (code, text) = last_error_text();
    format!("code {code}: {text}")
}

pub fn take_last_error() -> (i32, String) {
    last_error_text()
}

pub fn take_string(text: *const c_char) -> String {
    assert!(!text.is_null(), "no string to take");
    let value = unsafe { CStr::from_ptr(text) }
        .to_string_lossy()
        .into_owned();
    unsafe { lance_free_string(text) };
    value
}

pub fn assert_last_error(code: ErrorCode) {
    assert_eq!(lance_last_error_code(), code as i32);
}

pub fn assert_last_error_is(code: ErrorCode, fragment: &str) {
    assert_eq!(lance_last_error_code(), code as i32);
    let text = last_error_message();
    assert!(text.contains(fragment), "unexpected message: {text}");
}

#[allow(clippy::needless_pass_by_value)]
pub fn lance_mem_wal_initialize(dataset: *mut c_void, options: serde_json::Value) -> i32 {
    use std::ffi::CString;

    use crate::ffi::mem_wal::lance_dataset_mem_wal_initialize;

    let text = CString::new(options.to_string()).unwrap();
    unsafe { lance_dataset_mem_wal_initialize(dataset, text.as_ptr()) }
}

pub fn unsharded_mem_wal_options() -> serde_json::Value {
    serde_json::json!({
        "sharding": {"kind": "unsharded"},
        "primary_key_columns": ["id"],
        "writer_config_defaults": {
            "durable_write": false,
            "max_wal_flush_interval_ms": 10
        }
    })
}

pub fn no_pk_options() -> serde_json::Value {
    serde_json::json!({
        "sharding": {"kind": "unsharded"},
        "writer_config_defaults": {
            "durable_write": false,
            "max_wal_flush_interval_ms": 10
        }
    })
}

pub fn open_writer(dataset: *mut c_void) -> *mut c_void {
    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_open;

    let writer = unsafe { lance_mem_wal_writer_open(dataset, std::ptr::null()) };
    assert!(!writer.is_null(), "{:?}", take_last_error());
    writer
}

#[allow(clippy::needless_pass_by_value)]
pub fn open_writer_with_options(dataset: *mut c_void, options: serde_json::Value) -> *mut c_void {
    use std::ffi::CString;

    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_open;

    let text = CString::new(options.to_string()).unwrap();
    let writer = unsafe { lance_mem_wal_writer_open(dataset, text.as_ptr()) };
    assert!(!writer.is_null(), "{:?}", take_last_error());
    writer
}

pub fn export_arrow_batch(batch: RecordBatch) -> arrow::ffi::FFI_ArrowArray {
    let array: std::sync::Arc<dyn arrow::array::Array> =
        Arc::new(arrow::array::StructArray::from(batch));
    arrow::ffi::FFI_ArrowArray::new(&array.to_data())
}

pub fn mem_wal_writer_put(writer: *mut c_void, batch: RecordBatch) -> i32 {
    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_put;

    let mut array = export_arrow_batch(batch);
    unsafe { lance_mem_wal_writer_put(writer, (&raw mut array).cast::<c_void>()) }
}

pub fn mem_wal_writer_delete(writer: *mut c_void, keys: RecordBatch) -> i32 {
    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_delete;

    let mut array = export_arrow_batch(keys);
    unsafe { lance_mem_wal_writer_delete(writer, (&raw mut array).cast::<c_void>()) }
}

pub fn mem_wal_writer_flush(writer: *mut c_void) -> i32 {
    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_flush;

    unsafe { lance_mem_wal_writer_flush(writer) }
}

pub fn mem_wal_writer_close(writer: *mut c_void) -> i32 {
    use crate::ffi::mem_wal::mem_wal_writer::lance_mem_wal_writer_close;

    unsafe { lance_mem_wal_writer_close(writer) }
}

#[allow(clippy::needless_pass_by_value)]
pub fn dataset_handle_ptr(dataset: Dataset) -> *mut c_void {
    Box::into_raw(Box::new(DatasetHandle::new(Arc::new(dataset)))).cast::<c_void>()
}

pub fn close_dataset_ptr(dataset: *mut c_void) {
    if !dataset.is_null() {
        drop(unsafe { Box::from_raw(dataset.cast::<DatasetHandle>()) });
    }
}

pub fn open_dataset_handle(uri: &str) -> *mut c_void {
    let dataset = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
    dataset_handle_ptr(dataset)
}

pub fn table_schema() -> Arc<Schema> {
    Arc::new(Schema::new(vec![
        Field::new("id", DataType::Int64, false),
        Field::new("tag", DataType::Utf8, false),
    ]))
}

pub fn row_batch(ids: &[i64], tag_prefix: &str) -> RecordBatch {
    let schema = table_schema();
    let tags: Vec<String> = ids.iter().map(|id| format!("{tag_prefix}-{id}")).collect();
    RecordBatch::try_new(
        schema,
        vec![
            Arc::new(Int64Array::from(ids.to_vec())),
            Arc::new(StringArray::from(tags)),
        ],
    )
    .unwrap()
}

pub fn keys_batch(ids: &[i64]) -> RecordBatch {
    let schema = Arc::new(Schema::new(vec![Field::new("id", DataType::Int64, false)]));
    RecordBatch::try_new(schema, vec![Arc::new(Int64Array::from(ids.to_vec()))]).unwrap()
}

pub fn ids_of(batch: &RecordBatch) -> Vec<i64> {
    let mut ids = batch
        .column_by_name("id")
        .expect("id column")
        .as_any()
        .downcast_ref::<Int64Array>()
        .unwrap()
        .values()
        .to_vec();
    ids.sort_unstable();
    ids
}

pub fn take_stream(handle: *mut c_void) -> crate::ffi::types::StreamHandle {
    use crate::ffi::util::take_handle;

    assert!(!handle.is_null(), "{}", last_error_message());
    match unsafe { take_handle::<crate::ffi::types::StreamHandle>(handle, "stream handle") } {
        Ok(handle) => *handle,
        Err(err) => panic!("stream handle: {}", err.message),
    }
}

pub fn drain(mut stream: crate::ffi::types::StreamHandle) -> Vec<RecordBatch> {
    let mut batches = Vec::new();
    while let Some(batch) = stream.next_batch().unwrap() {
        batches.push(batch);
    }
    batches
}

fn column_ref_payload(column: &str) -> Vec<u8> {
    let mut payload = vec![1u8];
    push_u32(&mut payload, 1);
    push_len_prefixed(&mut payload, column.as_bytes());
    payload
}

fn string_literal_payload(value: &str) -> Vec<u8> {
    let mut payload = vec![2u8, 6u8];
    push_len_prefixed(&mut payload, value.as_bytes());
    payload
}

fn filter_ir_with_payloads(column: &str, literal: &[u8]) -> Vec<u8> {
    let column_ref = column_ref_payload(column);
    let mut ir = b"LFT1".to_vec();
    ir.push(5);
    ir.push(0);
    push_len_prefixed(&mut ir, &column_ref);
    push_len_prefixed(&mut ir, literal);
    ir
}

pub fn equality_filter_ir(column: &str, value: &str) -> Vec<u8> {
    filter_ir_with_payloads(column, &string_literal_payload(value))
}

pub fn integer_equality_filter_ir(column: &str, value: i64) -> Vec<u8> {
    let mut literal = vec![2u8, 2u8];
    literal.extend_from_slice(&value.to_le_bytes());
    filter_ir_with_payloads(column, &literal)
}

pub fn is_null_filter_ir(column: &str) -> Vec<u8> {
    let column_ref = column_ref_payload(column);
    let mut ir = b"LFT1".to_vec();
    ir.push(10);
    push_len_prefixed(&mut ir, &column_ref);
    ir
}
