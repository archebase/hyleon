use std::collections::HashSet;
use std::ffi::{c_char, c_void};
use std::ptr;
use std::sync::Arc;

use crate::error::ErrorCode;
use crate::runtime;
use arrow::compute;
use arrow_array::RecordBatch;
use arrow_schema::{DataType, Schema as ArrowSchema};
use lance::dataset::cleanup::CleanupPolicyBuilder;
use lance::dataset::optimize::{compact_files, CompactionOptions};
use lance::dataset::{BatchUDF, ColumnAlteration, NewColumnTransform};
use lance::Dataset;
use serde::{Deserialize, Serialize};

use super::outcome;
use super::output::{to_c_status, write_metrics_json};
use super::util::{
    before_timestamp_from_seconds, block_on_result, canonicalize_lance_field_path,
    commit_dataset_error, cstr_to_str, nonzero_u64_to_usize_opt, optional_cstr_array,
    parse_metadata_update, parse_options_json, runtime_error, take_arrow_schema, FfiError,
    FfiResult,
};

fn parse_batch_size_from_config(dataset: &Dataset) -> Option<u32> {
    dataset
        .config()
        .get("lance.add_columns.batch_size")
        .and_then(|v| v.trim().parse::<u32>().ok())
        .filter(|v| *v > 0)
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct CompactFilesOptionsInput {
    target_rows_per_fragment: Option<usize>,
    max_rows_per_group: Option<usize>,
    max_bytes_per_file: Option<usize>,
    materialize_deletions: Option<bool>,
    materialize_deletions_threshold: Option<f32>,
    num_threads: Option<usize>,
    batch_size: Option<usize>,
    defer_index_remap: Option<bool>,
}

#[derive(Debug, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct CleanupOldVersionsOptionsInput {
    older_than_seconds: i64,
    delete_unverified: bool,
    error_if_tagged_old_versions: bool,
    retain_n_versions: Option<u64>,
    versions: Option<Vec<u64>>,
}

#[derive(Debug, Serialize)]
struct CleanupOldVersionsMetricsOutput {
    bytes_removed: u64,
    old_versions: u64,
}

impl Default for CleanupOldVersionsOptionsInput {
    fn default() -> Self {
        Self {
            older_than_seconds: 0,
            delete_unverified: false,
            error_if_tagged_old_versions: true,
            retain_n_versions: None,
            versions: None,
        }
    }
}

fn parse_compaction_options_json(options_json: *const c_char) -> FfiResult<CompactionOptions> {
    let input: CompactFilesOptionsInput =
        unsafe { parse_options_json(options_json, "compact_files") }?;

    let mut options = CompactionOptions::default();
    if let Some(v) = input.target_rows_per_fragment {
        options.target_rows_per_fragment = v;
    }
    if let Some(v) = input.max_rows_per_group {
        options.max_rows_per_group = v;
    }
    if let Some(v) = input.max_bytes_per_file {
        options.max_bytes_per_file = Some(v);
    }
    if let Some(v) = input.materialize_deletions {
        options.materialize_deletions = v;
    }
    if let Some(v) = input.materialize_deletions_threshold {
        options.materialize_deletions_threshold = v;
    }
    if let Some(v) = input.num_threads {
        options.num_threads = Some(v);
    }
    if let Some(v) = input.batch_size {
        options.batch_size = Some(v);
    }
    if let Some(v) = input.defer_index_remap {
        options.defer_index_remap = v;
    }
    options.validate().map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("compaction options: {err}"),
        )
    })?;
    Ok(options)
}

fn parse_cleanup_options_json(
    options_json: *const c_char,
) -> FfiResult<CleanupOldVersionsOptionsInput> {
    unsafe { parse_options_json(options_json, "cleanup_old_versions") }
}

fn parse_arrow_schema(schema: *const c_void, what: &'static str) -> FfiResult<Arc<ArrowSchema>> {
    let ffi_schema = unsafe { take_arrow_schema(schema.cast_mut(), what)? };
    let data_type = DataType::try_from(&*ffi_schema).map_err(|err| {
        FfiError::new(ErrorCode::InvalidArgument, format!("{what} import: {err}"))
    })?;
    let DataType::Struct(fields) = data_type else {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} must be a struct"),
        ));
    };
    Ok(Arc::new(ArrowSchema::new(fields)))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_add_columns(
    dataset: *mut c_void,
    new_columns_schema: *const c_void,
    expressions: *const *const c_char,
    expressions_len: usize,
    batch_size: u32,
) -> i32 {
    ffi_guard!({
        to_c_status(dataset_add_columns_inner(
            dataset,
            new_columns_schema,
            expressions,
            expressions_len,
            batch_size,
        ))
    })
}

#[allow(
    clippy::too_many_lines,
    reason = "a single FFI entry point that validates the new-column schema, normalises the \
              expression list and maps every failure onto one error code; splitting it would \
              scatter those argument checks away from the C ABI they guard"
)]
fn dataset_add_columns_inner(
    dataset: *mut c_void,
    new_columns_schema: *const c_void,
    expressions: *const *const c_char,
    expressions_len: usize,
    batch_size: u32,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let mut ds = (*handle.dataset).clone();

    let output_schema = parse_arrow_schema(new_columns_schema, "new_columns_schema")?;
    if output_schema.fields().is_empty() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "new_columns_schema must have at least one field",
        ));
    }

    let batch_size = if batch_size == 0 {
        parse_batch_size_from_config(&ds)
    } else {
        Some(batch_size)
    };

    let (outcome, what) = if expressions_len == 0 {
        let transforms = NewColumnTransform::AllNulls(output_schema);
        (
            runtime::block_on(ds.add_columns(transforms, None, batch_size)),
            "dataset add_columns(all_nulls)",
        )
    } else {
        let exprs = unsafe { optional_cstr_array(expressions, expressions_len, "expressions")? };
        if exprs.len() != output_schema.fields().len() {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                "expressions_len must match new_columns_schema field count",
            ));
        }

        let full_read_schema = Arc::new(ArrowSchema::from(ds.schema()));
        let planner = lance::io::exec::Planner::new(full_read_schema);

        let parsed = exprs
            .iter()
            .enumerate()
            .map(|(idx, expr)| {
                let expr = planner.parse_expr(expr).map_err(|err| {
                    FfiError::new(
                        ErrorCode::DatasetAddColumns,
                        format!("expression[{idx}] parse: {err}"),
                    )
                })?;
                let expr = planner.optimize_expr(expr).map_err(|err| {
                    FfiError::new(
                        ErrorCode::DatasetAddColumns,
                        format!("expression[{idx}] optimize: {err}"),
                    )
                })?;
                Ok(expr)
            })
            .collect::<FfiResult<Vec<_>>>()?;

        let mut needed = HashSet::<String>::new();
        for expr in &parsed {
            for col in lance::io::exec::Planner::column_names_in_expr(expr) {
                needed.insert(col);
            }
        }
        let needed_columns = needed.into_iter().collect::<Vec<_>>();
        let read_schema = ds.schema().project(&needed_columns).map_err(|err| {
            FfiError::new(
                ErrorCode::DatasetAddColumns,
                format!("read schema project: {err}"),
            )
        })?;
        let read_schema = Arc::new(ArrowSchema::from(&read_schema));
        let planner = lance::io::exec::Planner::new(read_schema.clone());

        let physical = parsed
            .into_iter()
            .enumerate()
            .map(|(idx, expr)| {
                planner.create_physical_expr(&expr).map_err(|err| {
                    FfiError::new(
                        ErrorCode::DatasetAddColumns,
                        format!("expression[{idx}] physical: {err}"),
                    )
                })
            })
            .collect::<FfiResult<Vec<_>>>()?;

        let output_fields = output_schema.fields().to_vec();
        let schema_ref = output_schema.clone();
        let mapper = move |batch: &RecordBatch| {
            let num_rows = batch.num_rows();
            let mut arrays = Vec::with_capacity(physical.len());
            for (idx, (field, expr)) in output_fields.iter().zip(physical.iter()).enumerate() {
                let arr = expr
                    .evaluate(batch)
                    .map_err(|err| {
                        lance::Error::invalid_input(format!("expression[{idx}] evaluate: {err}"))
                    })?
                    .into_array(num_rows)
                    .map_err(|err| {
                        lance::Error::invalid_input(format!("expression[{idx}] into_array: {err}"))
                    })?;
                let arr = if arr.data_type() == field.data_type() {
                    arr
                } else {
                    compute::cast(&arr, field.data_type()).map_err(|err| {
                        lance::Error::invalid_input(format!("expression[{idx}] cast: {err}"))
                    })?
                };
                arrays.push(arr);
            }
            RecordBatch::try_new(schema_ref.clone(), arrays)
                .map_err(|err| lance::Error::invalid_input(format!("output batch: {err}")))
        };

        let transforms = NewColumnTransform::BatchUDF(BatchUDF {
            mapper: Box::new(mapper),
            output_schema,
            result_checkpoint: None,
        });

        let read_columns = Some(
            read_schema
                .fields()
                .iter()
                .map(|f| f.name().clone())
                .collect::<Vec<_>>(),
        );
        (
            runtime::block_on(ds.add_columns(transforms, read_columns, batch_size)),
            "dataset add_columns(sql)",
        )
    };

    commit_dataset_error(
        handle,
        ds,
        outcome.map_err(runtime_error),
        ErrorCode::DatasetAddColumns,
        what,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_drop_columns(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
) -> i32 {
    ffi_guard!({ to_c_status(dataset_drop_columns_inner(dataset, columns, columns_len)) })
}

fn dataset_drop_columns_inner(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
) -> FfiResult<()> {
    if columns_len == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "columns_len must be > 0",
        ));
    }
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let cols = unsafe { optional_cstr_array(columns, columns_len, "columns")? };

    let mut ds = (*handle.dataset).clone();
    let col_refs = cols
        .iter()
        .map(std::string::String::as_str)
        .collect::<Vec<_>>();
    let outcome = runtime::block_on(ds.drop_columns(&col_refs)).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetDropColumns,
        "dataset drop_columns",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_alter_columns_rename(
    dataset: *mut c_void,
    path: *const c_char,
    new_name: *const c_char,
) -> i32 {
    ffi_guard!({ to_c_status(dataset_alter_columns_rename_inner(dataset, path, new_name)) })
}

fn dataset_alter_columns_rename_inner(
    dataset: *mut c_void,
    path: *const c_char,
    new_name: *const c_char,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let new_name = unsafe { cstr_to_str(new_name, "new_name")? }.to_string();

    let mut ds = (*handle.dataset).clone();
    let path = canonicalize_lance_field_path(ds.schema(), &path, "path")?;
    let alteration = ColumnAlteration::new(path).rename(new_name);
    let outcome = runtime::block_on(ds.alter_columns(&[alteration])).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetAlterColumns,
        "dataset alter_columns(rename)",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_alter_columns_set_nullable(
    dataset: *mut c_void,
    path: *const c_char,
    nullable: u8,
) -> i32 {
    ffi_guard!({
        to_c_status(dataset_alter_columns_set_nullable_inner(
            dataset,
            path,
            nullable != 0,
        ))
    })
}

fn dataset_alter_columns_set_nullable_inner(
    dataset: *mut c_void,
    path: *const c_char,
    nullable: bool,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();

    let mut ds = (*handle.dataset).clone();
    let path = canonicalize_lance_field_path(ds.schema(), &path, "path")?;
    let alteration = ColumnAlteration::new(path).set_nullable(nullable);
    let outcome = runtime::block_on(ds.alter_columns(&[alteration])).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetAlterColumns,
        "dataset alter_columns(nullable)",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_alter_columns_cast(
    dataset: *mut c_void,
    path: *const c_char,
    new_type_schema: *const c_void,
) -> i32 {
    ffi_guard!({
        to_c_status(dataset_alter_columns_cast_inner(
            dataset,
            path,
            new_type_schema,
        ))
    })
}

fn dataset_alter_columns_cast_inner(
    dataset: *mut c_void,
    path: *const c_char,
    new_type_schema: *const c_void,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();

    let type_schema = parse_arrow_schema(new_type_schema, "new_type_schema")?;
    if type_schema.fields().len() != 1 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "new_type_schema must have exactly one field",
        ));
    }
    let new_type = type_schema.fields()[0].data_type().clone();

    let mut ds = (*handle.dataset).clone();
    let path = canonicalize_lance_field_path(ds.schema(), &path, "path")?;
    let alteration = ColumnAlteration::new(path).cast_to(new_type);
    let outcome = runtime::block_on(ds.alter_columns(&[alteration])).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetAlterColumns,
        "dataset alter_columns(cast)",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_update_table_metadata(
    dataset: *mut c_void,
    key: *const c_char,
    value: *const c_char,
) -> i32 {
    ffi_guard!({ to_c_status(dataset_update_table_metadata_inner(dataset, key, value)) })
}

fn dataset_update_table_metadata_inner(
    dataset: *mut c_void,
    key: *const c_char,
    value: *const c_char,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let (key, value) = unsafe { parse_metadata_update(key, value)? };

    let mut ds = (*handle.dataset).clone();
    let updates = [(key.as_str(), value.as_deref())];
    let outcome =
        runtime::block_on(async { ds.update_metadata(updates).await }).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome.map(|result| result.map(|_| ())),
        ErrorCode::DatasetUpdateMetadata,
        "dataset update_metadata",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_update_schema_metadata(
    dataset: *mut c_void,
    key: *const c_char,
    value: *const c_char,
) -> i32 {
    ffi_guard!({ to_c_status(dataset_update_schema_metadata_inner(dataset, key, value)) })
}

fn dataset_update_schema_metadata_inner(
    dataset: *mut c_void,
    key: *const c_char,
    value: *const c_char,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let (key, value) = unsafe { parse_metadata_update(key, value)? };

    let mut ds = (*handle.dataset).clone();
    let updates = [(key.as_str(), value.as_deref())];
    let outcome = runtime::block_on(async { ds.update_schema_metadata(updates).await })
        .map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome.map(|result| result.map(|_| ())),
        ErrorCode::DatasetUpdateSchemaMetadata,
        "dataset update_schema_metadata",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_update_field_metadata(
    dataset: *mut c_void,
    field_path: *const c_char,
    key: *const c_char,
    value: *const c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(dataset_update_field_metadata_inner(
            dataset, field_path, key, value,
        ))
    })
}

fn dataset_update_field_metadata_inner(
    dataset: *mut c_void,
    field_path: *const c_char,
    key: *const c_char,
    value: *const c_char,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let field_path = unsafe { cstr_to_str(field_path, "field_path")? }.to_string();
    let (key, value) = unsafe { parse_metadata_update(key, value)? };

    let mut table = (*handle.dataset).clone();
    let outcome = {
        let update = table
            .update_field_metadata()
            .update(field_path.as_str(), [(key.as_str(), value.as_deref())]);
        match update {
            Ok(builder) => runtime::block_on(async { builder.await })
                .map_err(runtime_error)
                .map(|result| result.map(|_| ())),
            Err(err) => Err(FfiError::new(
                ErrorCode::DatasetUpdateFieldMetadata,
                format!("update_field_metadata: {err}"),
            )),
        }
    };
    commit_dataset_error(
        handle,
        table,
        outcome,
        ErrorCode::DatasetUpdateFieldMetadata,
        "dataset update_field_metadata",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_compact_files_with_options(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                dataset_compact_files_with_options_inner(dataset, options_json, out_metrics_json)
            }),
        )
    })
}

fn dataset_compact_files_with_options_inner(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> FfiResult<()> {
    let handle = unsafe { super::util::dataset_handle_mut(dataset)? };
    let mut ds = (*handle.dataset).clone();
    let options = parse_compaction_options_json(options_json)?;

    let outcome = runtime::block_on(compact_files(&mut ds, options, None)).map_err(runtime_error);
    let metrics = commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetCompactFiles,
        "dataset compact_files",
    )?;
    write_metrics_json(
        &metrics,
        out_metrics_json,
        "compact_files metrics_json",
        ErrorCode::DatasetCompactFiles,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_cleanup_old_versions(
    dataset: *mut c_void,
    older_than_seconds: i64,
    delete_unverified: u8,
) -> i32 {
    ffi_guard!({
        let options = CleanupOldVersionsOptionsInput {
            older_than_seconds,
            delete_unverified: delete_unverified != 0,
            ..Default::default()
        };
        to_c_status(dataset_cleanup_old_versions_with_options_struct(
            dataset,
            &options,
            ptr::null_mut(),
        ))
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_cleanup_old_versions_with_options(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                parse_cleanup_options_json(options_json).and_then(|options| {
                    dataset_cleanup_old_versions_with_options_struct(
                        dataset,
                        &options,
                        out_metrics_json,
                    )
                })
            }),
        )
    })
}

fn dataset_cleanup_old_versions_with_options_struct(
    dataset: *mut c_void,
    options: &CleanupOldVersionsOptionsInput,
    out_metrics_json: *mut *mut c_char,
) -> FfiResult<()> {
    let before_timestamp =
        before_timestamp_from_seconds(options.older_than_seconds, "older_than_seconds")?;
    let retain_n_versions =
        nonzero_u64_to_usize_opt(options.retain_n_versions, "retain_n_versions")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let ds = (*handle.dataset).clone();
    let mut builder = CleanupPolicyBuilder::default()
        .before_timestamp(before_timestamp)
        .delete_unverified(options.delete_unverified)
        .error_if_tagged_old_versions(options.error_if_tagged_old_versions);

    if let Some(retain_n_versions) = retain_n_versions {
        builder = block_on_result(
            builder.retain_n_versions(&ds, retain_n_versions),
            ErrorCode::DatasetCleanupOldVersions,
            "cleanup_old_versions retain_n_versions",
        )?;
    }

    if let Some(versions) = options.versions.clone() {
        builder = builder.versions(versions).map_err(|err| {
            FfiError::new(
                ErrorCode::InvalidArgument,
                format!("cleanup_old_versions versions: {err}"),
            )
        })?;
    }

    let policy = builder.build();
    let stats = block_on_result(
        ds.cleanup_with_policy(policy),
        ErrorCode::DatasetCleanupOldVersions,
        "dataset cleanup_old_versions",
    )?;
    let metrics = CleanupOldVersionsMetricsOutput {
        bytes_removed: stats.bytes_removed,
        old_versions: stats.old_versions,
    };
    write_metrics_json(
        &metrics,
        out_metrics_json,
        "cleanup_old_versions metrics_json",
        ErrorCode::DatasetCleanupOldVersions,
    )
}

#[cfg(test)]
pub mod tests {
    use std::ffi::{c_char, c_void, CString};
    use std::ptr;

    use arrow::ffi::FFI_ArrowSchema;
    use arrow_schema::{DataType, Field, Schema};

    use crate::error::{
        clear_last_error, lance_last_error_code, lance_last_error_message, ErrorCode,
    };

    use super::super::arrow_export::lance_free_schema;
    use super::super::dataset::{
        lance_close_dataset, lance_dataset_version, lance_get_schema_for_scan,
    };
    use super::super::metadata_export::lance_dataset_list_table_metadata;
    use super::super::test_support::write_id_tag_dataset;
    use super::super::types::{DatasetHandle, SchemaHandle};
    use super::*;

    pub fn write_dataset(prefix: &str) -> (std::path::PathBuf, *mut c_void) {
        write_id_tag_dataset(prefix, &[1, 2, 3], &["a", "b", "c"], false)
    }

    pub use super::super::test_support::take_string;

    fn invalid_utf8() -> CString {
        CString::new(vec![0xffu8]).unwrap()
    }

    #[test]
    fn mutations_refresh_the_open_handle_state() {
        let (dir, handle) = write_dataset("hyleon-ffi-refresh");
        let version_before = unsafe { lance_dataset_version(handle) };
        assert!(version_before > 0);

        let key = CString::new("hyleon.ffi.refresh").unwrap();
        let value = CString::new("after").unwrap();
        let rc =
            unsafe { lance_dataset_update_table_metadata(handle, key.as_ptr(), value.as_ptr()) };
        assert_eq!(rc, 0);

        let version_after_metadata = unsafe { lance_dataset_version(handle) };
        assert!(version_after_metadata > version_before);
        let metadata = take_string(unsafe { lance_dataset_list_table_metadata(handle) });
        assert!(
            metadata.contains("hyleon.ffi.refresh\tafter"),
            "unexpected table metadata: {metadata}"
        );

        let new_schema = Schema::new(vec![Field::new("extra", DataType::Int64, true)]);
        let ffi_schema = FFI_ArrowSchema::try_from(&new_schema).unwrap();
        let rc = unsafe {
            lance_dataset_add_columns(
                handle,
                (&raw const ffi_schema).cast::<c_void>(),
                ptr::null(),
                0,
                0,
            )
        };
        assert_eq!(rc, 0);

        let version_after_add = unsafe { lance_dataset_version(handle) };
        assert!(version_after_add > version_after_metadata);

        let stored = unsafe { &*(handle as *const DatasetHandle) };
        assert!(stored.arrow_schema.field_with_name("extra").is_ok());

        let scan_schema = unsafe { lance_get_schema_for_scan(handle) };
        assert!(!scan_schema.is_null());
        let scanned = unsafe { &*(scan_schema as *const SchemaHandle) };
        assert!(scanned.field_with_name("extra").is_ok());
        unsafe { lance_free_schema(scan_schema) };

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn alter_columns_rename_renames_the_column_and_bumps_the_version() {
        let (dir, handle) = write_dataset("hyleon-ffi-alter-rename");
        let version_before = unsafe { lance_dataset_version(handle) };

        let path = CString::new("TAG").unwrap();
        let new_name = CString::new("label").unwrap();
        clear_last_error();
        let rc =
            unsafe { lance_dataset_alter_columns_rename(handle, path.as_ptr(), new_name.as_ptr()) };
        assert_eq!(rc, 0);

        let version_after = unsafe { lance_dataset_version(handle) };
        assert!(version_after > version_before);

        let stored = unsafe { &*(handle as *const DatasetHandle) };
        assert!(stored.arrow_schema.field_with_name("label").is_ok());
        assert!(stored.arrow_schema.field_with_name("tag").is_err());

        let scan_schema = unsafe { lance_get_schema_for_scan(handle) };
        assert!(!scan_schema.is_null());
        let scanned = unsafe { &*(scan_schema as *const SchemaHandle) };
        assert!(scanned.field_with_name("label").is_ok());
        assert!(scanned.field_with_name("tag").is_err());
        unsafe { lance_free_schema(scan_schema) };

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn alter_columns_rename_reads_only_the_nul_terminated_prefix() {
        let (dir, handle) = write_dataset("hyleon-ffi-alter-rename-nul");
        let path = CString::new("tag").unwrap();
        let remaining_bytes = b"label\0ignored";

        clear_last_error();
        let rc = unsafe {
            lance_dataset_alter_columns_rename(
                handle,
                path.as_ptr(),
                remaining_bytes.as_ptr().cast::<c_char>(),
            )
        };
        assert_eq!(rc, 0);

        let stored = unsafe { &*(handle as *const DatasetHandle) };
        assert!(stored.arrow_schema.field_with_name("label").is_ok());

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn add_columns_rejects_empty_new_columns_schema() {
        let (dir, handle) = write_dataset("hyleon-ffi-add-columns-empty");
        clear_last_error();
        let empty = Schema::new(Vec::<Field>::new());
        let ffi_schema = FFI_ArrowSchema::try_from(&empty).unwrap();
        let rc = unsafe {
            lance_dataset_add_columns(
                handle,
                (&raw const ffi_schema).cast::<c_void>(),
                ptr::null(),
                0,
                0,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn alter_columns_cast_rejects_multi_field_schema() {
        let (dir, handle) = write_dataset("hyleon-ffi-alter-cast-multi");
        clear_last_error();
        let schema = Schema::new(vec![
            Field::new("a", DataType::Int64, true),
            Field::new("b", DataType::Int64, true),
        ]);
        let ffi_schema = FFI_ArrowSchema::try_from(&schema).unwrap();
        let path = CString::new("tag").unwrap();
        let rc = unsafe {
            lance_dataset_alter_columns_cast(
                handle,
                path.as_ptr(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn update_table_metadata_rejects_invalid_utf8_value() {
        let (dir, handle) = write_dataset("hyleon-ffi-table-metadata-utf8");
        clear_last_error();
        let key = CString::new("owner").unwrap();
        let value = invalid_utf8();
        let rc =
            unsafe { lance_dataset_update_table_metadata(handle, key.as_ptr(), value.as_ptr()) };

        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::Utf8 as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn update_schema_metadata_rejects_invalid_utf8_value() {
        let (dir, handle) = write_dataset("hyleon-ffi-schema-metadata-utf8");
        clear_last_error();
        let key = CString::new("owner").unwrap();
        let value = invalid_utf8();
        let rc =
            unsafe { lance_dataset_update_schema_metadata(handle, key.as_ptr(), value.as_ptr()) };

        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::Utf8 as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn update_field_metadata_rejects_invalid_utf8_value() {
        let (dir, handle) = write_dataset("hyleon-ffi-field-metadata-utf8");
        clear_last_error();
        let field_path = CString::new("tag").unwrap();
        let key = CString::new("owner").unwrap();
        let value = invalid_utf8();
        let rc = unsafe {
            lance_dataset_update_field_metadata(
                handle,
                field_path.as_ptr(),
                key.as_ptr(),
                value.as_ptr(),
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::Utf8 as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn compact_files_with_options_rejects_unparsable_options_json() {
        let (dir, handle) = write_dataset("hyleon-ffi-compact-options");
        clear_last_error();
        let options = CString::new("not json").unwrap();
        let mut metrics: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            lance_dataset_compact_files_with_options(handle, options.as_ptr(), &raw mut metrics)
        };

        assert_eq!(rc, -1);
        assert!(metrics.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn cleanup_old_versions_with_options_rejects_unparsable_options_json() {
        let (dir, handle) = write_dataset("hyleon-ffi-cleanup-options");
        clear_last_error();
        let options = CString::new("not json").unwrap();
        let mut metrics: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            lance_dataset_cleanup_old_versions_with_options(
                handle,
                options.as_ptr(),
                &raw mut metrics,
            )
        };

        assert_eq!(rc, -1);
        assert!(metrics.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn cleanup_old_versions_rejects_out_of_range_older_than_seconds() {
        let (dir, handle) = write_dataset("hyleon-ffi-cleanup-range");

        clear_last_error();
        let rc = unsafe { lance_dataset_cleanup_old_versions(handle, -1, 0) };
        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        assert_eq!(
            take_string(lance_last_error_message()),
            "older_than_seconds must be >= 0"
        );

        for older_than_seconds in [10_000_000_000_000i64, 10_000_000_000_000_000, i64::MAX] {
            clear_last_error();
            let rc = unsafe { lance_dataset_cleanup_old_versions(handle, older_than_seconds, 0) };
            assert_eq!(rc, -1, "older_than_seconds = {older_than_seconds}");
            assert_eq!(
                lance_last_error_code(),
                ErrorCode::InvalidArgument as i32,
                "older_than_seconds = {older_than_seconds}"
            );
            let message = take_string(lance_last_error_message());
            assert!(
                message.contains("older_than_seconds out of range"),
                "{message}"
            );
            assert!(
                message.contains(&older_than_seconds.to_string()),
                "{message}"
            );
        }

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn cleanup_old_versions_accepts_zero_older_than_seconds() {
        let (dir, handle) = write_dataset("hyleon-ffi-cleanup-zero");
        clear_last_error();
        let options = CString::new(r#"{"older_than_seconds":0}"#).unwrap();
        let mut metrics: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            lance_dataset_cleanup_old_versions_with_options(
                handle,
                options.as_ptr(),
                &raw mut metrics,
            )
        };

        assert_eq!(rc, 0);
        let metrics_json = take_string(metrics);
        assert!(metrics_json.contains("bytes_removed"), "{metrics_json}");
        assert!(metrics_json.contains("old_versions"), "{metrics_json}");

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }
}
