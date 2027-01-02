use std::collections::HashMap;
use std::ffi::{c_char, c_void};
use std::sync::Arc;

use arrow::datatypes::DataType;
use arrow_array::{make_array, RecordBatch, StructArray};
use futures::StreamExt;
use lance::dataset::transaction::{Operation, Transaction, UpdateMode};
use lance::dataset::{WriteMode, WriteParams};
use roaring::RoaringTreemap;

use crate::error::ErrorCode;
use crate::runtime;

use super::outcome::{self, FfiValue};
use super::output::to_c_status;
use super::update::{append_uncommitted, apply_deletions, resolve_row_addrs};
use super::util::{
    cstr_to_str, logical_arrow_schema, merge_handle as merge_handle_ref, merge_handle_mut,
    object_store_params, open_dataset, optional_session_handle, parse_storage_options,
    parse_write_limits, release_handle, runtime_failure_for, slice_from_ptr, take_arrow_array,
    take_handle, write_out, FfiError, FfiResult, NullOut,
};

pub(super) struct MergeHandle {
    input_schema: Arc<arrow_schema::Schema>,
    data_type: DataType,
    path: String,
    session: Option<Arc<lance::session::Session>>,
    storage_options: HashMap<String, String>,
    max_rows_per_file: usize,
    max_rows_per_group: usize,
    max_bytes_per_file: usize,
    delete_row_ids: RoaringTreemap,
    insert_batches: Vec<RecordBatch>,
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_begin_with_storage_options(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    session: *mut c_void,
    out_merge_handle: *mut *mut c_void,
) -> i32 {
    ffi_guard!({
        to_c_status(merge_begin_with_storage_options_inner(
            MergeBeginWithStorageOptionsArgs {
                path,
                option_keys,
                option_values,
                options_len,
                max_rows_per_file,
                max_rows_per_group,
                max_bytes_per_file,
                session,
                out_merge_handle,
            },
        ))
    })
}

#[derive(Clone, Copy)]
struct MergeBeginWithStorageOptionsArgs {
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    session: *mut c_void,
    out_merge_handle: *mut *mut c_void,
}

fn merge_begin_with_storage_options_inner(args: MergeBeginWithStorageOptionsArgs) -> FfiResult<()> {
    let MergeBeginWithStorageOptionsArgs {
        path,
        option_keys,
        option_values,
        options_len,
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        session,
        out_merge_handle,
    } = args;
    outcome::require_out::<*mut c_void>(out_merge_handle, "out_merge_handle")?;

    let path = unsafe { cstr_to_str(path, "path")? }.to_string();

    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };

    let (max_rows_per_file, max_rows_per_group, max_bytes_per_file) = parse_write_limits(
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        ErrorCode::InvalidArgument,
    )?;
    let session = unsafe { optional_session_handle(session)? };

    let dataset = open_dataset(
        path.as_str(),
        storage_options.clone(),
        session.clone(),
        ErrorCode::DatasetMerge,
    )?;

    let input_schema: Arc<arrow_schema::Schema> =
        Arc::new(logical_arrow_schema(&dataset.schema().into()));

    let data_type = DataType::Struct(input_schema.fields().clone());
    let handle = Box::new(MergeHandle {
        input_schema,
        data_type,
        path,
        session,
        storage_options,
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        delete_row_ids: RoaringTreemap::new(),
        insert_batches: Vec::new(),
    });

    write_out(
        out_merge_handle,
        Box::into_raw(handle).cast::<c_void>(),
        "out_merge_handle",
        NullOut::Rejects,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_add_delete_rowids(
    merge_handle: *mut c_void,
    row_ids: *const u64,
    row_ids_len: usize,
) -> i32 {
    ffi_guard!({
        to_c_status(merge_add_delete_rowids_inner(
            merge_handle,
            row_ids,
            row_ids_len,
        ))
    })
}

fn merge_add_delete_rowids_inner(
    merge_handle: *mut c_void,
    row_ids: *const u64,
    row_ids_len: usize,
) -> FfiResult<()> {
    if row_ids_len > 0 && row_ids.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "row_ids is null with non-zero length",
        ));
    }

    let handle = unsafe { merge_handle_mut(merge_handle)? };
    let ids = if row_ids_len == 0 {
        &[][..]
    } else {
        unsafe { slice_from_ptr(row_ids, row_ids_len, "row_ids")? }
    };

    for row_id in ids {
        handle.delete_row_ids.insert(*row_id);
    }

    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_deleted_rowids_count(
    merge_handle: *mut c_void,
    out_count: *mut u64,
) -> i32 {
    ffi_guard!({ to_c_status(merge_deleted_rowids_count_inner(merge_handle, out_count)) })
}

fn merge_deleted_rowids_count_inner(
    merge_handle: *mut c_void,
    out_count: *mut u64,
) -> FfiResult<()> {
    outcome::reset::<u64>(out_count, "out_count")?;
    let handle = unsafe { merge_handle_ref(merge_handle)? };
    write_out(
        out_count,
        handle.delete_row_ids.len(),
        "out_count",
        NullOut::Rejects,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_add_insert_batch(
    merge_handle: *mut c_void,
    array: *mut c_void,
) -> i32 {
    ffi_guard!({ to_c_status(merge_add_insert_batch_inner(merge_handle, array)) })
}

fn merge_add_insert_batch_inner(merge_handle: *mut c_void, array: *mut c_void) -> FfiResult<()> {
    let handle = unsafe { merge_handle_mut(merge_handle)? };

    let ffi_array = unsafe { take_arrow_array(array, "array")? };

    let array_data =
        unsafe { arrow_array::ffi::from_ffi_and_data_type(ffi_array, handle.data_type.clone()) }
            .map_err(|err| {
                FfiError::new(ErrorCode::DatasetMerge, format!("array import: {err}"))
            })?;

    let array = make_array(array_data);
    let struct_array = array
        .as_any()
        .downcast_ref::<StructArray>()
        .ok_or_else(|| FfiError::new(ErrorCode::DatasetMerge, "array is not a struct"))?;

    let batch = RecordBatch::try_new(handle.input_schema.clone(), struct_array.columns().to_vec())
        .map_err(|err| FfiError::new(ErrorCode::DatasetMerge, format!("record batch: {err}")))?;

    handle.insert_batches.push(batch);
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_finish_uncommitted(
    merge_handle: *mut c_void,
    out_transaction: *mut *mut c_void,
) -> i32 {
    ffi_guard!({
        outcome::status_of(merge_finish_uncommitted_inner(
            merge_handle,
            out_transaction,
        ))
    })
}

fn merge_finish_uncommitted_inner(
    merge_handle: *mut c_void,
    out_transaction: *mut *mut c_void,
) -> FfiResult<FfiValue<*mut c_void>> {
    outcome::require_out::<*mut c_void>(out_transaction, "out_transaction")?;
    let handle = unsafe { take_handle::<MergeHandle>(merge_handle, "merge_handle")? };

    let dataset = Arc::new(open_dataset(
        handle.path.as_str(),
        handle.storage_options.clone(),
        handle.session.clone(),
        ErrorCode::DatasetMerge,
    )?);

    let maybe_txn = match runtime::block_on(async move {
        let new_fragments = if handle.insert_batches.is_empty() {
            Vec::new()
        } else {
            let store_params = object_store_params(handle.storage_options.clone());

            let write_params = WriteParams {
                mode: WriteMode::Append,
                max_rows_per_file: handle.max_rows_per_file,
                max_rows_per_group: handle.max_rows_per_group,
                max_bytes_per_file: handle.max_bytes_per_file,
                session: handle.session.clone(),
                store_params: Some(store_params),
                ..Default::default()
            };

            let batches = futures::stream::iter(handle.insert_batches.into_iter().map(Ok)).boxed();
            append_uncommitted(
                dataset.clone(),
                handle.input_schema.clone(),
                batches,
                &write_params,
            )
            .await?
        };

        let row_addrs = resolve_row_addrs(dataset.as_ref(), &handle.delete_row_ids).await?;

        let (updated_fragments, removed_fragment_ids) =
            apply_deletions(dataset.as_ref(), &row_addrs).await?;

        if new_fragments.is_empty()
            && updated_fragments.is_empty()
            && removed_fragment_ids.is_empty()
        {
            return Ok::<_, String>(None);
        }

        let operation = Operation::Update {
            removed_fragment_ids,
            updated_fragments,
            new_fragments,
            fields_modified: vec![],
            mem_wal_dir_id: None,
            compacted_sstables: Vec::new(),
            fields_for_preserving_frag_bitmap: Vec::new(),
            update_mode: Some(UpdateMode::RewriteRows),
            inserted_rows_filter: None,
            updated_fragment_offsets: None,
        };
        let txn = Transaction::new(dataset.manifest.version, operation, None);

        Ok::<_, String>(Some(txn))
    }) {
        Ok(Ok(txn)) => txn,
        Ok(Err(message)) => return Err(FfiError::new(ErrorCode::DatasetMerge, message)),
        Err(err) => return Err(runtime_failure_for(ErrorCode::DatasetMerge, err)),
    };

    let (outcome, transaction) = outcome::handle_out(maybe_txn).into_parts();
    write_out(
        out_transaction,
        transaction,
        "out_transaction",
        NullOut::Rejects,
    )?;
    Ok(FfiValue::from_parts(outcome, transaction))
}

#[no_mangle]
pub unsafe extern "C" fn lance_merge_abort(merge_handle: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<MergeHandle>(merge_handle);
        }
    });
}
