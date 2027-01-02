use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::sync_channel;
use std::sync::Arc;
use std::sync::Mutex;

use arrow_array::{make_array, Array, RecordBatch, StructArray};
use arrow_schema::{DataType, Schema};
use lance::dataset::mem_wal::DatasetMemWalExt;
use lance::dataset::{CommitBuilder, WriteMode, WriteParams};
use lance::session::Session;

use crate::error::ErrorCode;
use crate::runtime;

use super::mem_wal_txn;
use super::outcome::{self, FfiValue};
use super::output::{to_c_handle, to_c_status};
use super::util::{
    block_on_result, cstr_to_str, dataset_internal_options, object_store_params, open_dataset,
    open_dataset_at_version, optional_session_handle, parse_storage_options, parse_write_limits,
    release_handle, runtime_failure_for, take_arrow_array, take_arrow_schema, take_handle,
    write_out, writer_handle, FfiError, FfiResult, NullOut,
};

use super::vector::{
    build_output_schema, convert_record_batch, infer_vector_dim_from_array,
    is_variable_list_vector_type, normalizes_vectors, unresolved_vector_error,
    validate_list_vector_dim, VectorConversion, MAX_VECTOR_DIM_INFERENCE_BATCHES,
};
use super::write_pipeline::{
    lock_state, spawn_writer_thread, MemWalWriterContext, WriterHandle, WriterKind, WriterResult,
    WriterState,
};

#[no_mangle]
pub unsafe extern "C" fn lance_open_writer_with_storage_options(
    path: *const c_char,
    mode: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    data_storage_version: *const c_char,
    normalize_vectors: bool,
    session: *mut c_void,
    schema: *const c_void,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(open_writer_inner(OpenWriterArgs {
            path,
            mode,
            option_keys,
            option_values,
            options_len,
            max_rows_per_file,
            max_rows_per_group,
            max_bytes_per_file,
            data_storage_version,
            normalize_vectors,
            session,
            schema,
            kind: WriterKind::Committed,
        }))
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_uncommitted_writer_with_storage_options(
    path: *const c_char,
    mode: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    data_storage_version: *const c_char,
    normalize_vectors: bool,
    session: *mut c_void,
    schema: *const c_void,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(open_writer_inner(OpenWriterArgs {
            path,
            mode,
            option_keys,
            option_values,
            options_len,
            max_rows_per_file,
            max_rows_per_group,
            max_bytes_per_file,
            data_storage_version,
            normalize_vectors,
            session,
            schema,
            kind: WriterKind::Uncommitted,
        }))
    })
}

fn parse_data_storage_version_arg(
    data_storage_version: *const c_char,
) -> FfiResult<Option<String>> {
    if data_storage_version.is_null() {
        return Ok(None);
    }

    let raw = unsafe { cstr_to_str(data_storage_version, "data_storage_version")? };
    let token = raw.trim();
    if token.is_empty() {
        return Err(FfiError::new(
            ErrorCode::DatasetWriteOpen,
            "data_storage_version cannot be empty",
        ));
    }

    let lower = token.to_ascii_lowercase();
    let normalized = match lower.as_str() {
        "v2_0" | "v2.0" | "2_0" => "2.0".to_string(),
        "v2_1" | "v2.1" | "2_1" => "2.1".to_string(),
        "v2_2" | "v2.2" | "2_2" => "2.2".to_string(),
        _ => lower,
    };
    Ok(Some(normalized))
}

#[derive(Clone, Copy)]
struct OpenWriterArgs {
    path: *const c_char,
    mode: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    data_storage_version: *const c_char,
    normalize_vectors: bool,
    session: *mut c_void,
    schema: *const c_void,
    kind: WriterKind,
}

fn open_mem_wal_context(
    path: &str,
    write_mode: WriteMode,
    storage_options: &HashMap<String, String>,
    session: Option<Arc<Session>>,
) -> FfiResult<Option<MemWalWriterContext>> {
    if !matches!(write_mode, WriteMode::Append) {
        return Ok(None);
    }
    let Ok(dataset) = open_dataset(
        path,
        storage_options.clone(),
        session.clone(),
        ErrorCode::DatasetWriteOpen,
    ) else {
        return Ok(None);
    };
    let details = block_on_result(
        dataset.mem_wal_index_details(),
        ErrorCode::DatasetWriteOpen,
        "mem_wal writer open",
    )?;
    Ok(details.map(|_| MemWalWriterContext {
        storage_options: storage_options.clone(),
        session,
    }))
}

#[allow(clippy::too_many_lines)]
fn open_writer_inner(args: OpenWriterArgs) -> FfiResult<WriterHandle> {
    let OpenWriterArgs {
        path,
        mode,
        option_keys,
        option_values,
        options_len,
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        data_storage_version,
        normalize_vectors,
        session,
        schema,
        kind,
    } = args;
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let mode = unsafe { cstr_to_str(mode, "mode")? };

    let ffi_schema = unsafe { take_arrow_schema(schema.cast_mut(), "schema")? };

    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let internal = dataset_internal_options(&storage_options)?;

    let schema = Schema::try_from(&*ffi_schema).map_err(|err| {
        FfiError::new(ErrorCode::DatasetWriteOpen, format!("schema import: {err}"))
    })?;
    let data_type = DataType::Struct(schema.fields().clone());

    let write_mode = WriteMode::try_from(mode).map_err(|err| {
        FfiError::new(
            ErrorCode::DatasetWriteOpen,
            format!("invalid write mode '{mode}': {err}"),
        )
    })?;

    let (max_rows_per_file, max_rows_per_group, max_bytes_per_file) = parse_write_limits(
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        ErrorCode::DatasetWriteOpen,
    )?;
    let data_storage_version = parse_data_storage_version_arg(data_storage_version)?
        .map(|value| {
            value.parse().map_err(|err| {
                FfiError::new(
                    ErrorCode::DatasetWriteOpen,
                    format!("invalid data_storage_version '{value}': {err}"),
                )
            })
        })
        .transpose()?;
    let session = unsafe { optional_session_handle(session)? };

    let cached_mem_wal = if matches!(write_mode, WriteMode::Append) {
        super::mem_wal::mem_wal_writer::cached_writer_dataset(&path, schema.as_ref())
    } else {
        None
    };
    let mem_wal = if cached_mem_wal.is_some() {
        Some(MemWalWriterContext {
            storage_options: storage_options.clone(),
            session: session.clone(),
        })
    } else {
        open_mem_wal_context(&path, write_mode, &storage_options, session.clone())?
    };

    let base_dataset = if mem_wal.is_some() {
        None
    } else {
        match internal.version {
            Some(version) => Some(Arc::new(open_dataset_at_version(
                &path,
                storage_options.clone(),
                session.clone(),
                ErrorCode::DatasetWriteOpen,
                Some(version),
            )?)),
            None => None,
        }
    };

    let store_params = object_store_params(storage_options);

    let params = WriteParams {
        mode: write_mode,
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        data_storage_version,
        session,
        store_params: Some(store_params),
        ..Default::default()
    };
    let mut vector_candidates = Vec::<VectorConversion>::new();
    if normalizes_vectors(normalize_vectors, write_mode) {
        for (idx, field) in schema.fields().iter().enumerate() {
            if let Some((list_kind, element_type)) = is_variable_list_vector_type(field.data_type())
            {
                vector_candidates.push(VectorConversion {
                    col_idx: idx,
                    dim: 0,
                    list_kind,
                    element_type,
                });
            }
        }
    }

    Ok(WriterHandle {
        input_schema: Arc::new(schema),
        data_type,
        state: Mutex::new(WriterState {
            kind,
            path,
            params,
            mem_wal,
            base_dataset,
            vector_candidates,
            buffered_batches: Vec::new(),
            output_schema: None,
            output_sender: None,
            output_join: None,
        }),
        batches_sent: AtomicU64::new(0),
        abort: Arc::new(AtomicBool::new(false)),
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_writer_write_batch(writer: *mut c_void, array: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(writer_write_batch_inner(writer, array)) })
}

#[allow(
    clippy::too_many_lines,
    reason = "one FFI entry point that imports the arrow array, runs the deferred vector-dim \
              inference over the buffered batches and hands the batch to the writer thread; the \
              whole body runs under the single state lock, so splitting it would mean re-acquiring \
              and re-checking that lock at every step"
)]
#[allow(
    clippy::significant_drop_tightening,
    reason = "the guard must span the whole section so a second writer cannot observe a \
              half-written batch state; dropping it early would publish a partially updated \
              sender/buffer pairing"
)]
fn writer_write_batch_inner(writer: *mut c_void, array: *mut c_void) -> FfiResult<()> {
    let handle = unsafe { writer_handle(writer)? };

    let ffi_array = unsafe { take_arrow_array(array, "array")? };

    let array_data =
        unsafe { arrow_array::ffi::from_ffi_and_data_type(ffi_array, handle.data_type.clone()) }
            .map_err(|err| {
                FfiError::new(ErrorCode::DatasetWriteBatch, format!("array import: {err}"))
            })?;
    let array = make_array(array_data);
    let struct_array = array
        .as_any()
        .downcast_ref::<StructArray>()
        .ok_or_else(|| FfiError::new(ErrorCode::DatasetWriteBatch, "array is not a struct"))?;

    let input_batch =
        RecordBatch::try_new(handle.input_schema.clone(), struct_array.columns().to_vec())
            .map_err(|err| {
                FfiError::new(ErrorCode::DatasetWriteBatch, format!("record batch: {err}"))
            })?;

    let (sender, to_send) = {
        let mut guard = lock_state(&handle.state);

        if guard.output_sender.is_none() {
            if guard.buffered_batches.len() >= MAX_VECTOR_DIM_INFERENCE_BATCHES {
                if let Some(err) = unresolved_vector_error(
                    &handle.input_schema,
                    &guard.vector_candidates,
                    guard.buffered_batches.len(),
                    ErrorCode::DatasetWriteBatch,
                ) {
                    return Err(err);
                }
            }
            guard.buffered_batches.push(input_batch);

            if !guard.vector_candidates.is_empty() {
                let batches = guard.buffered_batches.clone();
                for cand in &mut guard.vector_candidates {
                    if cand.dim != 0 {
                        continue;
                    }
                    for batch in &batches {
                        let arr = batch.column(cand.col_idx).as_ref();
                        match infer_vector_dim_from_array(arr, cand.list_kind) {
                            Some(Ok(dim)) => {
                                cand.dim = dim;
                                break;
                            }
                            Some(Err(e)) => {
                                return Err(FfiError::new(ErrorCode::DatasetWriteBatch, e));
                            }
                            None => {}
                        }
                    }
                }

                let batches = guard.buffered_batches.clone();
                for cand in &guard.vector_candidates {
                    if cand.dim == 0 {
                        continue;
                    }
                    for batch in &batches {
                        let arr = batch.column(cand.col_idx).as_ref();
                        if let Err(e) = validate_list_vector_dim(arr, cand.list_kind, cand.dim) {
                            return Err(FfiError::new(ErrorCode::DatasetWriteBatch, e));
                        }
                    }
                }
            }

            let can_start = guard.vector_candidates.iter().all(|c| c.dim != 0);
            if can_start {
                let conversions: Vec<VectorConversion> = guard.vector_candidates.clone();

                let output_schema = build_output_schema(&handle.input_schema, &conversions)
                    .map_err(|e| FfiError::new(ErrorCode::DatasetWriteBatch, e))?;
                let (sender, receiver) = sync_channel::<RecordBatch>(2);
                let join = spawn_writer_thread(
                    guard.kind,
                    guard.mem_wal.clone(),
                    guard.base_dataset.clone(),
                    guard.path.clone(),
                    guard.params.clone(),
                    output_schema.clone(),
                    receiver,
                    handle.abort.clone(),
                );

                let buffered = std::mem::take(&mut guard.buffered_batches);
                let mut out_batches = Vec::with_capacity(buffered.len());
                for b in &buffered {
                    let out = convert_record_batch(b, &output_schema, &conversions)
                        .map_err(|e| FfiError::new(ErrorCode::DatasetWriteBatch, e))?;
                    out_batches.push(out);
                }

                guard.output_schema = Some(output_schema);
                guard.output_sender = Some(sender.clone());
                guard.output_join = Some(join);
                (Some(sender), out_batches)
            } else {
                (None, Vec::new())
            }
        } else {
            let sender = guard.output_sender.clone();
            let schema = guard
                .output_schema
                .as_ref()
                .ok_or_else(|| {
                    FfiError::new(ErrorCode::DatasetWriteBatch, "writer is not initialized")
                })?
                .clone();
            let conversions: Vec<VectorConversion> = guard.vector_candidates.clone();
            let out = convert_record_batch(&input_batch, &schema, &conversions)
                .map_err(|e| FfiError::new(ErrorCode::DatasetWriteBatch, e))?;
            (sender, vec![out])
        }
    };

    if let Some(sender) = sender {
        for batch in to_send {
            sender.send(batch).map_err(|_| {
                FfiError::new(
                    ErrorCode::DatasetWriteBatch,
                    "writer background task exited",
                )
            })?;
        }
    }

    handle.batches_sent.fetch_add(1, Ordering::Relaxed);

    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_writer_finish(writer: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(writer_finish_inner(writer)) })
}

#[no_mangle]
pub unsafe extern "C" fn lance_writer_finish_uncommitted(
    writer: *mut c_void,
    out_transaction: *mut *mut c_void,
) -> i32 {
    ffi_guard!({ outcome::status_of(writer_finish_uncommitted_inner(writer, out_transaction,)) })
}

#[allow(
    clippy::significant_drop_tightening,
    reason = "the guard must span the whole section so a second writer cannot observe a \
              half-written batch state; finish builds the output schema and drains the buffered \
              batches under the same lock"
)]
fn finish_writer(
    writer: *mut c_void,
    kind: WriterKind,
    code: ErrorCode,
) -> FfiResult<WriterResult> {
    let handle = unsafe { take_handle::<WriterHandle>(writer, "writer")? };
    let actual_kind = lock_state(&handle.state).kind;
    if actual_kind != kind {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "writer kind does not match the finish entry",
        ));
    }
    let (sender, join, to_send) = {
        let mut guard = lock_state(&handle.state);
        if guard.output_sender.is_none() {
            let schema_only = guard.buffered_batches.is_empty();
            if !schema_only {
                if let Some(err) = unresolved_vector_error(
                    &handle.input_schema,
                    &guard.vector_candidates,
                    guard.buffered_batches.len(),
                    code,
                ) {
                    return Err(err);
                }
            }
            let conversions: Vec<VectorConversion> = if schema_only {
                Vec::new()
            } else {
                guard.vector_candidates.clone()
            };
            let output_schema = build_output_schema(&handle.input_schema, &conversions)
                .map_err(|e| FfiError::new(code, e))?;
            let (sender, receiver) = sync_channel::<RecordBatch>(2);
            let join = spawn_writer_thread(
                guard.kind,
                guard.mem_wal.clone(),
                guard.base_dataset.clone(),
                guard.path.clone(),
                guard.params.clone(),
                output_schema.clone(),
                receiver,
                handle.abort.clone(),
            );
            let buffered = std::mem::take(&mut guard.buffered_batches);
            let mut out_batches = Vec::with_capacity(buffered.len() + 1);
            for b in &buffered {
                let out = convert_record_batch(b, &output_schema, &conversions)
                    .map_err(|e| FfiError::new(code, e))?;
                out_batches.push(out);
            }
            if handle.batches_sent.load(Ordering::Acquire) == 0 && guard.mem_wal.is_none() {
                out_batches.push(RecordBatch::new_empty(output_schema.clone()));
            }
            guard.output_schema = Some(output_schema);
            guard.output_sender = Some(sender);
            guard.output_join = Some(join);
            guard.buffered_batches = out_batches;
        }

        let sender = guard
            .output_sender
            .clone()
            .ok_or_else(|| FfiError::new(code, "writer is not initialized"))?;
        let join = guard
            .output_join
            .take()
            .ok_or_else(|| FfiError::new(code, "writer is already finished"))?;
        let to_send = std::mem::take(&mut guard.buffered_batches);
        guard.output_sender = None;
        (sender, join, to_send)
    };

    for b in to_send {
        sender
            .send(b)
            .map_err(|_| FfiError::new(code, "writer background task exited"))?;
    }
    drop(sender);

    match join.join() {
        Ok(Ok(result)) => Ok(result),
        Ok(Err(message)) => Err(FfiError::new(code, message)),
        Err(_) => Err(FfiError::new(code, "writer thread panicked")),
    }
}

fn writer_finish_inner(writer: *mut c_void) -> FfiResult<()> {
    if writer.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "writer is null"));
    }
    match finish_writer(writer, WriterKind::Committed, ErrorCode::DatasetWriteFinish)? {
        WriterResult::Committed => Ok(()),
        WriterResult::Uncommitted(_) => Err(FfiError::new(
            ErrorCode::DatasetWriteFinish,
            "writer returned an uncommitted transaction",
        )),
        WriterResult::MemWalPending(_) => Err(FfiError::new(
            ErrorCode::DatasetWriteFinish,
            "writer returned a pending MemWAL transaction",
        )),
    }
}

fn writer_finish_uncommitted_inner(
    writer: *mut c_void,
    out_transaction: *mut *mut c_void,
) -> FfiResult<FfiValue<*mut c_void>> {
    outcome::reset::<*mut c_void>(out_transaction, "out_transaction")?;
    if writer.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "writer is null"));
    }
    if out_transaction.is_null() {
        let _ = unsafe { take_handle::<WriterHandle>(writer, "writer") };
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "out_transaction is null",
        ));
    }
    match finish_writer(
        writer,
        WriterKind::Uncommitted,
        ErrorCode::DatasetWriteFinishUncommitted,
    )? {
        WriterResult::Uncommitted(txn) => {
            let transaction = Box::into_raw(txn).cast::<c_void>();
            write_out(
                out_transaction,
                transaction,
                "out_transaction",
                NullOut::Rejects,
            )?;
            Ok(outcome::done(transaction))
        }
        WriterResult::MemWalPending(pending) => {
            let transaction = mem_wal_txn::register_pending(pending);
            if let Err(err) = write_out(
                out_transaction,
                transaction,
                "out_transaction",
                NullOut::Rejects,
            ) {
                mem_wal_txn::free_pending(transaction);
                return Err(err);
            }
            Ok(outcome::done(transaction))
        }
        WriterResult::Committed => Err(FfiError::new(
            ErrorCode::DatasetWriteFinishUncommitted,
            "writer did not return an uncommitted transaction",
        )),
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_close_writer(writer: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<WriterHandle>(writer);
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_commit_transaction_with_storage_options(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    transaction: *mut c_void,
) -> i32 {
    ffi_guard!({
        to_c_status(commit_transaction_with_txid_inner(
            path,
            option_keys,
            option_values,
            options_len,
            session,
            transaction,
            None,
            std::ptr::null_mut(),
        ))
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_commit_transaction_with_storage_options_txid(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    transaction: *mut c_void,
    txid: *const c_char,
    out_ranges_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        if !out_ranges_json.is_null() {
            unsafe {
                std::ptr::write_unaligned(out_ranges_json, std::ptr::null_mut());
            }
        }
        let txid = if txid.is_null() {
            Ok(None)
        } else {
            unsafe { cstr_to_str(txid, "txid") }.map(Some)
        };
        match txid {
            Ok(txid) => to_c_status(commit_transaction_with_txid_inner(
                path,
                option_keys,
                option_values,
                options_len,
                session,
                transaction,
                txid,
                out_ranges_json,
            )),
            Err(err) => to_c_status(Err(err)),
        }
    })
}

#[allow(clippy::too_many_arguments)]
fn commit_transaction_with_txid_inner(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    transaction: *mut c_void,
    txid: Option<&str>,
    out_ranges_json: *mut *mut c_char,
) -> FfiResult<()> {
    if mem_wal_txn::is_pending(transaction) {
        let ranges = mem_wal_txn::commit_pending(
            path,
            option_keys,
            option_values,
            options_len,
            session,
            transaction,
            txid,
            !out_ranges_json.is_null(),
        )?;
        if !out_ranges_json.is_null() {
            let text = CString::new(ranges).map_err(|_| {
                FfiError::new(
                    ErrorCode::DatasetCommitTransaction,
                    "mem_wal ranges contain an interior nul byte",
                )
            })?;
            unsafe {
                std::ptr::write_unaligned(out_ranges_json, text.into_raw());
            }
        }
        return Ok(());
    }
    let txn = unsafe {
        take_handle::<lance::dataset::transaction::Transaction>(transaction, "transaction")?
    };

    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };

    let store_params = object_store_params(storage_options);
    let session = unsafe { optional_session_handle(session)? };

    let mut builder = CommitBuilder::new(path.as_str()).with_store_params(store_params);
    if let Some(session) = session {
        builder = builder.with_session(session);
    }
    let fut = builder.execute(*txn);
    match runtime::block_on(fut) {
        Ok(Ok(_)) => Ok(()),
        Ok(Err(err)) => Err(FfiError::new(
            ErrorCode::DatasetCommitTransaction,
            err.to_string(),
        )),
        Err(err) => Err(runtime_failure_for(
            ErrorCode::DatasetCommitTransaction,
            err,
        )),
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_transaction(transaction: *mut c_void) {
    ffi_guard!({
        if !mem_wal_txn::free_pending(transaction) {
            unsafe {
                release_handle::<lance::dataset::transaction::Transaction>(transaction);
            }
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_transaction_is_mem_wal_pending(transaction: *mut c_void) -> i32 {
    ffi_guard!({ i32::from(!transaction.is_null() && mem_wal_txn::is_pending(transaction)) })
}

#[no_mangle]
pub unsafe extern "C" fn lance_transaction_read_version(transaction: *mut c_void) -> i64 {
    ffi_guard!({
        if transaction.is_null() || mem_wal_txn::is_pending(transaction) {
            return 0;
        }
        let txn = unsafe { &*(transaction as *const lance::dataset::transaction::Transaction) };
        i64::try_from(txn.read_version).unwrap_or(0)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow::array::{ArrayRef, BinaryArray};
    use arrow::ffi::FFI_ArrowArray;
    use arrow_array::builder::{Float64Builder, ListBuilder};
    use arrow_schema::{ffi::FFI_ArrowSchema, Field};
    use lance::dataset::transaction::{Operation, Transaction};
    use lance::dataset::Dataset;
    use std::collections::HashMap;
    use std::ffi::CString;
    use std::ptr;

    use super::super::test_support::{take_last_error, temp_dir};

    #[test]
    fn an_extension_type_keeps_its_field_metadata() {
        let mut field = Field::new("j", DataType::Binary, true);
        let mut metadata = std::collections::HashMap::new();
        metadata.insert("ARROW:extension:name".to_string(), "arrow.json".to_string());
        field.set_metadata(metadata);
        let schema = Arc::new(Schema::new(vec![field]));
        let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();

        let dir = temp_dir("hyleon-ffi-extension");
        std::fs::create_dir_all(&dir).unwrap();
        let path = CString::new(dir.join("ext.lance").to_str().unwrap()).unwrap();
        let mode = CString::new("create").unwrap();
        let writer = unsafe {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };
        assert!(!writer.is_null());

        let values: BinaryArray = vec![Some(b"{\"a\":1}".as_ref())].into_iter().collect();
        let batch = RecordBatch::try_new(schema, vec![Arc::new(values)]).unwrap();
        let struct_array = StructArray::from(batch);
        let array_ref: ArrayRef = Arc::new(struct_array);
        let data = array_ref.to_data();
        let mut ffi_array = FFI_ArrowArray::new(&data);

        let rc = unsafe { lance_writer_write_batch(writer, (&raw mut ffi_array).cast::<c_void>()) };
        if rc != 0 {
            let message = crate::error::lance_last_error_message();
            let text = unsafe { std::ffi::CStr::from_ptr(message) }
                .to_string_lossy()
                .into_owned();
            unsafe { crate::error::lance_free_string(message) };
            panic!("writing a batch with an extension type failed: {text}");
        }
        assert_eq!(unsafe { lance_writer_finish(writer) }, 0);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn malformed_array_is_reported_as_a_runtime_error() {
        let schema = Arc::new(Schema::new(vec![Field::new("v", DataType::Int64, true)]));
        let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();

        let dir = temp_dir("hyleon-ffi-guard");
        std::fs::create_dir_all(&dir).unwrap();
        let path = CString::new(dir.join("t.lance").to_str().unwrap()).unwrap();
        let mode = CString::new("create").unwrap();
        let writer = unsafe {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };
        assert!(!writer.is_null());

        let mut array = FFI_ArrowArray::empty();
        array.length = 1;

        let rc = unsafe { lance_writer_write_batch(writer, (&raw mut array).cast::<c_void>()) };
        assert_eq!(rc, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Runtime as i32
        );
        let message = crate::error::lance_last_error_message();
        assert!(!message.is_null());
        unsafe { crate::error::lance_free_string(message) };

        unsafe { lance_close_writer(writer) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    const VECTOR_COLUMN: &str = "v";

    fn vector_schema() -> Arc<Schema> {
        Arc::new(Schema::new(vec![Field::new(
            VECTOR_COLUMN,
            DataType::List(Arc::new(Field::new_list_field(DataType::Float64, true))),
            true,
        )]))
    }

    fn vector_dataset_dir(tag: &str) -> std::path::PathBuf {
        let dir = temp_dir(&format!("hyleon-ffi-vector-{tag}"));
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn open_vector_writer(schema: &Arc<Schema>, dataset: &std::path::Path) -> *mut c_void {
        let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();
        let path = CString::new(dataset.to_str().unwrap()).unwrap();
        let mode = CString::new("create").unwrap();
        unsafe {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        }
    }

    #[allow(
        clippy::cast_precision_loss,
        reason = "this fixture writes the row index (0..dim) as the float value under test; \
                  dim is a small synthetic vector width far below 2^53, so the conversion is exact"
    )]
    fn value_to_float(value: usize) -> f64 {
        value as f64
    }

    fn write_vector_batch(
        writer: *mut c_void,
        schema: &Arc<Schema>,
        rows: usize,
        dim: usize,
        all_null: bool,
    ) -> i32 {
        let mut builder = ListBuilder::new(Float64Builder::new());
        for _ in 0..rows {
            if all_null {
                builder.append_null();
                continue;
            }
            for value in 0..dim {
                builder.values().append_value(value_to_float(value));
            }
            builder.append(true);
        }
        let column: ArrayRef = Arc::new(builder.finish());
        let batch = RecordBatch::try_new(schema.clone(), vec![column]).unwrap();
        let array: ArrayRef = Arc::new(StructArray::from(batch));
        let data = array.to_data();
        let mut ffi_array = FFI_ArrowArray::new(&data);
        unsafe { lance_writer_write_batch(writer, (&raw mut ffi_array).cast::<c_void>()) }
    }

    #[test]
    fn an_all_null_vector_batch_is_reported_instead_of_written_as_a_variable_list() {
        let dir = vector_dataset_dir("all-null");
        let dataset = dir.join("vectors.lance");
        let schema = vector_schema();
        let writer = open_vector_writer(&schema, &dataset);
        assert!(!writer.is_null());

        assert_eq!(write_vector_batch(writer, &schema, 3, 4, true), 0);
        assert_eq!(unsafe { lance_writer_finish(writer) }, -1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::DatasetWriteFinish as i32, "{message}");
        assert!(message.contains("'v'"), "{message}");
        assert!(message.contains("normalize_vectors"), "{message}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_vector_batch_after_the_inference_window_is_reported() {
        let dir = vector_dataset_dir("window");
        let dataset = dir.join("vectors.lance");
        let schema = vector_schema();
        let writer = open_vector_writer(&schema, &dataset);
        assert!(!writer.is_null());

        for _ in 0..MAX_VECTOR_DIM_INFERENCE_BATCHES {
            assert_eq!(write_vector_batch(writer, &schema, 2, 4, true), 0);
        }
        assert_eq!(write_vector_batch(writer, &schema, 2, 3, false), -1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::DatasetWriteBatch as i32, "{message}");
        assert!(message.contains("'v'"), "{message}");

        assert_eq!(unsafe { lance_writer_finish(writer) }, -1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::DatasetWriteFinish as i32, "{message}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_empty_vector_write_keeps_the_declared_variable_length_list() {
        let dir = vector_dataset_dir("empty");
        let dataset = dir.join("vectors.lance");
        let schema = vector_schema();
        let writer = open_vector_writer(&schema, &dataset);
        assert!(!writer.is_null());

        assert_eq!(unsafe { lance_writer_finish(writer) }, 0);

        let uri = dataset.to_str().unwrap();
        let opened = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
        let field = opened
            .schema()
            .fields
            .iter()
            .find(|field| field.name == VECTOR_COLUMN)
            .unwrap();
        match field.data_type() {
            DataType::List(_) => {}
            other => panic!("expected the declared list column, got {other}"),
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_non_null_vector_batch_is_written_as_a_fixed_size_list() {
        let dir = vector_dataset_dir("fixed");
        let dataset = dir.join("vectors.lance");
        let schema = vector_schema();
        let writer = open_vector_writer(&schema, &dataset);
        assert!(!writer.is_null());

        assert_eq!(write_vector_batch(writer, &schema, 2, 3, false), 0);
        assert_eq!(unsafe { lance_writer_finish(writer) }, 0);

        let uri = dataset.to_str().unwrap();
        let opened = runtime::block_on(Dataset::open(uri)).unwrap().unwrap();
        let field = opened
            .schema()
            .fields
            .iter()
            .find(|field| field.name == VECTOR_COLUMN)
            .unwrap();
        match field.data_type() {
            DataType::FixedSizeList(_, size) => assert_eq!(size, 3),
            other => panic!("expected a fixed size list column, got {other}"),
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    fn commit_probe() -> Arc<HashMap<String, String>> {
        Arc::new(HashMap::from([(
            "hyleon".to_string(),
            "transaction-ownership".to_string(),
        )]))
    }

    fn pending_transaction(properties: &Arc<HashMap<String, String>>) -> *mut c_void {
        let transaction = Transaction {
            read_version: 0,
            uuid: "00000000-0000-0000-0000-000000000258".to_string(),
            operation: Operation::Append {
                fragments: Vec::new(),
            },
            tag: None,
            transaction_properties: Some(properties.clone()),
        };
        Box::into_raw(Box::new(transaction)).cast::<c_void>()
    }

    fn writer_with_abort_probe(abort: &Arc<AtomicBool>) -> *mut c_void {
        let (sender, receiver) = sync_channel::<RecordBatch>(1);
        let join = std::thread::spawn(move || {
            drop(receiver);
            Err("probe".to_string())
        });
        let writer = WriterHandle {
            input_schema: Arc::new(Schema::empty()),
            data_type: DataType::Null,
            state: Mutex::new(WriterState {
                kind: WriterKind::Uncommitted,
                path: String::new(),
                params: WriteParams::default(),
                mem_wal: None,
                base_dataset: None,
                vector_candidates: Vec::new(),
                buffered_batches: Vec::new(),
                output_schema: None,
                output_sender: Some(sender),
                output_join: Some(join),
            }),
            batches_sent: AtomicU64::new(0),
            abort: abort.clone(),
        };
        Box::into_raw(Box::new(writer)).cast::<c_void>()
    }

    #[test]
    fn commit_transaction_rejects_null_handle() {
        let path = CString::new("file:///hyleon-missing-table").unwrap();
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                ptr::null_mut(),
                ptr::null_mut(),
            )
        };

        assert_eq!(rc, -1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("transaction is null"), "{message}");
    }

    #[test]
    fn transaction_read_version_and_mem_wal_status_are_reported() {
        let transaction = Transaction {
            read_version: 7,
            uuid: "00000000-0000-0000-0000-000000000259".to_string(),
            operation: Operation::Append {
                fragments: Vec::new(),
            },
            tag: None,
            transaction_properties: None,
        };
        let pointer = Box::into_raw(Box::new(transaction)).cast::<c_void>();
        assert_eq!(unsafe { lance_transaction_read_version(pointer) }, 7);
        assert_eq!(unsafe { lance_transaction_is_mem_wal_pending(pointer) }, 0);
        unsafe { lance_free_transaction(pointer) };
        assert_eq!(
            unsafe { lance_transaction_read_version(std::ptr::null_mut()) },
            0
        );
        assert_eq!(
            unsafe { lance_transaction_is_mem_wal_pending(std::ptr::null_mut()) },
            0
        );
    }
    #[test]
    fn commit_transaction_with_txid_rejects_null_path() {
        let rc = unsafe {
            lance_commit_transaction_with_storage_options_txid(
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                std::ptr::null(),
                std::ptr::null_mut(),
            )
        };
        assert_eq!(rc, -1);
    }

    #[test]
    fn commit_transaction_rejects_null_path_and_consumes_the_transaction() {
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                ptr::null(),
                ptr::null(),
                ptr::null(),
                0,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("path is null"), "{message}");
    }

    #[test]
    fn commit_transaction_rejects_invalid_utf8_path_and_consumes_the_transaction() {
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let path = CString::new(vec![0xffu8]).unwrap();
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::Utf8 as i32, "{message}");
    }

    #[test]
    fn commit_transaction_rejects_invalid_utf8_storage_option_and_consumes_the_transaction() {
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let path = CString::new("file:///hyleon-missing-table").unwrap();
        let key = CString::new(vec![0xffu8]).unwrap();
        let value = CString::new("value").unwrap();
        let keys = [key.as_ptr()];
        let values = [value.as_ptr()];
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                keys.as_ptr(),
                values.as_ptr(),
                1,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::Utf8 as i32, "{message}");
    }

    #[test]
    fn commit_transaction_rejects_null_storage_option_values_and_consumes_the_transaction() {
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let path = CString::new("file:///hyleon-missing-table").unwrap();
        let key = CString::new("key").unwrap();
        let keys = [key.as_ptr()];
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                keys.as_ptr(),
                ptr::null(),
                1,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(
            message.contains("option_values is null with non-zero length"),
            "{message}"
        );
    }

    #[test]
    fn commit_transaction_rejects_null_storage_option_entry_and_consumes_the_transaction() {
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let path = CString::new("file:///hyleon-missing-table").unwrap();
        let key = CString::new("key").unwrap();
        let keys = [key.as_ptr()];
        let values = [ptr::null()];
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                keys.as_ptr(),
                values.as_ptr(),
                1,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("option_values[0] is null"), "{message}");
    }

    #[test]
    fn commit_transaction_failure_consumes_the_transaction() {
        let dir = temp_dir("hyleon-ffi-commit-missing");
        std::fs::create_dir_all(&dir).unwrap();
        let path = CString::new(dir.join("missing.lance").to_str().unwrap()).unwrap();
        let properties = commit_probe();
        let transaction = pending_transaction(&properties);
        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                ptr::null_mut(),
                transaction,
            )
        };

        assert_eq!(rc, -1);
        assert_eq!(Arc::strong_count(&properties), 1);
        let (code, message) = take_last_error();
        assert_eq!(
            code,
            ErrorCode::DatasetCommitTransaction as i32,
            "{message}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn writer_finish_uncommitted_rejects_null_handle() {
        let mut transaction: *mut c_void = ptr::null_mut();
        let rc = unsafe { lance_writer_finish_uncommitted(ptr::null_mut(), &raw mut transaction) };

        assert_eq!(rc, -1);
        assert!(transaction.is_null());
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("writer is null"), "{message}");
    }

    #[test]
    fn writer_finish_uncommitted_rejects_null_out_transaction_and_consumes_the_writer() {
        let abort = Arc::new(AtomicBool::new(false));
        let writer = writer_with_abort_probe(&abort);
        let rc = unsafe { lance_writer_finish_uncommitted(writer, ptr::null_mut()) };

        assert_eq!(rc, -1);
        assert!(abort.load(Ordering::Acquire));
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("out_transaction is null"), "{message}");
    }

    #[test]
    fn writer_finish_uncommitted_rejects_a_committed_writer_and_consumes_it() {
        let dir = temp_dir("hyleon-ffi-committed");
        std::fs::create_dir_all(&dir).unwrap();
        let dataset = dir.join("rows.lance");
        let schema = Arc::new(Schema::new(vec![Field::new("v", DataType::Int64, true)]));
        let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();
        let path = CString::new(dataset.to_str().unwrap()).unwrap();
        let mode = CString::new("create").unwrap();
        let writer = unsafe {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                mode.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };
        assert!(!writer.is_null());

        let mut transaction: *mut c_void = ptr::null_mut();
        let rc = unsafe { lance_writer_finish_uncommitted(writer, &raw mut transaction) };

        assert_eq!(rc, -1);
        assert!(transaction.is_null());
        assert!(!dataset.exists());
        let (code, message) = take_last_error();
        assert_eq!(code, ErrorCode::InvalidArgument as i32, "{message}");
        assert!(message.contains("kind does not match"), "{message}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_uncommitted_append_commits_through_the_ffi() {
        let dir = temp_dir("hyleon-ffi-commit-ok");
        std::fs::create_dir_all(&dir).unwrap();
        let dataset = dir.join("rows.lance");
        let schema = Arc::new(Schema::new(vec![Field::new("v", DataType::Int64, true)]));
        let ffi_schema = FFI_ArrowSchema::try_from(schema.as_ref()).unwrap();
        let path = CString::new(dataset.to_str().unwrap()).unwrap();
        let create = CString::new("create").unwrap();
        let writer = unsafe {
            lance_open_writer_with_storage_options(
                path.as_ptr(),
                create.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };
        assert!(!writer.is_null());
        assert_eq!(unsafe { lance_writer_finish(writer) }, 0);

        let append = CString::new("append").unwrap();
        let writer = unsafe {
            lance_open_uncommitted_writer_with_storage_options(
                path.as_ptr(),
                append.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                1024 * 1024,
                1024,
                90 * 1024 * 1024 * 1024,
                ptr::null(),
                true,
                ptr::null_mut(),
                (&raw const ffi_schema).cast::<c_void>(),
            )
        };
        assert!(!writer.is_null());
        let mut transaction: *mut c_void = ptr::null_mut();
        assert_eq!(
            unsafe { lance_writer_finish_uncommitted(writer, &raw mut transaction) },
            0
        );
        assert!(!transaction.is_null());

        let rc = unsafe {
            lance_commit_transaction_with_storage_options(
                path.as_ptr(),
                ptr::null(),
                ptr::null(),
                0,
                ptr::null_mut(),
                transaction,
            )
        };
        assert_eq!(rc, 0);

        let opened = runtime::block_on(Dataset::open(dataset.to_str().unwrap()))
            .unwrap()
            .unwrap();
        assert_eq!(opened.version().version, 2);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
