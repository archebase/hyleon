use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::ptr;
use std::sync::Arc;

use arrow_array::cast::AsArray;
use arrow_array::types::UInt64Type;
use datafusion::logical_expr::Expr;
use datafusion::physical_plan::SendableRecordBatchStream;
use datafusion::scalar::ScalarValue;
use datafusion::sql::unparser::expr_to_sql;
use futures::TryStreamExt;
use lance::dataset::builder::DatasetBuilder;
use lance::dataset::statistics::DatasetStatisticsExt;
use lance::dataset::transaction::{Operation, Transaction};
use lance::dataset::Dataset;
use lance::deps::datafusion;
use lance::session::Session;

use crate::constants::ROW_ID_COLUMN;
use crate::error::ErrorCode;
use crate::runtime;

use super::mem_wal_dml;
use super::outcome::{self, FfiValue};
use super::output::{to_c_handle, to_c_i64, to_c_status};
use super::types::DatasetHandle;
use super::update::{apply_deletions, resolve_row_addrs, CapturedRowIds};
use super::util::{
    block_on_result, cstr_to_str, dataset_error_code, dataset_internal_options,
    free_owned_list_with_len, open_dataset, open_dataset_arc, optional_session_handle,
    parse_optional_filter_ir, parse_storage_options, release_handle, runtime_failure_for,
    to_c_pointer_with_len_tracked, write_out, FfiError, FfiResult, ListProducer, NullOut,
    OwnedList, LANCE_INTERNAL_VERSION_KEY,
};

const FRAGMENT_LIST: ListProducer = ListProducer::new("lance_free_fragment_list");
const FRAGMENT_STATS_LIST: ListProducer = ListProducer::new("lance_free_fragment_stats_list");
const NAMED_FIELD_STATS_LIST: ListProducer = ListProducer::new("lance_free_named_field_stats_list");

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct LanceFragmentStats {
    pub fragment_id: u64,
    pub num_rows: i64,
    pub disk_bytes: u64,
    pub disk_bytes_complete: u8,
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset(path: *const c_char) -> *mut c_void {
    ffi_guard!({ to_c_handle(open_dataset_inner(path, ptr::null_mut())) })
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_with_session(
    path: *const c_char,
    session: *mut c_void,
) -> *mut c_void {
    ffi_guard!({ to_c_handle(open_dataset_inner(path, session)) })
}

fn open_dataset_inner(path: *const c_char, session: *mut c_void) -> FfiResult<DatasetHandle> {
    let path_str = unsafe { cstr_to_str(path, "path")? };
    let session = unsafe { optional_session_handle(session)? };
    let dataset = open_dataset(path_str, HashMap::new(), session, ErrorCode::DatasetOpen)?;
    let dataset = Arc::new(dataset);
    Ok(DatasetHandle::new(dataset))
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_with_storage_options(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(open_dataset_with_storage_options_inner(
            path,
            option_keys,
            option_values,
            options_len,
            ptr::null_mut(),
        ))
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_with_storage_options_and_session(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(open_dataset_with_storage_options_inner(
            path,
            option_keys,
            option_values,
            options_len,
            session,
        ))
    })
}

fn open_dataset_with_storage_options_version(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    version: Option<u64>,
) -> FfiResult<DatasetHandle> {
    let path_str = unsafe { cstr_to_str(path, "path")? };
    let session = unsafe { optional_session_handle(session)? };

    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let internal = dataset_internal_options(&storage_options)?;

    let dataset = open_dataset_arc(
        path_str,
        storage_options,
        session,
        ErrorCode::DatasetOpen,
        version,
    )?;
    Ok(DatasetHandle::new(dataset).with_mem_wal_visibility(internal.visibility))
}

fn open_dataset_with_storage_options_inner(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
) -> FfiResult<DatasetHandle> {
    open_dataset_with_storage_options_version(
        path,
        option_keys,
        option_values,
        options_len,
        session,
        None,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_at_version_with_storage_options_and_session(
    path: *const c_char,
    version: u64,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(open_dataset_at_version_with_storage_options_inner(
            path,
            version,
            option_keys,
            option_values,
            options_len,
            session,
        ))
    })
}

fn open_dataset_at_version_with_storage_options_inner(
    path: *const c_char,
    version: u64,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
) -> FfiResult<DatasetHandle> {
    let override_version = if version == 0 { None } else { Some(version) };
    open_dataset_with_storage_options_version(
        path,
        option_keys,
        option_values,
        options_len,
        session,
        override_version,
    )
}

fn invalidate_read_cache_inner(path: *const c_char) -> FfiResult<()> {
    let path = unsafe { cstr_to_str(path, "path")? };
    super::mem_wal_replay::invalidate_read_snapshot_cache(path);
    super::mem_wal::mem_wal_writer::invalidate_writer_cache(path);
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_read_caches_invalidate(path: *const c_char) -> i32 {
    ffi_guard!({ to_c_status(invalidate_read_cache_inner(path)) })
}
#[no_mangle]
pub unsafe extern "C" fn lance_dataset_restore_version(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    target_version: u64,
) -> i32 {
    ffi_guard!({
        to_c_status(restore_version_inner(
            path,
            option_keys,
            option_values,
            options_len,
            session,
            target_version,
        ))
    })
}

fn restore_version_inner(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    target_version: u64,
) -> FfiResult<()> {
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let session = unsafe { optional_session_handle(session)? };
    let dataset = open_dataset(
        &path,
        storage_options,
        session,
        ErrorCode::DatasetCommitTransaction,
    )?;
    let store = block_on_result(
        dataset.object_store(None),
        ErrorCode::DatasetCommitTransaction,
        "truncate dataset versions: object store",
    )?;
    let location = dataset.branch_location();
    let versions_prefix = location.path.clone().join("_versions");
    let listed = block_on_result(
        store.inner.list_with_delimiter(Some(&versions_prefix)),
        ErrorCode::DatasetCommitTransaction,
        "truncate dataset versions: list manifests",
    )?;
    for object in listed.objects {
        let Some(name) = object.location.filename() else {
            continue;
        };
        let Some(stem) = name.strip_suffix(".manifest") else {
            continue;
        };
        let Ok(raw) = stem.parse::<u64>() else {
            continue;
        };
        let version = if raw > (1_u64 << 40) {
            u64::MAX - raw
        } else {
            raw
        };
        if version <= target_version {
            continue;
        }
        match block_on_result(
            store.delete(&object.location),
            ErrorCode::DatasetCommitTransaction,
            "truncate dataset versions: delete manifest",
        ) {
            Ok(()) => {}
            Err(err) => {
                if !err.message.contains("not found") && !err.message.contains("NotFound") {
                    return Err(err);
                }
            }
        }
    }
    let txn_prefix = location.path.join("_transactions");
    if let Ok(listed) = block_on_result(
        store.inner.list_with_delimiter(Some(&txn_prefix)),
        ErrorCode::DatasetCommitTransaction,
        "truncate dataset versions: list transactions",
    ) {
        for object in listed.objects {
            let Some(name) = object.location.filename() else {
                continue;
            };
            let Some((version_text, _)) = name.split_once('-') else {
                continue;
            };
            let Ok(version) = version_text.parse::<u64>() else {
                continue;
            };
            if version <= target_version {
                continue;
            }
            let _ = block_on_result(
                store.delete(&object.location),
                ErrorCode::DatasetCommitTransaction,
                "truncate dataset versions: delete transaction",
            );
        }
    }
    Ok(())
}
#[no_mangle]
pub unsafe extern "C" fn lance_close_dataset(dataset: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<DatasetHandle>(dataset);
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_count_rows(dataset: *mut c_void) -> i64 {
    ffi_guard!({ to_c_i64(dataset_count_rows_inner(dataset)) })
}

fn dataset_count_rows_inner(dataset: *mut c_void) -> FfiResult<i64> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };

    let rows = block_on_result(
        handle.dataset().count_rows(None),
        ErrorCode::DatasetCountRows,
        "dataset count_rows",
    )?;

    i64::try_from(rows)
        .map_err(|_| FfiError::new(ErrorCode::DatasetCountRows, "row count overflow"))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_version(dataset: *mut c_void) -> i64 {
    ffi_guard!({ to_c_i64(dataset_version_inner(dataset)) })
}

fn dataset_version_inner(dataset: *mut c_void) -> FfiResult<i64> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };

    i64::try_from(handle.dataset().manifest.version)
        .map_err(|_| FfiError::new(ErrorCode::DatasetVersion, "dataset version overflow"))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_latest_version_with_storage_options(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    option_count: usize,
) -> i64 {
    ffi_guard!({
        to_c_i64(dataset_latest_version_with_storage_options_inner(
            uri,
            option_keys,
            option_values,
            option_count,
        ))
    })
}

fn dataset_latest_version_with_storage_options_inner(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    option_count: usize,
) -> FfiResult<i64> {
    let uri = unsafe { cstr_to_str(uri, "uri")? };
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, option_count)? };
    let locations = match runtime::block_on(
        DatasetBuilder::from_uri(uri)
            .with_storage_options(storage_options)
            .list_manifest_locations(),
    ) {
        Ok(Ok(locations)) => locations,
        Ok(Err(err)) => {
            return Err(FfiError::new(
                dataset_error_code(&err, ErrorCode::DatasetVersion),
                format!("dataset latest version '{uri}': {err}"),
            ));
        }
        Err(err) => return Err(runtime_failure_for(ErrorCode::DatasetVersion, err)),
    };
    let latest = locations
        .into_iter()
        .map(|location| location.version)
        .max()
        .ok_or_else(|| {
            FfiError::new(
                ErrorCode::DatasetNotFound,
                format!("dataset latest version '{uri}': no manifests found"),
            )
        })?;
    i64::try_from(latest).map_err(|_| {
        FfiError::new(
            ErrorCode::DatasetVersion,
            format!("dataset latest version '{uri}': version overflow"),
        )
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_get_schema_for_scan(dataset: *mut c_void) -> *mut c_void {
    ffi_guard!({ to_c_handle(get_schema_for_scan_inner(dataset)) })
}

fn get_schema_for_scan_inner(dataset: *mut c_void) -> FfiResult<super::types::SchemaHandle> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };

    let mut scanner = handle.dataset().scan();
    let has_row_id = handle
        .arrow_schema
        .fields
        .iter()
        .any(|f| f.name() == ROW_ID_COLUMN);
    if !has_row_id {
        scanner.with_row_id();
    }

    let schema = block_on_result(scanner.schema(), ErrorCode::SchemaExport, "scan schema")?;

    Ok(schema)
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_fragments(
    dataset: *mut c_void,
    out_len: *mut usize,
) -> *mut u64 {
    ffi_guard!({
        to_c_pointer_with_len_tracked(
            out_len,
            "dataset fragments",
            FRAGMENT_LIST,
            || dataset_list_fragments_inner(dataset),
            OwnedList::new,
        )
    })
}

fn dataset_list_fragments_inner(dataset: *mut c_void) -> FfiResult<Vec<u64>> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    Ok(handle.dataset().fragments().iter().map(|f| f.id).collect())
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_fragment_stats(
    dataset: *mut c_void,
    out_len: *mut usize,
) -> *mut LanceFragmentStats {
    ffi_guard!({
        to_c_pointer_with_len_tracked(
            out_len,
            "fragment stats",
            FRAGMENT_STATS_LIST,
            || dataset_list_fragment_stats_inner(dataset),
            OwnedList::new,
        )
    })
}

fn dataset_list_fragment_stats_inner(dataset: *mut c_void) -> FfiResult<Vec<LanceFragmentStats>> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };

    let mut out: Vec<LanceFragmentStats> = Vec::with_capacity(handle.dataset().fragments().len());
    for frag in handle.dataset().fragments().iter() {
        let mut disk_bytes = 0u64;
        let mut disk_bytes_complete = 1u8;
        for file in frag.referenced_lance_files() {
            if let Some(sz) = file.file_size_bytes.get() {
                disk_bytes = disk_bytes.saturating_add(sz.get());
            } else {
                disk_bytes_complete = 0;
            }
        }
        let num_rows = frag
            .num_rows()
            .map_or(-1, |v| i64::try_from(v).unwrap_or(-1));
        out.push(LanceFragmentStats {
            fragment_id: frag.id,
            num_rows,
            disk_bytes,
            disk_bytes_complete,
        });
    }

    Ok(out)
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_fragment_list(ptr: *mut u64, len: usize) {
    ffi_guard!({
        unsafe { free_owned_list_with_len(ptr, if ptr.is_null() { 0 } else { len }, |_| {}) }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_fragment_stats_list(ptr: *mut LanceFragmentStats, len: usize) {
    ffi_guard!({
        unsafe { free_owned_list_with_len(ptr, if ptr.is_null() { 0 } else { len }, |_| {}) }
    });
}

macro_rules! fetch_data_stats {
    ($handle:expr) => {
        block_on_result(
            $handle.dataset_arc().calculate_data_stats(),
            ErrorCode::DatasetCalculateDataStats,
            "dataset calculate_data_stats",
        )?
    };
}

#[repr(C)]
pub struct LanceNamedFieldStats {
    pub name: *const c_char,
    pub bytes_on_disk: u64,
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_named_field_stats(
    dataset: *mut c_void,
    out_len: *mut usize,
) -> *mut LanceNamedFieldStats {
    ffi_guard!({
        to_c_pointer_with_len_tracked(
            out_len,
            "named field stats",
            NAMED_FIELD_STATS_LIST,
            || dataset_list_named_field_stats_inner(dataset),
            |items| {
                OwnedList::new(
                    items
                        .into_iter()
                        .map(|(name, bytes_on_disk)| LanceNamedFieldStats {
                            name: name.into_raw(),
                            bytes_on_disk,
                        })
                        .collect(),
                )
            },
        )
    })
}

fn top_level_field_bytes(
    fields: &[lance_core::datatypes::Field],
    bytes_by_id: &HashMap<i32, u64>,
) -> Vec<(String, u64)> {
    fn sum_subtree(
        field: &lance_core::datatypes::Field,
        bytes_by_id: &HashMap<i32, u64>,
    ) -> (u64, bool) {
        let own = bytes_by_id.get(&field.id).copied();
        let mut present = own.is_some();
        let mut total = own.unwrap_or(0);
        for child in &field.children {
            let (child_total, child_present) = sum_subtree(child, bytes_by_id);
            total += child_total;
            present |= child_present;
        }
        (total, present)
    }

    fields
        .iter()
        .filter_map(|field| {
            let (total, present) = sum_subtree(field, bytes_by_id);
            present.then_some((field.name.clone(), total))
        })
        .collect()
}

fn dataset_list_named_field_stats_inner(dataset: *mut c_void) -> FfiResult<Vec<(CString, u64)>> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let stats = fetch_data_stats!(handle);

    let lance_schema = handle.dataset().schema();
    let mut bytes_by_id: HashMap<i32, u64> = HashMap::new();
    for field in &stats.fields {
        *bytes_by_id
            .entry(i32::from_ne_bytes(field.id.to_ne_bytes()))
            .or_default() += field.bytes_on_disk;
    }

    let exported = top_level_field_bytes(&lance_schema.fields, &bytes_by_id);
    let names = super::util::to_c_strings_checked(
        exported.iter().map(|(name, _)| name.as_str()),
        "lance_dataset_list_named_field_stats field name",
    )?;
    Ok(names
        .into_iter()
        .zip(exported.iter().map(|(_, bytes_on_disk)| *bytes_on_disk))
        .collect())
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_named_field_stats_list(
    ptr: *mut LanceNamedFieldStats,
    len: usize,
) {
    ffi_guard!({
        unsafe {
            free_owned_list_with_len(ptr, if ptr.is_null() { 0 } else { len }, |item| {
                if !item.name.is_null() {
                    drop(CString::from_raw(item.name.cast_mut()));
                }
            });
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_delete_transaction_with_storage_options(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    session: *mut c_void,
    out_transaction: *mut *mut c_void,
    out_deleted_rows: *mut i64,
) -> i32 {
    ffi_guard!({
        outcome::finish(delete_transaction_with_storage_options_inner(
            DeleteTransactionWithStorageOptionsArgs {
                path,
                option_keys,
                option_values,
                options_len,
                filter_ir,
                filter_ir_len,
                session,
                out_transaction,
                out_deleted_rows,
            },
        ))
    })
}

struct DeleteTransactionWithStorageOptionsArgs {
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    session: *mut c_void,
    out_transaction: *mut *mut c_void,
    out_deleted_rows: *mut i64,
}

fn open_delete_target(
    path: &str,
    storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
) -> FfiResult<Arc<Dataset>> {
    open_dataset(path, storage_options, session, ErrorCode::DatasetDelete).map(Arc::new)
}

unsafe fn delete_predicate(
    filter_ir: *const u8,
    filter_ir_len: usize,
) -> FfiResult<(Expr, String)> {
    let filter = unsafe {
        parse_optional_filter_ir(
            filter_ir,
            filter_ir_len,
            ErrorCode::DatasetDelete,
            "delete filter_ir",
        )?
    };
    let predicate_expr =
        filter.unwrap_or_else(|| Expr::Literal(ScalarValue::Boolean(Some(true)), None));
    let predicate = expr_to_sql(&predicate_expr)
        .map_err(|err| FfiError::new(ErrorCode::DatasetDelete, format!("predicate sql: {err}")))?
        .to_string();
    Ok((predicate_expr, predicate))
}

#[allow(
    clippy::needless_pass_by_value,
    reason = "the args struct is a by-value FFI argument bundle assembled at the extern\"C\" \
              boundary; handing it over by value keeps the error path allocation-free"
)]
fn delete_transaction_with_storage_options_inner(
    args: DeleteTransactionWithStorageOptionsArgs,
) -> FfiResult<FfiValue<i32>> {
    let DeleteTransactionWithStorageOptionsArgs {
        path,
        option_keys,
        option_values,
        options_len,
        filter_ir,
        filter_ir_len,
        session,
        out_transaction,
        out_deleted_rows,
    } = args;
    outcome::reset::<i64>(out_deleted_rows, "out_deleted_rows")?;
    outcome::require_out::<*mut c_void>(out_transaction, "out_transaction")?;

    let path_str = unsafe { cstr_to_str(path, "path")? };
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let internal = dataset_internal_options(&storage_options)?;

    let (predicate_expr, predicate) = unsafe { delete_predicate(filter_ir, filter_ir_len)? };
    let has_filter = filter_ir_len != 0;
    let session = unsafe { optional_session_handle(session)? };

    let mut dataset = open_delete_target(path_str, storage_options.clone(), session.clone())?;
    match mem_wal_dml::table_mode(dataset.as_ref(), ErrorCode::DatasetDelete, "delete")? {
        mem_wal_dml::MemWalTableMode::PrimaryKey => {
            let predicate = has_filter.then(|| predicate_expr.clone());
            let pending = mem_wal_dml::delete_transaction(
                &dataset,
                path_str,
                storage_options,
                predicate,
                ErrorCode::DatasetDelete,
                "delete",
                internal.visibility,
            )?;
            return finish_pending_delete(pending, out_transaction, out_deleted_rows);
        }
        mem_wal_dml::MemWalTableMode::AppendOnly => {
            mem_wal_dml::compact_to_base(
                Arc::clone(&dataset),
                ErrorCode::DatasetDelete,
                "delete",
                internal.visibility,
            )?;
            let mut latest_options = storage_options;
            latest_options.remove(LANCE_INTERNAL_VERSION_KEY);
            dataset = open_delete_target(path_str, latest_options, session)?;
        }
        mem_wal_dml::MemWalTableMode::Disabled => {}
    }

    let (maybe_txn, deleted_rows) =
        delete_transaction(dataset.as_ref(), predicate_expr, predicate)?;
    write_out(
        out_deleted_rows,
        deleted_rows,
        "out_deleted_rows",
        NullOut::Rejects,
    )?;

    let (outcome, transaction) = outcome::handle_out(maybe_txn).into_parts();
    write_out(
        out_transaction,
        transaction,
        "out_transaction",
        NullOut::Rejects,
    )?;

    Ok(FfiValue::from_parts(outcome, outcome.code()))
}

fn finish_pending_delete(
    pending: Option<mem_wal_dml::PendingDelete>,
    out_transaction: *mut *mut c_void,
    out_deleted_rows: *mut i64,
) -> FfiResult<FfiValue<i32>> {
    let Some(pending) = pending else {
        write_out(
            out_deleted_rows,
            0_i64,
            "out_deleted_rows",
            NullOut::Rejects,
        )?;
        write_out(
            out_transaction,
            ptr::null_mut(),
            "out_transaction",
            NullOut::Rejects,
        )?;
        let outcome = outcome::FfiOutcome::Empty;
        return Ok(FfiValue::from_parts(outcome, outcome.code()));
    };
    write_out(
        out_deleted_rows,
        pending.deleted_rows,
        "out_deleted_rows",
        NullOut::Rejects,
    )?;
    if let Err(err) = write_out(
        out_transaction,
        pending.transaction,
        "out_transaction",
        NullOut::Rejects,
    ) {
        super::mem_wal_txn::free_pending(pending.transaction);
        return Err(err);
    }
    let outcome = outcome::FfiOutcome::Done;
    Ok(FfiValue::from_parts(outcome, outcome.code()))
}

fn delete_transaction(
    dataset: &Dataset,
    predicate_expr: Expr,
    predicate: String,
) -> FfiResult<(Option<Transaction>, i64)> {
    let result = runtime::block_on(async {
        let mut scanner = dataset.scan();
        scanner
            .with_row_id()
            .project(&[lance_core::ROW_ID])
            .map_err(|e| e.to_string())?;
        scanner.filter_expr(predicate_expr);

        let Some(filter_expr) = scanner.get_expr_filter().map_err(|e| e.to_string())? else {
            return Ok::<_, String>((None, 0_i64));
        };

        if matches!(
            filter_expr,
            Expr::Literal(ScalarValue::Boolean(Some(false)), _)
        ) {
            return Ok::<_, String>((None, 0_i64));
        }

        let (updated_fragments, deleted_fragment_ids, deleted_rows) = if matches!(
            filter_expr,
            Expr::Literal(ScalarValue::Boolean(Some(true)), _)
        ) {
            let deleted_fragment_ids = dataset
                .get_fragments()
                .iter()
                .map(|f| f.id() as u64)
                .collect::<Vec<_>>();
            let deleted_rows = dataset.count_rows(None).await.map_err(|e| e.to_string())?;
            let deleted_rows = i64::try_from(deleted_rows)
                .map_err(|_| "deleted row count overflow".to_string())?;
            (Vec::new(), deleted_fragment_ids, deleted_rows)
        } else {
            let stable_row_ids = dataset.manifest.uses_stable_row_ids();
            let mut captured_row_ids = CapturedRowIds::new(stable_row_ids);

            let stream: SendableRecordBatchStream = scanner
                .try_into_stream()
                .await
                .map_err(|e| e.to_string())?
                .into();

            futures::pin_mut!(stream);
            while let Some(batch) = stream.try_next().await.map_err(|e| e.to_string())? {
                let row_ids = batch
                    .column_by_name(lance_core::ROW_ID)
                    .ok_or_else(|| "missing _rowid column".to_string())?
                    .as_primitive::<UInt64Type>()
                    .values();
                captured_row_ids
                    .capture(row_ids)
                    .map_err(|e| e.to_string())?;
            }

            let deleted_rows = captured_row_ids.len();
            let deleted_rows_i64 = i64::try_from(deleted_rows)
                .map_err(|_| "deleted row count overflow".to_string())?;

            let row_id_set = captured_row_ids.row_id_set();
            let row_addrs = resolve_row_addrs(dataset, &row_id_set).await?;

            let (fragments, deleted_ids) = apply_deletions(dataset, &row_addrs).await?;
            (fragments, deleted_ids, deleted_rows_i64)
        };

        if updated_fragments.is_empty() && deleted_fragment_ids.is_empty() {
            return Ok::<_, String>((None, deleted_rows));
        }

        let operation = Operation::Delete {
            updated_fragments,
            deleted_fragment_ids,
            predicate,
        };
        let txn = Transaction::new(dataset.manifest.version, operation, None);
        Ok::<_, String>((Some(txn), deleted_rows))
    });
    match result {
        Ok(Ok(v)) => Ok(v),
        Ok(Err(message)) => Err(FfiError::new(ErrorCode::DatasetDelete, message)),
        Err(err) => Err(runtime_failure_for(ErrorCode::DatasetDelete, err)),
    }
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;
    use std::sync::Arc;

    use arrow_schema::{DataType, Field as ArrowField, Fields};
    use lance_core::datatypes::Field;

    use super::{
        lance_close_dataset, lance_dataset_version,
        lance_open_dataset_at_version_with_storage_options_and_session, top_level_field_bytes,
    };

    fn field(name: &str, id: i32, data_type: DataType, children: Vec<Field>) -> Field {
        let mut field = Field::new_arrow(name, data_type, true).expect("well-formed field");
        field.id = id;
        field.children = children;
        field
    }

    fn struct_type() -> DataType {
        DataType::Struct(Fields::empty())
    }

    #[test]
    fn struct_and_list_columns_sum_their_descendants() {
        let fields = vec![
            field("id", 0, DataType::Int64, vec![]),
            field(
                "meta",
                1,
                struct_type(),
                vec![
                    field("a", 2, DataType::Int64, vec![]),
                    field("b", 3, DataType::Utf8, vec![]),
                ],
            ),
            field(
                "tags",
                4,
                DataType::List(Arc::new(ArrowField::new("item", DataType::Utf8, true))),
                vec![field("item", 5, DataType::Utf8, vec![])],
            ),
        ];
        let bytes = HashMap::from([(0, 10), (1, 100), (2, 200), (3, 300), (4, 400), (5, 50)]);

        assert_eq!(
            top_level_field_bytes(&fields, &bytes),
            vec![
                ("id".to_string(), 10),
                ("meta".to_string(), 600),
                ("tags".to_string(), 450),
            ]
        );
    }

    #[test]
    fn nested_field_sharing_a_top_level_name_stays_a_separate_entry() {
        let fields = vec![
            field("id", 0, DataType::Int64, vec![]),
            field(
                "meta",
                1,
                struct_type(),
                vec![field("id", 2, DataType::Int64, vec![])],
            ),
        ];
        let bytes = HashMap::from([(0, 10), (1, 100), (2, 500)]);

        let exported = top_level_field_bytes(&fields, &bytes);
        assert_eq!(
            exported,
            vec![("id".to_string(), 10), ("meta".to_string(), 600)]
        );
        assert_eq!(exported.iter().filter(|(name, _)| name == "id").count(), 1);
    }

    #[test]
    fn a_top_level_field_without_stats_is_not_exported() {
        let fields = vec![
            field("id", 0, DataType::Int64, vec![]),
            field("extra", 1, DataType::Int64, vec![]),
        ];
        let bytes = HashMap::from([(0, 10)]);

        assert_eq!(
            top_level_field_bytes(&fields, &bytes),
            vec![("id".to_string(), 10)]
        );
    }

    #[test]
    fn open_dataset_at_a_version_reads_that_version() {
        let (dir, handle) =
            crate::ffi::test_support::write_numbered_rows_dataset("open-at-version", 2, false);
        let version = unsafe { lance_dataset_version(handle) };
        unsafe { lance_close_dataset(handle) };

        let path = std::ffi::CString::new(dir.to_string_lossy().as_bytes()).unwrap();
        let opened = unsafe {
            lance_open_dataset_at_version_with_storage_options_and_session(
                path.as_ptr(),
                u64::try_from(version).unwrap(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                std::ptr::null_mut(),
            )
        };
        assert!(!opened.is_null());
        assert_eq!(unsafe { lance_dataset_version(opened) }, version);
        unsafe { lance_close_dataset(opened) };

        let missing = unsafe {
            lance_open_dataset_at_version_with_storage_options_and_session(
                path.as_ptr(),
                u64::try_from(version + 99).unwrap(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                std::ptr::null_mut(),
            )
        };
        assert!(missing.is_null());
        let _ = std::fs::remove_dir_all(dir);
    }
}

#[test]
fn restore_dataset_version_rejects_null_path() {
    let rc = unsafe {
        lance_dataset_restore_version(
            std::ptr::null(),
            std::ptr::null(),
            std::ptr::null(),
            0,
            std::ptr::null_mut(),
            1,
        )
    };
    assert_eq!(rc, -1);
}
