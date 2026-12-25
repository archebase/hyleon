use std::cmp::Ordering;
use std::sync::Arc;

use arrow_array::{Array, Float32Array, RecordBatch};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::scanner::LsmScanner;
use lance::dataset::scanner::Scanner;
use lance::deps::datafusion::logical_expr::Expr;
use lance::deps::datafusion::physical_plan::display::DisplayableExecutionPlan;
use lance::Dataset;
use lance_index::scalar::FullTextSearchQuery;

use crate::constants::{DISTANCE_COLUMN, SCORE_COLUMN};
use crate::datafusion_stream::DataFusionStream;
use crate::error::ErrorCode;

use super::knn_scan::{
    build_knn_scanner as build_dataset_knn_scanner, validate_knn_vector_column, KnnQuery,
    KnnScanConfig,
};
use super::mem_wal_replay::{
    load_if_enabled_with_visibility, primary_key_columns, MemWalReadSnapshot,
};
use super::types::{DatasetHandle, SchemaHandle, StreamHandle};
use super::util::{block_on_result, canonicalize_lance_field_path, FfiError, FfiResult};

#[path = "mem_wal_search_hybrid.rs"]
mod mem_wal_search_hybrid;
#[path = "mem_wal_search_sources.rs"]
mod mem_wal_search_sources;

use mem_wal_search_hybrid::build_hybrid_batch;
use mem_wal_search_sources::{
    assemble_ranked_columns, collect_no_pk_fts_batches, collect_no_pk_knn_batches, no_pk_sources,
    NoPkBatch, RankedRow,
};
pub struct KnnSearchArgs<'a> {
    pub vector_column: &'a str,
    pub query_values: &'a [f32],
    pub k: usize,
    pub nprobes: u64,
    pub refine_factor: u64,
    pub prefilter: bool,
    pub use_index: bool,
    pub filter: Option<Expr>,
    pub projection: Arc<[String]>,
}

pub struct FtsSearchArgs<'a> {
    pub text_column: &'a str,
    pub query: &'a str,
    pub k: i64,
    pub prefilter: bool,
    pub filter: Option<Expr>,
    pub projection: Arc<[String]>,
}

pub struct HybridSearchArgs<'a> {
    pub vector_column: &'a str,
    pub query_values: &'a [f32],
    pub text_column: &'a str,
    pub text_query: &'a str,
    pub k: usize,
    pub nprobes: u64,
    pub refine_factor: u64,
    pub prefilter: bool,
    pub use_index: bool,
    pub filter: Option<Expr>,
    pub alpha: f32,
    pub oversample_factor: u32,
}

fn canonicalize_search_column(
    dataset: &Dataset,
    column: &str,
    what: &'static str,
    code: ErrorCode,
    label: &str,
) -> FfiResult<String> {
    canonicalize_lance_field_path(dataset.schema(), column, what)
        .map_err(|err| FfiError::new(code, format!("{label}: {}", err.message)))
}

fn apply_lsm_knn_options(
    mut scanner: LsmScanner,
    nprobes: u64,
    refine_factor: u64,
    code: ErrorCode,
    label: &str,
) -> FfiResult<LsmScanner> {
    if nprobes > 0 {
        let nprobes = usize::try_from(nprobes)
            .map_err(|err| FfiError::new(code, format!("{label}: invalid nprobes: {err}")))?;
        scanner = scanner.nprobes(nprobes);
    }
    if refine_factor > 0 {
        let refine_factor: u32 = refine_factor.try_into().map_err(|_| {
            FfiError::new(ErrorCode::InvalidArgument, "refine_factor must fit in u32")
        })?;
        scanner = scanner.refine(refine_factor);
    }
    Ok(scanner)
}

fn build_knn_scanner(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    args: KnnSearchArgs<'_>,
    code: ErrorCode,
    label: &str,
) -> FfiResult<LsmScanner> {
    let pk_columns = primary_key_columns(handle.dataset());
    let dataset = handle.dataset();
    let vector_column =
        canonicalize_search_column(dataset, args.vector_column, "vector column", code, label)?;
    validate_knn_vector_column(dataset, &vector_column, code)?;
    let query = Float32Array::from_iter_values(args.query_values.iter().copied());
    let mut scanner = state
        .scanner(handle.dataset_arc(), pk_columns)
        .nearest(&vector_column, &query, args.k)
        .map_err(|err| FfiError::new(code, format!("{label} nearest: {err}")))?;
    scanner = apply_lsm_knn_options(scanner, args.nprobes, args.refine_factor, code, label)?;
    if let Some(filter) = args.filter {
        scanner = scanner.filter_expr(filter);
    }
    scanner
        .project(args.projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))
}

fn build_fts_scanner(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    args: FtsSearchArgs<'_>,
    code: ErrorCode,
    label: &str,
) -> FfiResult<LsmScanner> {
    let pk_columns = primary_key_columns(handle.dataset());
    let dataset = handle.dataset();
    let text_column =
        canonicalize_search_column(dataset, args.text_column, "fts column", code, label)?;
    let query = FullTextSearchQuery::new(args.query.to_string())
        .with_column(text_column)
        .map_err(|err| FfiError::new(code, format!("{label} query: {err}")))?
        .limit(Some(args.k));
    let mut scanner = state.scanner(handle.dataset_arc(), pk_columns);
    if let Some(filter) = args.filter {
        scanner = scanner.filter_expr(filter);
    }
    scanner = scanner
        .full_text_search(query)
        .map_err(|err| FfiError::new(code, format!("{label} search: {err}")))?;
    scanner
        .project(args.projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))
}

async fn collect_batches<S, E>(mut stream: S) -> lance::Result<Vec<RecordBatch>>
where
    S: futures::Stream<Item = Result<RecordBatch, E>> + Unpin,
    lance::Error: From<E>,
{
    use futures::StreamExt;
    let mut batches = Vec::new();
    while let Some(batch) = stream.next().await {
        batches.push(batch?);
    }
    Ok(batches)
}

async fn collect_lsm_batches(scanner: &LsmScanner) -> lance::Result<Vec<RecordBatch>> {
    let stream = scanner.try_into_stream().await?;
    collect_batches(stream).await
}

async fn collect_dataset_scanner(scanner: Scanner) -> lance::Result<Vec<RecordBatch>> {
    let stream = scanner.try_into_stream().await?;
    collect_batches(stream).await
}

fn build_dataset_fts_scanner(
    dataset: &Dataset,
    args: &FtsSearchArgs<'_>,
    text_column: &str,
    code: ErrorCode,
    label: &str,
) -> FfiResult<Scanner> {
    let query = FullTextSearchQuery::new(args.query.to_string())
        .with_column(text_column.to_string())
        .map_err(|err| FfiError::new(code, format!("{label} query: {err}")))?
        .limit(Some(args.k));
    let mut scanner = dataset.scan();
    scanner.prefilter(args.prefilter);
    if let Some(filter) = args.filter.clone() {
        scanner.filter_expr(filter);
    }
    scanner
        .full_text_search(query)
        .map_err(|err| FfiError::new(code, format!("{label} search: {err}")))?;
    scanner.disable_scoring_autoprojection();
    scanner
        .project(args.projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))?;
    scanner.scan_in_order(false);
    Ok(scanner)
}

fn ranked_output_schema(
    handle: &DatasetHandle,
    metric: &str,
    code: ErrorCode,
    label: &str,
) -> FfiResult<Arc<ArrowSchema>> {
    let mut fields = Vec::with_capacity(handle.base_projection.len() + 1);
    for column in handle.base_projection.iter() {
        let field = handle.arrow_schema.field_with_name(column).map_err(|err| {
            FfiError::new(code, format!("{label}: projection column {column}: {err}"))
        })?;
        fields.push(Arc::new(field.clone()));
    }
    fields.push(Arc::new(Field::new(metric, DataType::Float32, true)));
    Ok(Arc::new(ArrowSchema::new(fields)))
}

fn compare_optional_metric(a: Option<f32>, b: Option<f32>, descending: bool) -> Ordering {
    match (a, b) {
        (None, None) => Ordering::Equal,
        (None, Some(_)) => Ordering::Greater,
        (Some(_), None) => Ordering::Less,
        (Some(a), Some(b)) => {
            if descending {
                b.total_cmp(&a)
            } else {
                a.total_cmp(&b)
            }
        }
    }
}

fn merge_ranked_batches(
    handle: &DatasetHandle,
    batches: &[NoPkBatch],
    metric: &str,
    k: usize,
    descending: bool,
    code: ErrorCode,
    label: &str,
) -> FfiResult<RecordBatch> {
    let mut rows: Vec<(usize, usize, Option<f32>)> = Vec::new();
    for (batch_idx, entry) in batches.iter().enumerate() {
        let batch = &entry.batch;
        let metric_idx = batch
            .schema()
            .index_of(metric)
            .map_err(|err| FfiError::new(code, format!("{label}: missing {metric}: {err}")))?;
        let values = batch
            .column(metric_idx)
            .as_any()
            .downcast_ref::<Float32Array>()
            .ok_or_else(|| FfiError::new(code, format!("{label}: {metric} is not Float32")))?;
        for row_idx in 0..batch.num_rows() {
            let value = if values.is_null(row_idx) {
                None
            } else {
                let value = values.value(row_idx);
                value.is_finite().then_some(value)
            };
            rows.push((batch_idx, row_idx, value));
        }
    }
    rows.sort_by(|a, b| compare_optional_metric(a.2, b.2, descending));
    rows.truncate(k);
    let schema = ranked_output_schema(handle, metric, code, label)?;
    if rows.is_empty() {
        return Ok(RecordBatch::new_empty(schema));
    }
    let ranked: Vec<RankedRow> = rows
        .iter()
        .map(|(batch_idx, row_idx, _)| RankedRow {
            batch: &batches[*batch_idx].batch,
            row_idx: *row_idx,
        })
        .collect();
    let mut columns = assemble_ranked_columns(handle, &ranked, code, label)?;
    columns.push(Arc::new(Float32Array::from(
        rows.iter().map(|(_, _, value)| *value).collect::<Vec<_>>(),
    )));
    RecordBatch::try_new(schema, columns)
        .map_err(|err| FfiError::new(code, format!("{label}: ranked batch: {err}")))
}

fn build_no_pk_base_knn_scanner(
    handle: &DatasetHandle,
    args: &KnnSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Scanner> {
    let dataset = handle.dataset();
    let vector_column =
        canonicalize_search_column(dataset, args.vector_column, "vector column", code, label)?;
    validate_knn_vector_column(dataset, &vector_column, code)?;
    build_dataset_knn_scanner(
        dataset,
        KnnScanConfig {
            query: KnnQuery {
                vector_column: &vector_column,
                query_values: args.query_values,
            },
            k: args.k,
            nprobes: args.nprobes,
            refine_factor: args.refine_factor,
            prefilter: args.prefilter,
            use_index: args.use_index,
            filter: args.filter.clone(),
            projection: Arc::clone(&args.projection),
        },
        code,
        label,
    )
}

fn build_no_pk_base_fts_scanner(
    handle: &DatasetHandle,
    args: &FtsSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Scanner> {
    let dataset = handle.dataset();
    let text_column =
        canonicalize_search_column(dataset, args.text_column, "fts column", code, label)?;
    build_dataset_fts_scanner(dataset, args, &text_column, code, label)
}

pub fn try_knn_schema(
    handle: &DatasetHandle,
    args: KnnSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<SchemaHandle>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(handle.dataset());
    if pk_columns.is_empty() {
        let scan = build_no_pk_base_knn_scanner(handle, &args, code, label)?;
        let _stream = block_on_result(scan.try_into_stream(), code, label)?;
        return Ok(Some(ranked_output_schema(
            handle,
            DISTANCE_COLUMN,
            code,
            label,
        )?));
    }
    let scanner = build_knn_scanner(handle, &state, args, code, label)?;
    let plan = block_on_result(Box::pin(scanner.create_plan()), code, label)?;
    Ok(Some(plan.schema()))
}

pub fn try_knn_stream(
    handle: &DatasetHandle,
    args: KnnSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<StreamHandle>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(handle.dataset());
    if pk_columns.is_empty() {
        let vector_column = canonicalize_search_column(
            handle.dataset(),
            args.vector_column,
            "vector column",
            code,
            label,
        )?;
        validate_knn_vector_column(handle.dataset(), &vector_column, code)?;
        let sources = no_pk_sources(handle, &state, code, label)?;
        let raw = collect_no_pk_knn_batches(
            handle,
            &state,
            &sources,
            &args,
            &vector_column,
            code,
            label,
        )?;
        let limit = args.k;
        let batch = merge_ranked_batches(handle, &raw, DISTANCE_COLUMN, limit, false, code, label)?;
        return Ok(Some(StreamHandle::Batches(vec![batch].into_iter())));
    }
    let scanner = build_knn_scanner(handle, &state, args, code, label)?;
    let stream = block_on_result(Box::pin(scanner.try_into_stream()), code, label)?;
    let stream = DataFusionStream::try_new(stream)
        .map_err(|err| FfiError::new(code, format!("{label}: {err}")))?;
    Ok(Some(StreamHandle::DataFusion(stream)))
}

pub fn try_explain_knn(
    handle: &DatasetHandle,
    args: KnnSearchArgs<'_>,
    verbose: bool,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<String>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(handle.dataset());
    if pk_columns.is_empty() {
        let scan = build_no_pk_base_knn_scanner(handle, &args, code, label)?;
        let plan = block_on_result(scan.explain_plan(verbose), code, label)?;
        return Ok(Some(plan));
    }
    let scanner = build_knn_scanner(handle, &state, args, code, label)?;
    let plan = block_on_result(Box::pin(scanner.create_plan()), code, label)?;
    let display = DisplayableExecutionPlan::new(plan.as_ref());
    Ok(Some(format!("{}", display.indent(verbose))))
}

pub fn try_fts_schema(
    handle: &DatasetHandle,
    args: FtsSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<SchemaHandle>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(handle.dataset());
    if pk_columns.is_empty() {
        let scan = build_no_pk_base_fts_scanner(handle, &args, code, label)?;
        let _stream = block_on_result(scan.try_into_stream(), code, label)?;
        return Ok(Some(ranked_output_schema(
            handle,
            SCORE_COLUMN,
            code,
            label,
        )?));
    }
    let scanner = build_fts_scanner(handle, &state, args, code, label)?;
    let plan = block_on_result(Box::pin(scanner.create_plan()), code, label)?;
    Ok(Some(plan.schema()))
}

pub fn try_fts_stream(
    handle: &DatasetHandle,
    args: FtsSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<StreamHandle>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(handle.dataset());
    if pk_columns.is_empty() {
        let text_column = canonicalize_search_column(
            handle.dataset(),
            args.text_column,
            "fts column",
            code,
            label,
        )?;
        let sources = no_pk_sources(handle, &state, code, label)?;
        let raw =
            collect_no_pk_fts_batches(handle, &state, &sources, &args, &text_column, code, label)?;
        let limit = usize::try_from(args.k).map_err(|err| {
            FfiError::new(ErrorCode::InvalidArgument, format!("invalid k: {err}"))
        })?;
        let batch = merge_ranked_batches(handle, &raw, SCORE_COLUMN, limit, true, code, label)?;
        return Ok(Some(StreamHandle::Batches(vec![batch].into_iter())));
    }
    let scanner = build_fts_scanner(handle, &state, args, code, label)?;
    let stream = block_on_result(Box::pin(scanner.try_into_stream()), code, label)?;
    let stream = DataFusionStream::try_new(stream)
        .map_err(|err| FfiError::new(code, format!("{label}: {err}")))?;
    Ok(Some(StreamHandle::DataFusion(stream)))
}

pub fn try_hybrid_stream(
    handle: &DatasetHandle,
    args: &HybridSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Option<StreamHandle>> {
    let Some(state) = load_if_enabled_with_visibility(
        handle.dataset(),
        handle.mem_wal_visibility.clone(),
        code,
        label,
    )?
    else {
        return Ok(None);
    };
    let batch = build_hybrid_batch(handle, &state, args, code, label)?;
    Ok(Some(StreamHandle::Batches(vec![batch].into_iter())))
}

#[cfg(test)]
#[path = "mem_wal_search_tests.rs"]
mod tests;
