use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::ptr;
use std::sync::Arc;

use arrow_array::{Array, RecordBatch};
use arrow_schema::{Field, Schema as ArrowSchema, SchemaRef};
use lance::dataset::mem_wal::DatasetMemWalExt;
use lance::deps::datafusion::common::ScalarValue;
use lance::deps::datafusion::logical_expr::Expr;
use lance::Dataset;
use lance_index::mem_wal::MemWalIndexDetails;

use crate::error::ErrorCode;

use super::mem_wal_read::scan_mem_wal_data_with_visibility;
use super::mem_wal_sharding::{resolve_sharding_columns, resolve_sharding_spec};
use super::mem_wal_txn::{register_pending, MemWalPendingTxn, MemWalWriteOp};
use super::types::DatasetHandle;
use super::types::MemWalVisibility;
use super::util::{block_on_result, FfiError, FfiResult};

pub(super) enum MemWalTableMode {
    Disabled,
    AppendOnly,
    PrimaryKey,
}

pub(super) struct PendingDelete {
    pub(super) transaction: *mut c_void,
    pub(super) deleted_rows: i64,
}

pub(super) struct PendingUpdate {
    pub(super) transaction: *mut c_void,
    pub(super) updated_rows: u64,
}

pub(super) fn table_mode(
    dataset: &Dataset,
    code: ErrorCode,
    what: &str,
) -> FfiResult<MemWalTableMode> {
    let details = load_details(dataset, code, what)?;
    match details {
        None => Ok(MemWalTableMode::Disabled),
        Some(_) if dataset.schema().unenforced_primary_key().is_empty() => {
            Ok(MemWalTableMode::AppendOnly)
        }
        Some(_) => Ok(MemWalTableMode::PrimaryKey),
    }
}

fn load_details(
    dataset: &Dataset,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Option<MemWalIndexDetails>> {
    block_on_result(dataset.mem_wal_index_details(), code, what)
}

pub(super) fn compact_to_base(
    dataset: Arc<Dataset>,
    code: ErrorCode,
    what: &str,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<()> {
    let canonical_uri = dataset.uri().to_string();
    super::mem_wal::mem_wal_writer::invalidate_writer_cache(&canonical_uri);
    let mut handle = Box::new(DatasetHandle::new(dataset).with_mem_wal_visibility(visibility));
    let options = CString::new(
        r#"{"mem_wal_compaction":true,"index_maintenance":false,"retain_mem_wal_sstables":true,"require_full_mem_wal_visibility":true}"#,
    )
    .map_err(|err| FfiError::new(code, format!("{what}: optimize options: {err}")))?;
    let mut metrics: *mut c_char = ptr::null_mut();
    let rc = unsafe {
        super::optimize::lance_dataset_optimize_with_options(
            (&raw mut *handle).cast::<c_void>(),
            options.as_ptr(),
            &raw mut metrics,
        )
    };
    if !metrics.is_null() {
        unsafe { crate::error::lance_free_string(metrics) };
    }
    if rc != 0 {
        let message = last_ffi_error_message().unwrap_or_else(|| String::from("optimize failed"));
        return Err(FfiError::new(
            code,
            format!("{what}: mem_wal compaction failed: {message}"),
        ));
    }
    Ok(())
}

fn last_ffi_error_message() -> Option<String> {
    let message = crate::error::lance_last_error_message();
    if message.is_null() {
        return None;
    }
    let text = unsafe { CStr::from_ptr(message) }
        .to_string_lossy()
        .into_owned();
    unsafe { crate::error::lance_free_string(message) };
    Some(text)
}

pub(super) fn scan_matching_rows(
    dataset: Arc<Dataset>,
    predicate: Option<Expr>,
    code: ErrorCode,
    what: &str,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<RecordBatch> {
    scan_mem_wal_data_with_visibility(dataset, None, predicate, None, None, visibility)
        .map_err(|err| FfiError::new(code, format!("{what}: {}", err.message)))
}

fn table_arrow_schema(dataset: &Dataset) -> ArrowSchema {
    ArrowSchema::from(dataset.schema())
}

fn delete_key_columns(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<String>> {
    let spec = resolve_sharding_spec(details, code, what)?;
    let mut columns: Vec<String> = dataset
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect();
    for column in resolve_sharding_columns(&spec, dataset.schema(), code, what)? {
        if !columns.contains(&column) {
            columns.push(column);
        }
    }
    Ok(columns)
}

fn build_delete_keys(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
    batch: &RecordBatch,
    code: ErrorCode,
    what: &str,
) -> FfiResult<RecordBatch> {
    let columns = delete_key_columns(dataset, details, code, what)?;
    let table_schema = table_arrow_schema(dataset);
    if columns.is_empty() {
        return RecordBatch::try_new(Arc::new(table_schema), batch.columns().to_vec())
            .map_err(|err| FfiError::new(code, format!("{what}: delete keys batch: {err}")));
    }
    let mut fields: Vec<Field> = Vec::with_capacity(columns.len());
    let mut arrays = Vec::with_capacity(columns.len());
    for name in &columns {
        let field = table_schema
            .fields()
            .iter()
            .find(|field| field.name() == name)
            .ok_or_else(|| {
                FfiError::new(
                    code,
                    format!("{what}: delete key column '{name}' not found in the dataset schema"),
                )
            })?;
        let column = batch.column_by_name(name).ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: scanned batch is missing delete key column '{name}'"),
            )
        })?;
        fields.push(field.as_ref().clone());
        arrays.push(column.clone());
    }
    RecordBatch::try_new(Arc::new(ArrowSchema::new(fields)), arrays)
        .map_err(|err| FfiError::new(code, format!("{what}: delete keys batch: {err}")))
}

fn register_delete(
    path: &str,
    storage_options: HashMap<String, String>,
    schema: SchemaRef,
    keys: RecordBatch,
) -> *mut c_void {
    register_pending(Box::new(MemWalPendingTxn {
        path: path.to_string(),
        storage_options,
        schema,
        ops: vec![MemWalWriteOp::Delete(keys)],
    }))
}

pub(super) fn delete_transaction(
    dataset: &Arc<Dataset>,
    path: &str,
    storage_options: HashMap<String, String>,
    predicate: Option<Expr>,
    code: ErrorCode,
    what: &str,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<Option<PendingDelete>> {
    let details = load_details(dataset.as_ref(), code, what)?.ok_or_else(|| {
        FfiError::new(
            code,
            format!("{what}: MemWAL is not enabled on this dataset"),
        )
    })?;
    let batch = scan_matching_rows(Arc::clone(dataset), predicate, code, what, visibility)?;
    if batch.num_rows() == 0 {
        return Ok(None);
    }
    let deleted_rows = i64::try_from(batch.num_rows())
        .map_err(|err| FfiError::new(code, format!("{what}: deleted row count: {err}")))?;
    let keys = build_delete_keys(dataset.as_ref(), &details, &batch, code, what)?;
    let schema = Arc::new(table_arrow_schema(dataset.as_ref()));
    let transaction = register_delete(path, storage_options, schema, keys);
    Ok(Some(PendingDelete {
        transaction,
        deleted_rows,
    }))
}

fn primary_key_changed(
    original: &RecordBatch,
    updated: &RecordBatch,
    pk_columns: &[String],
    code: ErrorCode,
    what: &str,
) -> FfiResult<bool> {
    for column in pk_columns {
        let old = original.column_by_name(column).ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: scanned batch is missing primary key column '{column}'"),
            )
        })?;
        let new = updated.column_by_name(column).ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: updated batch is missing primary key column '{column}'"),
            )
        })?;
        if old.len() != new.len() {
            return Ok(true);
        }
        for row in 0..old.len() {
            let old_value = ScalarValue::try_from_array(old.as_ref(), row)
                .map_err(|err| FfiError::new(code, format!("{what}: read primary key: {err}")))?;
            let new_value = ScalarValue::try_from_array(new.as_ref(), row)
                .map_err(|err| FfiError::new(code, format!("{what}: read primary key: {err}")))?;
            if old_value != new_value {
                return Ok(true);
            }
        }
    }
    Ok(false)
}

pub(super) fn update_transaction(
    dataset: &Arc<Dataset>,
    path: &str,
    storage_options: HashMap<String, String>,
    original: &RecordBatch,
    updated: &RecordBatch,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Option<PendingUpdate>> {
    if original.num_rows() == 0 {
        return Ok(None);
    }
    let details = load_details(dataset.as_ref(), code, what)?.ok_or_else(|| {
        FfiError::new(
            code,
            format!("{what}: MemWAL is not enabled on this dataset"),
        )
    })?;
    let updated_rows = u64::try_from(original.num_rows())
        .map_err(|err| FfiError::new(code, format!("{what}: updated row count: {err}")))?;
    let schema = Arc::new(table_arrow_schema(dataset.as_ref()));
    let updated = RecordBatch::try_new(Arc::clone(&schema), updated.columns().to_vec())
        .map_err(|err| FfiError::new(code, format!("{what}: updated batch schema: {err}")))?;
    let pk_columns: Vec<String> = dataset
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect();
    let pk_changed = primary_key_changed(original, &updated, &pk_columns, code, what)?;
    let mut ops = Vec::with_capacity(2);
    if pk_changed {
        let old_keys = build_delete_keys(dataset.as_ref(), &details, original, code, what)?;
        ops.push(MemWalWriteOp::Delete(old_keys));
    }
    ops.push(MemWalWriteOp::Put(updated));
    let transaction = register_pending(Box::new(MemWalPendingTxn {
        path: path.to_string(),
        storage_options,
        schema,
        ops,
    }));
    Ok(Some(PendingUpdate {
        transaction,
        updated_rows,
    }))
}

#[cfg(test)]
#[path = "mem_wal_dml_tests.rs"]
mod tests;
