use std::ffi::{c_char, c_void};
use std::sync::Arc;

use arrow::array::{Array, RecordBatch};
use arrow::datatypes::{DataType, Field, Schema};
use arrow_array::builder::Float32Builder;
use arrow_array::{Float32Array, UInt64Array};
use lance::dataset::ProjectionRequest;
use lance::deps::datafusion;
use lance::index::scalar::IndexDetails;
use lance::index::DatasetIndexExt;
use lance_index::scalar::FullTextSearchQuery;

use crate::constants::{DISTANCE_COLUMN, HYBRID_SCORE_COLUMN, ROW_ID_COLUMN, SCORE_COLUMN};
use crate::error::ErrorCode;
use crate::scanner::LanceStream;

use super::knn_scan::apply_knn_index_options;
use super::mem_wal_search::{
    try_fts_schema, try_fts_stream, try_hybrid_stream, FtsSearchArgs, HybridSearchArgs,
};
use super::output::{to_c_handle, to_c_owned_string};
use super::projection;
use super::types::{SchemaHandle, StreamHandle};
use super::util::{
    block_on_result, cstr_to_str, nonzero_u64_to_i64, nonzero_u64_to_usize,
    parse_optional_filter_ir, resolve_field_paths, slice_from_ptr, to_c_string_checked, FfiError,
    FfiResult,
};

#[no_mangle]
pub unsafe extern "C" fn lance_get_fts_schema(
    dataset: *mut c_void,
    text_column: *const c_char,
    query: *const c_char,
    k: u64,
    prefilter: u8,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(get_fts_schema_inner(
            dataset,
            text_column,
            query,
            k,
            prefilter,
        ))
    })
}

fn get_fts_schema_inner(
    dataset: *mut c_void,
    text_column: *const c_char,
    query: *const c_char,
    k: u64,
    prefilter: u8,
) -> FfiResult<SchemaHandle> {
    let text_column = unsafe { cstr_to_str(text_column, "text_column")? };
    let query = unsafe { cstr_to_str(query, "query")? };
    let k_i64 = nonzero_u64_to_i64(k, "k")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let projection = handle.fts_projection.clone();

    if let Some(schema) = try_fts_schema(
        handle,
        FtsSearchArgs {
            text_column,
            query,
            k: k_i64,
            prefilter: prefilter != 0,
            filter: None,
            projection: projection.clone(),
        },
        ErrorCode::FtsSchema,
        "fts schema",
    )? {
        return Ok(schema);
    }

    let fts_query = FullTextSearchQuery::new(query.to_string())
        .with_column(text_column.to_string())
        .map_err(|err| FfiError::new(ErrorCode::FtsSchema, format!("fts query: {err}")))?
        .limit(Some(k_i64));

    let mut scan = handle.dataset.scan();
    scan.prefilter(prefilter != 0);
    scan.full_text_search(fts_query)
        .map_err(|err| FfiError::new(ErrorCode::FtsSchema, format!("fts schema search: {err}")))?;
    scan.disable_scoring_autoprojection();
    scan.project(projection.as_ref())
        .map_err(|err| FfiError::new(ErrorCode::FtsSchema, format!("fts schema project: {err}")))?;
    scan.scan_in_order(false);

    let schema = LanceStream::from_scanner(scan)
        .map_err(|err| FfiError::new(ErrorCode::FtsSchema, format!("fts schema: {err}")))?
        .schema();
    Ok(schema)
}

#[no_mangle]
pub unsafe extern "C" fn lance_get_fts_index_name(
    dataset: *mut c_void,
    text_column: *const c_char,
) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            get_fts_index_name_inner(dataset, text_column)
                .and_then(|name| to_c_string_checked(&name, "lance_get_fts_index_name")),
        )
    })
}

fn get_fts_index_name_inner(dataset: *mut c_void, text_column: *const c_char) -> FfiResult<String> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let ds = (*handle.dataset).clone();
    let text_column = unsafe { cstr_to_str(text_column, "text_column")? };
    let canonical =
        super::util::canonicalize_lance_field_path(ds.schema(), text_column, "fts column")?;

    let indices = block_on_result(
        ds.load_indices(),
        ErrorCode::DatasetListIndices,
        "dataset load_indices",
    )?;

    let schema = ds.schema();
    for idx in indices.iter() {
        let supports_fts = idx
            .index_details
            .as_ref()
            .is_some_and(|details| IndexDetails(details.clone()).supports_fts());
        if !supports_fts {
            continue;
        }
        let Some(&field_id) = idx.fields.first() else {
            continue;
        };
        let path = resolve_field_paths(
            schema,
            &[field_id],
            ErrorCode::DatasetListIndices,
            "lance_get_fts_index_name",
        )?;
        if path.first().map(String::as_str) == Some(canonical.as_str()) {
            return Ok(idx.name.clone());
        }
    }
    Ok(String::new())
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_fts_stream_ir(
    dataset: *mut c_void,
    text_column: *const c_char,
    query: *const c_char,
    k: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_fts_stream_ir_inner(
            dataset,
            text_column,
            query,
            k,
            filter_ir,
            filter_ir_len,
            prefilter,
        ))
    })
}

fn create_fts_stream_ir_inner(
    dataset: *mut c_void,
    text_column: *const c_char,
    query: *const c_char,
    k: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
) -> FfiResult<StreamHandle> {
    let text_column = unsafe { cstr_to_str(text_column, "text_column")? };
    let query = unsafe { cstr_to_str(query, "query")? };
    let filter = unsafe {
        parse_optional_filter_ir(
            filter_ir,
            filter_ir_len,
            ErrorCode::FtsStreamCreate,
            "fts filter_ir",
        )?
    };
    let k_i64 = nonzero_u64_to_i64(k, "k")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let projection = handle.fts_projection.clone();

    if let Some(stream) = try_fts_stream(
        handle,
        FtsSearchArgs {
            text_column,
            query,
            k: k_i64,
            prefilter: prefilter != 0,
            filter: filter.clone(),
            projection: projection.clone(),
        },
        ErrorCode::FtsStreamCreate,
        "fts scan",
    )? {
        return Ok(stream);
    }

    let fts_query = FullTextSearchQuery::new(query.to_string())
        .with_column(text_column.to_string())
        .map_err(|err| FfiError::new(ErrorCode::FtsStreamCreate, format!("fts query: {err}")))?
        .limit(Some(k_i64));

    let mut scan = handle.dataset.scan();
    scan.prefilter(prefilter != 0);
    if let Some(filter) = filter {
        scan.filter_expr(filter);
    }
    scan.full_text_search(fts_query).map_err(|err| {
        FfiError::new(
            ErrorCode::FtsStreamCreate,
            format!("fts scan search: {err}"),
        )
    })?;
    scan.disable_scoring_autoprojection();
    scan.project(projection.as_ref()).map_err(|err| {
        FfiError::new(
            ErrorCode::FtsStreamCreate,
            format!("fts scan project: {err}"),
        )
    })?;
    scan.scan_in_order(false);

    let stream = LanceStream::from_scanner(scan).map_err(|err| {
        FfiError::new(
            ErrorCode::FtsStreamCreate,
            format!("fts stream create: {err}"),
        )
    })?;
    Ok(StreamHandle::Lance(stream))
}

#[no_mangle]
pub unsafe extern "C" fn lance_get_hybrid_schema(dataset: *mut c_void) -> *mut c_void {
    ffi_guard!({ to_c_handle(get_hybrid_schema_inner(dataset)) })
}

fn get_hybrid_schema_inner(dataset: *mut c_void) -> FfiResult<SchemaHandle> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    Ok(projection::build_hybrid_schema(&handle.arrow_schema))
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_hybrid_stream_ir(
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    text_column: *const c_char,
    text_query: *const c_char,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
    alpha: f32,
    oversample_factor: u32,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_hybrid_stream_ir_inner(CreateHybridStreamIrArgs {
            dataset,
            vector_column,
            query_values,
            query_len,
            text_column,
            text_query,
            k,
            nprobes,
            refine_factor,
            filter_ir,
            filter_ir_len,
            prefilter,
            use_index,
            alpha,
            oversample_factor,
        }))
    })
}

#[derive(Clone, Copy)]
struct CreateHybridStreamIrArgs {
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    text_column: *const c_char,
    text_query: *const c_char,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
    alpha: f32,
    oversample_factor: u32,
}

fn create_hybrid_stream_ir_inner(args: CreateHybridStreamIrArgs) -> FfiResult<StreamHandle> {
    let CreateHybridStreamIrArgs {
        dataset,
        vector_column,
        query_values,
        query_len,
        text_column,
        text_query,
        k,
        nprobes,
        refine_factor,
        filter_ir,
        filter_ir_len,
        prefilter,
        use_index,
        alpha,
        oversample_factor,
    } = args;
    if query_len == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "query vector must be non-empty",
        ));
    }
    if !alpha.is_finite() || !(0.0..=1.0).contains(&alpha) {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("alpha must be finite and within [0, 1], got {alpha}"),
        ));
    }
    let vector_column = unsafe { cstr_to_str(vector_column, "vector_column")? };
    let text_column = unsafe { cstr_to_str(text_column, "text_column")? };
    let text_query = unsafe { cstr_to_str(text_query, "text_query")? };
    let query_values = unsafe { slice_from_ptr(query_values, query_len, "query_values")? };
    let filter = unsafe {
        parse_optional_filter_ir(
            filter_ir,
            filter_ir_len,
            ErrorCode::HybridStreamCreate,
            "hybrid filter_ir",
        )?
    };
    let k_usize = nonzero_u64_to_usize(k, "k")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    if let Some(stream) = try_hybrid_stream(
        handle,
        &HybridSearchArgs {
            vector_column,
            query_values,
            text_column,
            text_query,
            k: k_usize,
            nprobes,
            refine_factor,
            prefilter: prefilter != 0,
            use_index: use_index != 0,
            filter: filter.clone(),
            alpha,
            oversample_factor,
        },
        ErrorCode::HybridStreamCreate,
        "hybrid search",
    )? {
        return Ok(stream);
    }
    let rows = create_hybrid_batch(CreateHybridBatchArgs {
        handle,
        vector_column,
        query_values,
        text_column,
        text_query,
        k: k_usize,
        nprobes,
        refine_factor,
        filter,
        prefilter,
        use_index,
        alpha,
        oversample_factor,
    })?;

    Ok(StreamHandle::Batches(vec![rows].into_iter()))
}

struct CreateHybridBatchArgs<'a> {
    handle: &'a super::types::DatasetHandle,
    vector_column: &'a str,
    query_values: &'a [f32],
    text_column: &'a str,
    text_query: &'a str,
    k: usize,
    nprobes: u64,
    refine_factor: u64,
    filter: Option<datafusion::logical_expr::Expr>,
    prefilter: u8,
    use_index: u8,
    alpha: f32,
    oversample_factor: u32,
}

#[allow(
    clippy::suboptimal_flops,
    reason = "a fused multiply-add does not round the product, and this score decides which rows \
              survive the top-k cut; the ranking must stay bit-identical to the shipped one"
)]
#[allow(
    clippy::needless_pass_by_value,
    reason = "the args `filter` is a datafusion Expr that is moved into the FTS scan; taking it by \
              reference would force a deep clone of the whole predicate tree, so ownership is the \
              truthful signature"
)]
#[allow(
    clippy::too_many_lines,
    reason = "one helper that runs the vector scan, runs the full-text scan and merges them into \
              a single hybrid ranking; the ranked list is produced in one pass over both row \
              sets, so splitting it would mean materialising the intermediate rows twice"
)]
fn create_hybrid_batch(args: CreateHybridBatchArgs<'_>) -> FfiResult<RecordBatch> {
    let CreateHybridBatchArgs {
        handle,
        vector_column,
        query_values,
        text_column,
        text_query,
        k,
        nprobes,
        refine_factor,
        filter,
        prefilter,
        use_index,
        alpha,
        oversample_factor,
    } = args;
    let query = Float32Array::from_iter_values(query_values.iter().copied());
    let oversample = k.saturating_mul(oversample_factor.max(1) as usize).max(k);

    let mut vector_scan = handle.dataset.scan();
    vector_scan.prefilter(prefilter != 0);
    if let Some(expr) = filter.clone() {
        vector_scan.filter_expr(expr);
    }
    vector_scan
        .nearest(vector_column, &query, oversample)
        .map_err(|err| {
            FfiError::new(
                ErrorCode::HybridStreamCreate,
                format!("hybrid vector nearest: {err}"),
            )
        })?;
    apply_knn_index_options(&mut vector_scan, nprobes, refine_factor)?;
    vector_scan.use_index(use_index != 0);
    vector_scan.with_row_id();
    vector_scan.disable_scoring_autoprojection();
    vector_scan
        .project(&[ROW_ID_COLUMN, DISTANCE_COLUMN])
        .map_err(|err| {
            FfiError::new(
                ErrorCode::HybridStreamCreate,
                format!("hybrid vector project: {err}"),
            )
        })?;
    vector_scan.scan_in_order(false);

    let mut vector_stream = LanceStream::from_scanner(vector_scan).map_err(|err| {
        FfiError::new(
            ErrorCode::HybridStreamCreate,
            format!("hybrid vector stream: {err}"),
        )
    })?;

    let vector_rows = collect_row_f32_pairs(&mut vector_stream, ROW_ID_COLUMN, DISTANCE_COLUMN)
        .map_err(|err| FfiError::new(ErrorCode::HybridStreamCreate, err))?;

    let oversample_i64 = i64::try_from(oversample).map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("invalid oversample: {err}"),
        )
    })?;

    let fts_query = FullTextSearchQuery::new(text_query.to_string())
        .with_column(text_column.to_string())
        .map_err(|err| {
            FfiError::new(
                ErrorCode::HybridStreamCreate,
                format!("hybrid fts query: {err}"),
            )
        })?
        .limit(Some(oversample_i64));

    let mut fts_scan = handle.dataset.scan();
    fts_scan.prefilter(prefilter != 0);
    if let Some(expr) = filter {
        fts_scan.filter_expr(expr);
    }
    fts_scan.full_text_search(fts_query).map_err(|err| {
        FfiError::new(
            ErrorCode::HybridStreamCreate,
            format!("hybrid fts search: {err}"),
        )
    })?;
    fts_scan.with_row_id();
    fts_scan.disable_scoring_autoprojection();
    fts_scan
        .project(&[ROW_ID_COLUMN, SCORE_COLUMN])
        .map_err(|err| {
            FfiError::new(
                ErrorCode::HybridStreamCreate,
                format!("hybrid fts project: {err}"),
            )
        })?;
    fts_scan.scan_in_order(false);

    let mut fts_stream = LanceStream::from_scanner(fts_scan).map_err(|err| {
        FfiError::new(
            ErrorCode::HybridStreamCreate,
            format!("hybrid fts stream: {err}"),
        )
    })?;
    let fts_rows = collect_row_f32_pairs(&mut fts_stream, ROW_ID_COLUMN, SCORE_COLUMN)
        .map_err(|err| FfiError::new(ErrorCode::HybridStreamCreate, err))?;

    let (dist_min, dist_max) = finite_min_max(vector_rows.iter().map(|(_, v)| *v));
    let (score_min, score_max) = finite_min_max(fts_rows.iter().map(|(_, v)| *v));

    let mut merged = std::collections::HashMap::<u64, (Option<f32>, Option<f32>)>::new();
    for (rowid, dist) in vector_rows {
        merged
            .entry(rowid)
            .and_modify(|e| {
                e.0 = e.0.map_or(Some(dist), |old| Some(old.min(dist)));
            })
            .or_insert((Some(dist), None));
    }
    for (rowid, score) in fts_rows {
        merged
            .entry(rowid)
            .and_modify(|e| {
                e.1 = e.1.map_or(Some(score), |old| Some(old.max(score)));
            })
            .or_insert((None, Some(score)));
    }

    let mut ranked: Vec<(u64, Option<f32>, Option<f32>, f32)> = merged
        .into_iter()
        .map(|(rowid, (dist, score))| {
            let mut hybrid = 0.0_f32;
            if let Some(d) = dist {
                hybrid += alpha * distance_similarity(d, dist_min, dist_max);
            }
            if let Some(s) = score {
                hybrid += (1.0 - alpha) * normalize_value(s, score_min, score_max);
            }
            (rowid, dist, score, hybrid)
        })
        .collect();

    ranked.sort_by(|a, b| cmp_desc_f32(b.3, a.3));
    ranked.truncate(k);

    let row_ids: Vec<u64> = ranked.iter().map(|(rowid, _, _, _)| *rowid).collect();
    let projection =
        ProjectionRequest::from_columns(handle.base_projection.as_ref(), handle.dataset.schema());
    let rows = block_on_result(
        handle.dataset.take_rows(&row_ids, projection),
        ErrorCode::HybridStreamCreate,
        "hybrid take_rows",
    )?;

    let mut dist_builder = Float32Builder::with_capacity(rows.num_rows());
    let mut score_builder = Float32Builder::with_capacity(rows.num_rows());
    let mut hybrid_builder = Float32Builder::with_capacity(rows.num_rows());
    for (_, dist, score, hybrid) in &ranked {
        match dist {
            Some(v) if v.is_finite() => dist_builder.append_value(*v),
            _ => dist_builder.append_null(),
        }
        match score {
            Some(v) if v.is_finite() => score_builder.append_value(*v),
            _ => score_builder.append_null(),
        }
        if hybrid.is_finite() {
            hybrid_builder.append_value(*hybrid);
        } else {
            hybrid_builder.append_null();
        }
    }

    let mut cols: Vec<Arc<dyn Array>> = rows.columns().to_vec();
    cols.push(Arc::new(dist_builder.finish()) as Arc<dyn Array>);
    cols.push(Arc::new(score_builder.finish()) as Arc<dyn Array>);
    cols.push(Arc::new(hybrid_builder.finish()) as Arc<dyn Array>);

    let mut fields = rows.schema().fields().iter().cloned().collect::<Vec<_>>();
    fields.push(Arc::new(Field::new(
        DISTANCE_COLUMN,
        DataType::Float32,
        true,
    )));
    fields.push(Arc::new(Field::new(SCORE_COLUMN, DataType::Float32, true)));
    fields.push(Arc::new(Field::new(
        HYBRID_SCORE_COLUMN,
        DataType::Float32,
        true,
    )));

    let out_schema = Arc::new(Schema::new(fields));
    RecordBatch::try_new(out_schema, cols).map_err(|err| {
        FfiError::new(
            ErrorCode::HybridStreamCreate,
            format!("hybrid batch: {err}"),
        )
    })
}

fn collect_row_f32_pairs(
    stream: &mut LanceStream,
    rowid_col: &str,
    value_col: &str,
) -> Result<Vec<(u64, f32)>, String> {
    let mut out = Vec::<(u64, f32)>::new();
    loop {
        match stream.next() {
            Ok(Some(batch)) => {
                let idx_rowid = batch
                    .schema()
                    .index_of(rowid_col)
                    .map_err(|_| format!("batch missing {rowid_col}"))?;
                let idx_val = batch
                    .schema()
                    .index_of(value_col)
                    .map_err(|_| format!("batch missing {value_col}"))?;

                let rowids = batch
                    .column(idx_rowid)
                    .as_any()
                    .downcast_ref::<UInt64Array>();
                let values = batch
                    .column(idx_val)
                    .as_any()
                    .downcast_ref::<Float32Array>();
                let (Some(rowids), Some(values)) = (rowids, values) else {
                    return Err("batch has unexpected column types".to_string());
                };

                for i in 0..batch.num_rows() {
                    if rowids.is_null(i) || values.is_null(i) {
                        continue;
                    }
                    out.push((rowids.value(i), values.value(i)));
                }
            }
            Ok(None) => break,
            Err(err) => return Err(format!("stream next: {err}")),
        }
    }
    Ok(out)
}

pub(super) fn finite_min_max(values: impl Iterator<Item = f32>) -> (f32, f32) {
    let mut min_v = f32::INFINITY;
    let mut max_v = f32::NEG_INFINITY;
    for v in values {
        if !v.is_finite() {
            continue;
        }
        min_v = min_v.min(v);
        max_v = max_v.max(v);
    }
    if min_v.is_finite() {
        (min_v, max_v)
    } else {
        (0.0, 0.0)
    }
}

pub(super) fn normalize_value(v: f32, min_v: f32, max_v: f32) -> f32 {
    if !v.is_finite() {
        return 0.0;
    }
    if (max_v - min_v).abs() < f32::EPSILON {
        return 0.5;
    }
    ((v - min_v) / (max_v - min_v)).clamp(0.0, 1.0)
}

pub(super) fn distance_similarity(dist: f32, min_v: f32, max_v: f32) -> f32 {
    if !dist.is_finite() {
        return 0.0;
    }
    1.0 - normalize_value(dist, min_v, max_v)
}

#[allow(
    clippy::option_if_let_else,
    reason = "this is the NaN ordering policy for the hybrid top-k comparator; rewriting it \
              changes which rows survive sort_by + truncate and no test pins that choice"
)]
pub(super) fn cmp_desc_f32(a: f32, b: f32) -> std::cmp::Ordering {
    match a.partial_cmp(&b) {
        Some(ord) => ord,
        None => {
            if a.is_nan() && b.is_nan() {
                std::cmp::Ordering::Equal
            } else if a.is_nan() {
                std::cmp::Ordering::Less
            } else {
                std::cmp::Ordering::Greater
            }
        }
    }
}
