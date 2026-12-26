use std::collections::{BTreeMap, HashMap};
use std::ffi::{c_char, c_void};
use std::sync::{Arc, Mutex};

use arrow_array::cast::AsArray;
use arrow_array::types::UInt64Type;
use arrow_array::RecordBatch;
use datafusion::common::{DFSchema, DataFusionError, Result as DFResult};
use datafusion::execution::context::SessionContext;
use datafusion::logical_expr::ExprSchemable;
use datafusion::physical_plan::stream::RecordBatchStreamAdapter;
use datafusion::physical_plan::SendableRecordBatchStream;
use futures::stream::BoxStream;
use futures::{StreamExt, TryStreamExt};
use lance::dataset::rowids::get_row_id_index;
use lance::dataset::transaction::{Operation, Transaction, UpdateMode};
use lance::dataset::{InsertBuilder, WriteMode, WriteParams};
use lance::deps::datafusion;
use lance_arrow::RecordBatchExt;
use lance_core::ROW_ID;
use lance_table::format::RowIdMeta;
use lance_table::rowids::{rechunk_sequences, write_row_ids, RowIdSequence};
use roaring::RoaringTreemap;

use crate::error::ErrorCode;
use crate::expr_ir::parse_expr_ir;
use crate::filter_ir::parse_filter_ir;
use crate::runtime;

use super::mem_wal_dml;
use super::outcome::{self, FfiValue};
use super::util::{
    canonicalize_lance_field_paths, cstr_to_str, cstr_to_str_at, dataset_internal_options,
    logical_arrow_schema, narrow_fragment_id, object_store_params, open_dataset,
    optional_session_handle, parse_storage_options, parse_write_limits, runtime_failure_for,
    slice_from_ptr, write_out, FfiError, FfiResult, NullOut, LANCE_INTERNAL_VERSION_KEY,
};

const UPDATE_ENTRY: &str = "lance_overwrite_update_transaction_with_irs_and_storage_options";

pub(super) fn collect_subtree_field_ids(field: &lance_core::datatypes::Field, out: &mut Vec<u32>) {
    out.push(field.id.cast_unsigned());
    for child in &field.children {
        collect_subtree_field_ids(child, out);
    }
}

pub(super) fn collect_fields_for_preserving_frag_bitmap(
    schema: &lance_core::datatypes::Schema,
    columns: &[String],
) -> FfiResult<Vec<u32>> {
    let columns = canonicalize_lance_field_paths(schema, columns, "column").map_err(|err| {
        FfiError::new(
            ErrorCode::DatasetUpdateOverwrite,
            format!("{UPDATE_ENTRY}: {}", err.message),
        )
    })?;
    let mut field_ids = Vec::new();
    for column in &columns {
        let field = schema.field(column.as_str()).ok_or_else(|| {
            FfiError::new(
                ErrorCode::DatasetUpdateOverwrite,
                format!("{UPDATE_ENTRY}: column not found in dataset schema: {column}"),
            )
        })?;
        collect_subtree_field_ids(field, &mut field_ids);
    }
    Ok(field_ids)
}

#[no_mangle]
pub unsafe extern "C" fn lance_overwrite_update_transaction_with_irs_and_storage_options(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    predicate_ir: *const u8,
    predicate_ir_len: usize,
    set_columns: *const *const c_char,
    set_expr_irs: *const *const u8,
    set_expr_ir_lens: *const usize,
    set_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    session: *mut c_void,
    out_transaction: *mut *mut c_void,
    out_rows_updated: *mut u64,
) -> i32 {
    ffi_guard!({
        outcome::finish(rewrite_rows_update_transaction_inner(
            &RewriteRowsUpdateTransactionArgs {
                path,
                option_keys,
                option_values,
                options_len,
                predicate_ir,
                predicate_ir_len,
                set_columns,
                set_expr_irs,
                set_expr_ir_lens,
                set_len,
                max_rows_per_file,
                max_rows_per_group,
                max_bytes_per_file,
                session,
                out_transaction,
                out_rows_updated,
            },
        ))
    })
}

#[derive(Debug, Clone)]
pub(super) enum CapturedRowIds {
    AddressStyle(RoaringTreemap),
    SequenceStyle(RowIdSequence),
}

impl CapturedRowIds {
    pub(super) fn new(stable_row_ids: bool) -> Self {
        if stable_row_ids {
            Self::SequenceStyle(RowIdSequence::new())
        } else {
            Self::AddressStyle(RoaringTreemap::new())
        }
    }

    pub(super) fn capture(&mut self, row_ids: &[u64]) -> DFResult<()> {
        match self {
            Self::AddressStyle(addrs) => {
                addrs
                    .append(row_ids.iter().copied())
                    .map_err(|e| DataFusionError::Execution(e.to_string()))?;
            }
            Self::SequenceStyle(sequence) => {
                sequence.extend(row_ids.into());
            }
        }
        Ok(())
    }

    pub(super) fn len(&self) -> u64 {
        match self {
            Self::AddressStyle(addrs) => addrs.len(),
            Self::SequenceStyle(sequence) => sequence.len(),
        }
    }

    pub(super) fn row_id_set(&self) -> RoaringTreemap {
        match self {
            Self::AddressStyle(addrs) => addrs.clone(),
            Self::SequenceStyle(sequence) => sequence.iter().collect(),
        }
    }
}

struct RewriteRowsUpdateTransactionArgs {
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    predicate_ir: *const u8,
    predicate_ir_len: usize,
    set_columns: *const *const c_char,
    set_expr_irs: *const *const u8,
    set_expr_ir_lens: *const usize,
    set_len: usize,
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    session: *mut c_void,
    out_transaction: *mut *mut c_void,
    out_rows_updated: *mut u64,
}

fn parse_update_set_assignments(
    set_cols_slice: &[*const c_char],
    set_expr_ir_ptrs: &[*const u8],
    set_expr_ir_lens: &[usize],
) -> FfiResult<(Vec<String>, Vec<Vec<u8>>)> {
    let mut set_columns_vec = Vec::with_capacity(set_cols_slice.len());
    let mut set_expr_ir_vec = Vec::with_capacity(set_cols_slice.len());
    for (idx, ((&col_ptr, &expr_ir_ptr), &expr_ir_len)) in set_cols_slice
        .iter()
        .zip(set_expr_ir_ptrs.iter())
        .zip(set_expr_ir_lens.iter())
        .enumerate()
    {
        if expr_ir_ptr.is_null() {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!("set_expr_irs[{idx}] is null"),
            ));
        }

        let col = unsafe { cstr_to_str_at(col_ptr, "set_columns", Some(idx))? };
        let expr_ir =
            unsafe { slice_from_ptr(expr_ir_ptr, expr_ir_len, "set_expr_ir_item")? }.to_vec();
        set_columns_vec.push(col.to_string());
        set_expr_ir_vec.push(expr_ir);
    }
    Ok((set_columns_vec, set_expr_ir_vec))
}

#[allow(
    clippy::too_many_lines,
    reason = "one FFI entry point covering argument validation, dataset open, expression \
              compilation and the rewrite transaction; the set-column parsing already lives in \
              parse_update_set_assignments, and the rest shares the dataset handle and write \
              params built partway through, so splitting it would hurt more than help"
)]
fn rewrite_rows_update_transaction_inner(
    args: &RewriteRowsUpdateTransactionArgs,
) -> FfiResult<FfiValue<i32>> {
    let &RewriteRowsUpdateTransactionArgs {
        path,
        option_keys,
        option_values,
        options_len,
        predicate_ir,
        predicate_ir_len,
        set_columns,
        set_expr_irs,
        set_expr_ir_lens,
        set_len,
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        session,
        out_transaction,
        out_rows_updated,
    } = args;
    outcome::require_out::<u64>(out_rows_updated, "out_rows_updated")?;
    outcome::require_out::<*mut c_void>(out_transaction, "out_transaction")?;

    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let predicate_ir = if predicate_ir.is_null() {
        if predicate_ir_len != 0 {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                "predicate_ir is null but predicate_ir_len != 0",
            ));
        }
        None
    } else {
        Some(unsafe { slice_from_ptr(predicate_ir, predicate_ir_len, "predicate_ir")? }.to_vec())
    };

    if set_len == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "set_len must be > 0",
        ));
    }
    if set_columns.is_null() || set_expr_irs.is_null() || set_expr_ir_lens.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "set_columns/set_expr_irs/set_expr_ir_lens is null with non-zero length",
        ));
    }

    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let internal = dataset_internal_options(&storage_options)?;

    let set_cols_slice = unsafe { slice_from_ptr(set_columns, set_len, "set_columns")? };
    let set_expr_ir_ptrs = unsafe { slice_from_ptr(set_expr_irs, set_len, "set_expr_irs")? };
    let set_expr_ir_lens =
        unsafe { slice_from_ptr(set_expr_ir_lens, set_len, "set_expr_ir_lens")? };

    let (set_columns_vec, set_expr_ir_vec) =
        parse_update_set_assignments(set_cols_slice, set_expr_ir_ptrs, set_expr_ir_lens)?;

    let (max_rows_per_file, max_rows_per_group, max_bytes_per_file) = parse_write_limits(
        max_rows_per_file,
        max_rows_per_group,
        max_bytes_per_file,
        ErrorCode::InvalidArgument,
    )?;
    let session = unsafe { optional_session_handle(session)? };

    let store_params = object_store_params(storage_options.clone());

    let mut dataset = Arc::new(open_dataset(
        path.as_str(),
        storage_options.clone(),
        session.clone(),
        ErrorCode::DatasetUpdateOverwrite,
    )?);
    match mem_wal_dml::table_mode(
        dataset.as_ref(),
        ErrorCode::DatasetUpdateOverwrite,
        UPDATE_ENTRY,
    )? {
        mem_wal_dml::MemWalTableMode::PrimaryKey => {
            let pending = mem_wal_update_transaction(
                &dataset,
                path.as_str(),
                storage_options,
                predicate_ir.as_deref(),
                &set_columns_vec,
                &set_expr_ir_vec,
                internal.visibility,
            )?;
            return finish_pending_update(pending, out_transaction, out_rows_updated);
        }
        mem_wal_dml::MemWalTableMode::AppendOnly => {
            mem_wal_dml::compact_to_base(
                Arc::clone(&dataset),
                ErrorCode::DatasetUpdateOverwrite,
                UPDATE_ENTRY,
            )?;
            let mut latest_options = storage_options;
            latest_options.remove(LANCE_INTERNAL_VERSION_KEY);
            dataset = Arc::new(open_dataset(
                path.as_str(),
                latest_options,
                session.clone(),
                ErrorCode::DatasetUpdateOverwrite,
            )?);
        }
        mem_wal_dml::MemWalTableMode::Disabled => {}
    }

    let (maybe_txn, rows_updated) = match runtime::block_on(async {
        let set_columns_vec =
            canonicalize_lance_field_paths(dataset.schema(), &set_columns_vec, "column")
                .map_err(|err| format!("{UPDATE_ENTRY}: {}", err.message))?;

        let arrow_schema: Arc<arrow_schema::Schema> =
            Arc::new(logical_arrow_schema(&dataset.schema().into()));
        let predicate_expr = if let Some(predicate_ir) = predicate_ir.as_deref() {
            Some(parse_filter_ir(predicate_ir).map_err(|e| format!("predicate_ir parse: {e}"))?)
        } else {
            None
        };

        let df_schema =
            DFSchema::try_from(arrow_schema.as_ref().clone()).map_err(|e| e.to_string())?;
        let session_ctx = SessionContext::new();
        let mut update_exprs =
            HashMap::<String, Arc<dyn datafusion::physical_expr::PhysicalExpr>>::new();

        for (column, value_ir) in set_columns_vec.iter().zip(set_expr_ir_vec.iter()) {
            if column.contains('.') {
                return Err(format!(
                    "nested column references are not supported: {column}"
                ));
            }

            let dest_type = arrow_schema
                .field_with_name(column.as_str())
                .map_err(|_| format!("column does not exist: {column}"))?
                .data_type()
                .clone();

            #[allow(
                clippy::redundant_clone,
                clippy::implicit_clone,
                reason = "the map_err converts parse_expr_ir's String error into the FfiError-typed \
                          `?`; there is no From<String> for FfiError, so removing it does not \
                          compile"
            )]
            let mut value_expr =
                parse_expr_ir(value_ir, Some(&session_ctx)).map_err(|e| e.to_string())?;

            let src_type = value_expr.get_type(&df_schema).map_err(|e| e.to_string())?;
            if dest_type != src_type {
                value_expr = value_expr
                    .cast_to(&dest_type, &df_schema)
                    .map_err(|e| e.to_string())?;
            }

            let physical_expr = session_ctx
                .create_physical_expr(value_expr, &df_schema)
                .map_err(|e| e.to_string())?;
            update_exprs.insert(column.clone(), physical_expr);
        }

        let fields_for_preserving_frag_bitmap =
            collect_fields_for_preserving_frag_bitmap(dataset.schema(), &set_columns_vec)
                .map_err(|err| err.message)?;

        let stable_row_ids = dataset.manifest.uses_stable_row_ids();

        let mut scanner = dataset.scan();
        scanner.with_row_id();
        if let Some(predicate_expr) = predicate_expr {
            scanner.filter_expr(predicate_expr);
        }

        let mut input_stream: SendableRecordBatchStream = scanner
            .try_into_stream()
            .await
            .map_err(|e| e.to_string())?
            .into();

        let input_schema = input_stream.schema();
        let first_batch = input_stream.try_next().await.map_err(|e| e.to_string())?;
        let Some(first_batch) = first_batch else {
            return Ok::<_, String>((None, 0));
        };

        let base_stream = futures::stream::iter(Some(Ok(first_batch)))
            .chain(input_stream)
            .boxed();
        let base_stream = RecordBatchStreamAdapter::new(input_schema.clone(), base_stream);

        let update_exprs_ref = Arc::new(update_exprs);
        let captured_row_ids = Arc::new(Mutex::new(CapturedRowIds::new(stable_row_ids)));
        let captured_row_ids_ref = captured_row_ids.clone();
        let stream = base_stream
            .map(move |batch_res| {
                let batch = batch_res?;
                let row_ids = batch
                    .column_by_name(ROW_ID)
                    .ok_or_else(|| DataFusionError::Execution("missing _rowid column".to_string()))?
                    .as_primitive::<UInt64Type>()
                    .values();

                captured_row_ids_ref
                    .lock()
                    .unwrap_or_else(std::sync::PoisonError::into_inner)
                    .capture(row_ids)?;

                let mut batch = batch
                    .drop_column(ROW_ID)
                    .map_err(|e| DataFusionError::Execution(e.to_string()))?;

                let mut new_values = Vec::with_capacity(update_exprs_ref.len());
                for (col, expr) in update_exprs_ref.iter() {
                    let arr = expr.evaluate(&batch)?.into_array(batch.num_rows())?;
                    new_values.push((col.as_str(), arr));
                }
                for (col, arr) in new_values {
                    batch = batch
                        .replace_column_by_name(col, arr)
                        .map_err(|e| DataFusionError::Execution(e.to_string()))?;
                }
                Ok(batch)
            })
            .boxed();

        let write_params = WriteParams {
            mode: WriteMode::Append,
            max_rows_per_file,
            max_rows_per_group,
            max_bytes_per_file,
            session: session.clone(),
            store_params: Some(store_params),
            ..Default::default()
        };

        let mut new_fragments =
            append_uncommitted(dataset.clone(), arrow_schema.clone(), stream, &write_params)
                .await?;

        let captured_row_ids = captured_row_ids
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        let rows_updated = captured_row_ids.len();

        if stable_row_ids {
            let CapturedRowIds::SequenceStyle(sequence) = &captured_row_ids else {
                return Err(
                    "stable row ids enabled but captured row ids are not sequence style"
                        .to_string(),
                );
            };

            let fragment_sizes = new_fragments
                .iter()
                .map(|f| f.physical_rows.unwrap_or_default() as u64);
            let sequences = rechunk_sequences(vec![sequence.clone()], fragment_sizes, false)
                .map_err(|e| e.to_string())?;
            for (fragment, seq) in new_fragments.iter_mut().zip(sequences) {
                fragment.row_id_meta = Some(RowIdMeta::Inline(write_row_ids(&seq).into()));
            }
        }

        let row_id_set = captured_row_ids.row_id_set();
        let row_addrs = resolve_row_addrs(dataset.as_ref(), &row_id_set).await?;

        let (updated_fragments, removed_fragment_ids) =
            apply_deletions(dataset.as_ref(), &row_addrs).await?;

        let operation = Operation::Update {
            removed_fragment_ids,
            updated_fragments,
            new_fragments,
            fields_modified: vec![],
            mem_wal_dir_id: None,
            compacted_sstables: Vec::new(),
            fields_for_preserving_frag_bitmap,
            update_mode: Some(UpdateMode::RewriteRows),
            inserted_rows_filter: None,
            updated_fragment_offsets: None,
        };
        let txn = Transaction::new(dataset.manifest.version, operation, None);

        Ok::<_, String>((Some(txn), rows_updated))
    }) {
        Ok(Ok(v)) => v,
        Ok(Err(message)) => return Err(FfiError::new(ErrorCode::DatasetUpdateOverwrite, message)),
        Err(err) => return Err(runtime_failure_for(ErrorCode::DatasetUpdateOverwrite, err)),
    };

    write_out(
        out_rows_updated,
        rows_updated,
        "out_rows_updated",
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

#[allow(clippy::too_many_lines)]
fn mem_wal_update_transaction(
    dataset: &Arc<lance::Dataset>,
    path: &str,
    storage_options: HashMap<String, String>,
    predicate_ir: Option<&[u8]>,
    set_columns_vec: &[String],
    set_expr_ir_vec: &[Vec<u8>],
    visibility: Option<Arc<super::types::MemWalVisibility>>,
) -> FfiResult<Option<mem_wal_dml::PendingUpdate>> {
    let code = ErrorCode::DatasetUpdateOverwrite;
    let set_columns_vec =
        canonicalize_lance_field_paths(dataset.schema(), set_columns_vec, "column")
            .map_err(|err| FfiError::new(code, format!("{UPDATE_ENTRY}: {}", err.message)))?;
    let arrow_schema: Arc<arrow_schema::Schema> =
        Arc::new(logical_arrow_schema(&dataset.schema().into()));
    let predicate_expr = match predicate_ir {
        Some(predicate_ir) => Some(
            parse_filter_ir(predicate_ir)
                .map_err(|err| FfiError::new(code, format!("predicate_ir parse: {err}")))?,
        ),
        None => None,
    };
    let mut literal_updates = HashMap::<String, datafusion::scalar::ScalarValue>::new();
    let mut pending_exprs = Vec::new();
    for (column, value_ir) in set_columns_vec.iter().zip(set_expr_ir_vec.iter()) {
        if column.contains('.') {
            return Err(FfiError::new(
                code,
                format!("nested column references are not supported: {column}"),
            ));
        }
        let dest_type = arrow_schema
            .field_with_name(column.as_str())
            .map_err(|_| FfiError::new(code, format!("column does not exist: {column}")))?
            .data_type()
            .clone();
        if let Ok(datafusion::logical_expr::Expr::Literal(value, _)) = parse_expr_ir(value_ir, None)
        {
            let value = value
                .cast_to(&dest_type)
                .map_err(|err| FfiError::new(code, err.to_string()))?;
            literal_updates.insert(column.clone(), value);
            continue;
        }
        pending_exprs.push((column.clone(), value_ir.clone(), dest_type));
    }
    let mut update_exprs =
        HashMap::<String, Arc<dyn datafusion::physical_expr::PhysicalExpr>>::new();
    if !pending_exprs.is_empty() {
        let df_schema = DFSchema::try_from(arrow_schema.as_ref().clone())
            .map_err(|err| FfiError::new(code, err.to_string()))?;
        let session_ctx = SessionContext::new();
        for (column, value_ir, dest_type) in pending_exprs {
            let column = &column;
            let value_ir = &value_ir;
            let mut value_expr = parse_expr_ir(value_ir, Some(&session_ctx))
                .map_err(|err| FfiError::new(code, err))?;
            let src_type = value_expr
                .get_type(&df_schema)
                .map_err(|err| FfiError::new(code, err.to_string()))?;
            if dest_type != src_type {
                value_expr = value_expr
                    .cast_to(&dest_type, &df_schema)
                    .map_err(|err| FfiError::new(code, err.to_string()))?;
            }
            let physical_expr = session_ctx
                .create_physical_expr(value_expr, &df_schema)
                .map_err(|err| FfiError::new(code, err.to_string()))?;
            update_exprs.insert(column.clone(), physical_expr);
        }
    }
    let original = mem_wal_dml::scan_matching_rows(
        Arc::clone(dataset),
        predicate_expr,
        code,
        UPDATE_ENTRY,
        visibility,
    )?;
    if original.num_rows() == 0 {
        return Ok(None);
    }
    let mut updated = original.clone();
    for (column, value) in &literal_updates {
        let array = value
            .to_array_of_size(original.num_rows())
            .map_err(|err| FfiError::new(code, err.to_string()))?;
        let target_type = original
            .schema()
            .field_with_name(column.as_str())
            .map_err(|err| FfiError::new(code, err.to_string()))?
            .data_type()
            .clone();
        let array = if array.data_type() == &target_type {
            array
        } else {
            arrow::compute::cast(array.as_ref(), &target_type)
                .map_err(|err| FfiError::new(code, err.to_string()))?
        };
        updated = updated
            .replace_column_by_name(column.as_str(), array)
            .map_err(|err| FfiError::new(code, err.to_string()))?;
    }
    for (column, expr) in &update_exprs {
        let array = expr
            .evaluate(&original)
            .map_err(|err| FfiError::new(code, err.to_string()))?
            .into_array(original.num_rows())
            .map_err(|err| FfiError::new(code, err.to_string()))?;
        let target_type = original
            .schema()
            .field_with_name(column.as_str())
            .map_err(|err| FfiError::new(code, err.to_string()))?
            .data_type()
            .clone();
        let array = if array.data_type() == &target_type {
            array
        } else {
            arrow::compute::cast(array.as_ref(), &target_type)
                .map_err(|err| FfiError::new(code, err.to_string()))?
        };
        updated = updated
            .replace_column_by_name(column.as_str(), array)
            .map_err(|err| FfiError::new(code, err.to_string()))?;
    }
    mem_wal_dml::update_transaction(
        dataset,
        path,
        storage_options,
        &original,
        &updated,
        code,
        UPDATE_ENTRY,
    )
}

fn finish_pending_update(
    pending: Option<mem_wal_dml::PendingUpdate>,
    out_transaction: *mut *mut c_void,
    out_rows_updated: *mut u64,
) -> FfiResult<FfiValue<i32>> {
    let Some(pending) = pending else {
        write_out(
            out_rows_updated,
            0_u64,
            "out_rows_updated",
            NullOut::Rejects,
        )?;
        write_out(
            out_transaction,
            std::ptr::null_mut(),
            "out_transaction",
            NullOut::Rejects,
        )?;
        let outcome = outcome::FfiOutcome::Empty;
        return Ok(FfiValue::from_parts(outcome, outcome.code()));
    };
    write_out(
        out_rows_updated,
        pending.updated_rows,
        "out_rows_updated",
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

pub(super) async fn resolve_row_addrs(
    dataset: &lance::Dataset,
    row_ids: &RoaringTreemap,
) -> Result<RoaringTreemap, String> {
    if row_ids.is_empty() || !dataset.manifest.uses_stable_row_ids() {
        return Ok(row_ids.clone());
    }

    let row_id_index = get_row_id_index(dataset)
        .await
        .map_err(|e| e.to_string())?
        .ok_or_else(|| "row id index requested for dataset without stable row ids".to_string())?;
    let mut row_addrs = RoaringTreemap::new();
    for row_id in row_ids {
        let Some(addr) = row_id_index.get(row_id).map_err(|e| e.to_string())? else {
            return Err(format!("row id missing from row id index: {row_id}"));
        };
        row_addrs.insert(u64::from(addr));
    }
    Ok(row_addrs)
}

pub(super) async fn append_uncommitted(
    dataset: Arc<lance::Dataset>,
    input_schema: Arc<arrow_schema::Schema>,
    batches: BoxStream<'static, DFResult<RecordBatch>>,
    write_params: &WriteParams,
) -> Result<Vec<lance_table::format::Fragment>, String> {
    let stream: SendableRecordBatchStream =
        Box::pin(RecordBatchStreamAdapter::new(input_schema, batches));

    let append_txn = InsertBuilder::new(dataset)
        .with_params(write_params)
        .execute_uncommitted_stream(stream)
        .await
        .map_err(|e| e.to_string())?;

    let Operation::Append { fragments } = append_txn.operation else {
        return Err("unexpected transaction operation for append write".to_string());
    };
    Ok(fragments)
}

#[cfg(test)]
pub(super) async fn build_row_id_index(
    dataset: &lance::Dataset,
) -> Result<Arc<lance_table::rowids::RowIdIndex>, String> {
    if !dataset.manifest.uses_stable_row_ids() {
        return Err("row id index requested for dataset without stable row ids".to_string());
    }
    get_row_id_index(dataset)
        .await
        .map_err(|e| e.to_string())?
        .ok_or_else(|| "row id index requested for dataset without stable row ids".to_string())
}

pub(super) async fn apply_deletions(
    dataset: &lance::Dataset,
    row_addrs: &RoaringTreemap,
) -> Result<(Vec<lance_table::format::Fragment>, Vec<u64>), String> {
    if row_addrs.is_empty() {
        return Ok((Vec::new(), Vec::new()));
    }

    let bitmaps: BTreeMap<u32, _> = row_addrs.bitmaps().collect();

    let mut updated_fragments = Vec::new();
    let mut removed_fragment_ids = Vec::new();

    for fragment in dataset.get_fragments() {
        let Some(fragment_id) = narrow_fragment_id(fragment.id()) else {
            continue;
        };
        let Some(bitmap) = bitmaps.get(&fragment_id) else {
            continue;
        };

        match fragment
            .extend_deletions(bitmap.iter())
            .await
            .map_err(|e| e.to_string())?
        {
            Some(new_fragment) => updated_fragments.push(new_fragment.metadata().clone()),
            None => removed_fragment_ids.push(u64::from(fragment_id)),
        }
    }

    Ok((updated_fragments, removed_fragment_ids))
}

#[cfg(test)]
mod tests {
    use super::super::test_support::write_stable_row_id_dataset as write_test_stable_row_id_dataset;
    use super::*;
    use lance::Dataset;
    use lance_core::utils::address::RowAddress;
    use lance_table::format::Manifest;
    use lance_table::rowids::read_row_ids;

    fn write_stable_row_id_dataset(tag: &str, rows: i64) -> (std::path::PathBuf, Dataset) {
        write_test_stable_row_id_dataset(&format!("hyleon-row-id-index-{tag}"), rows)
    }

    fn dataset_with_manifest(dataset: &Dataset, mutate: impl FnOnce(&mut Manifest)) -> Dataset {
        let mut manifest = (*dataset.manifest).clone();
        mutate(&mut manifest);
        let mut changed = dataset.clone();
        changed.manifest = Arc::new(manifest);
        changed
    }

    #[test]
    fn a_stable_row_id_index_maps_rows_across_fragments() {
        let (dir, dataset) = write_stable_row_id_dataset("many-fragments", 10);
        assert!(dataset.manifest.uses_stable_row_ids());
        assert!(dataset.manifest.fragments.len() > 1);

        let index = runtime::block_on(build_row_id_index(&dataset))
            .unwrap()
            .unwrap();

        for fragment in dataset.manifest.fragments.iter() {
            let Some(RowIdMeta::Inline(data)) = fragment.row_id_meta.as_ref() else {
                panic!("expected inline row ids for fragment {}", fragment.id);
            };
            let sequence = read_row_ids(data).unwrap();
            for (offset, row_id) in sequence.iter().enumerate() {
                let address = index
                    .get(row_id)
                    .unwrap()
                    .unwrap_or_else(|| panic!("row id {row_id} is missing from the index"));
                assert_eq!(address.fragment_id(), u32::try_from(fragment.id).unwrap());
                assert_eq!(
                    address.row_offset(),
                    u32::try_from(offset).expect("a row offset fits in u32")
                );
            }
        }

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_fragment_id_beyond_u32_does_not_receive_truncated_deletions() {
        let (dir, dataset) = write_stable_row_id_dataset("oversized-deletion-fragment", 5);
        let changed = dataset_with_manifest(&dataset, |manifest| {
            let mut fragments = (*manifest.fragments).clone();
            fragments[0].id = u64::from(u32::MAX) + 1;
            manifest.fragments = Arc::new(fragments);
        });

        let row_addrs = RoaringTreemap::from_iter([u64::from(RowAddress::new_from_parts(0, 0))]);
        let (updated_fragments, removed_fragment_ids) =
            runtime::block_on(apply_deletions(&changed, &row_addrs))
                .unwrap()
                .unwrap();

        assert!(updated_fragments.is_empty());
        assert!(removed_fragment_ids.is_empty());
        let _ = std::fs::remove_dir_all(&dir);
    }
}
