use std::collections::HashSet;
use std::sync::Arc;

use arrow::row::{RowConverter, SortField};
use arrow_array::builder::Float32Builder;
use arrow_array::{Float32Array, RecordBatch};

use crate::constants::{DISTANCE_COLUMN, SCORE_COLUMN};
use crate::error::ErrorCode;

use super::super::knn_scan::validate_knn_vector_column;
use super::super::mem_wal_replay::{primary_key_columns, MemWalReadSnapshot};
use super::super::projection;
use super::super::search::{cmp_desc_f32, distance_similarity, finite_min_max, normalize_value};
use super::super::types::DatasetHandle;
use super::super::util::{block_on_result, FfiError, FfiResult};
use super::mem_wal_search_sources::{
    assemble_ranked_columns, build_memory_rows, collect_arm_hits, collect_no_pk_arm_hits,
    collect_no_pk_fts_batches, collect_no_pk_knn_batches, convert_identity_keys, no_pk_sources,
    NoPkBatch, RankedRow,
};
use super::{
    apply_lsm_knn_options, build_fts_scanner, canonicalize_search_column, collect_lsm_batches,
    FtsSearchArgs, HybridSearchArgs, KnnSearchArgs,
};

fn projection_with_metric(base: &Arc<[String]>, metric: &str) -> Arc<[String]> {
    let mut columns: Vec<String> = base.iter().cloned().collect();
    if !columns.iter().any(|column| column == metric) {
        columns.push(metric.to_string());
    }
    columns.into()
}

type HybridRankedRow = (Vec<u8>, Option<f32>, Option<f32>, f32);

fn hybrid_output_schema(handle: &DatasetHandle) -> Arc<arrow_schema::Schema> {
    projection::build_hybrid_schema(&handle.arrow_schema)
}

#[allow(clippy::too_many_lines)]
pub(super) fn build_hybrid_batch(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    args: &HybridSearchArgs<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<RecordBatch> {
    let pk_columns = primary_key_columns(handle.dataset());
    let no_pk = pk_columns.is_empty();
    let oversample_factor = args.oversample_factor.max(1) as usize;
    let oversample = args.k.saturating_mul(oversample_factor).max(args.k);
    let vector_column = canonicalize_search_column(
        handle.dataset(),
        args.vector_column,
        "vector column",
        code,
        label,
    )?;
    validate_knn_vector_column(handle.dataset(), &vector_column, code)?;
    let vector_projection = projection_with_metric(&handle.base_projection, DISTANCE_COLUMN);
    let fts_projection = projection_with_metric(&handle.base_projection, SCORE_COLUMN);
    let fts_k = i64::try_from(oversample).map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("invalid oversample: {err}"),
        )
    })?;
    let sources = if no_pk {
        no_pk_sources(handle, state, code, label)?
    } else {
        Vec::new()
    };
    let vector_batches = if no_pk {
        let vector_args = KnnSearchArgs {
            vector_column: &vector_column,
            query_values: args.query_values,
            k: oversample,
            nprobes: args.nprobes,
            refine_factor: args.refine_factor,
            prefilter: args.prefilter,
            use_index: args.use_index,
            filter: args.filter.clone(),
            projection: Arc::clone(&vector_projection),
        };
        collect_no_pk_knn_batches(
            handle,
            state,
            &sources,
            &vector_args,
            &vector_column,
            code,
            label,
        )?
    } else {
        let query = Float32Array::from_iter_values(args.query_values.iter().copied());
        let mut vector_scanner = state
            .scanner(handle.dataset_arc(), pk_columns.clone())
            .nearest(&vector_column, &query, oversample)
            .map_err(|err| FfiError::new(code, format!("{label} vector nearest: {err}")))?;
        vector_scanner = apply_lsm_knn_options(
            vector_scanner,
            args.nprobes,
            args.refine_factor,
            code,
            label,
        )?;
        if let Some(filter) = args.filter.clone() {
            vector_scanner = vector_scanner.filter_expr(filter);
        }
        vector_scanner = vector_scanner
            .project(vector_projection.as_ref())
            .map_err(|err| FfiError::new(code, format!("{label} vector project: {err}")))?;
        block_on_result(collect_lsm_batches(&vector_scanner), code, label)?
            .into_iter()
            .enumerate()
            .map(|(source_idx, batch)| NoPkBatch { source_idx, batch })
            .collect()
    };
    let fts_batches = if no_pk {
        let text_column = canonicalize_search_column(
            handle.dataset(),
            args.text_column,
            "fts column",
            code,
            label,
        )?;
        let fts_args = FtsSearchArgs {
            text_column: &text_column,
            query: args.text_query,
            k: fts_k,
            prefilter: args.prefilter,
            filter: args.filter.clone(),
            projection: Arc::clone(&fts_projection),
        };
        collect_no_pk_fts_batches(
            handle,
            state,
            &sources,
            &fts_args,
            &text_column,
            code,
            label,
        )?
    } else {
        let fts_args = FtsSearchArgs {
            text_column: args.text_column,
            query: args.text_query,
            k: fts_k,
            prefilter: args.prefilter,
            filter: args.filter.clone(),
            projection: Arc::clone(&fts_projection),
        };
        let fts_scanner = build_fts_scanner(handle, state, fts_args, code, label)?;
        block_on_result(collect_lsm_batches(&fts_scanner), code, label)?
            .into_iter()
            .enumerate()
            .map(|(source_idx, batch)| NoPkBatch { source_idx, batch })
            .collect()
    };
    let (converter, memory_rows) = if no_pk {
        let converter = build_row_converter(handle, handle.base_projection.as_ref(), code, label)?;
        let rows = build_memory_rows(handle, &sources, &converter, code, label)?;
        (converter, rows)
    } else {
        let converter = build_row_converter(handle, &pk_columns, code, label)?;
        (converter, Vec::new())
    };
    let (vector_hits, fts_hits) = if no_pk {
        let vector_hits = collect_no_pk_arm_hits(
            handle,
            &sources,
            &memory_rows,
            &converter,
            &vector_batches,
            DISTANCE_COLUMN,
            true,
            oversample,
            code,
            label,
        )?;
        let fts_hits = collect_no_pk_arm_hits(
            handle,
            &sources,
            &memory_rows,
            &converter,
            &fts_batches,
            SCORE_COLUMN,
            false,
            oversample,
            code,
            label,
        )?;
        (vector_hits, fts_hits)
    } else {
        let vector_hits = collect_arm_hits(
            &vector_batches,
            DISTANCE_COLUMN,
            true,
            |entry| {
                convert_identity_keys(&converter, &entry.batch, &pk_columns, code, label)
                    .map(|keys| keys.into_iter().map(Some).collect())
            },
            code,
            label,
        )?;
        let fts_hits = collect_arm_hits(
            &fts_batches,
            SCORE_COLUMN,
            false,
            |entry| {
                convert_identity_keys(&converter, &entry.batch, &pk_columns, code, label)
                    .map(|keys| keys.into_iter().map(Some).collect())
            },
            code,
            label,
        )?;
        (vector_hits, fts_hits)
    };
    let (dist_min, dist_max) = finite_min_max(vector_hits.values().map(|hit| hit.value));
    let (score_min, score_max) = finite_min_max(fts_hits.values().map(|hit| hit.value));
    let mut keys: HashSet<Vec<u8>> = vector_hits.keys().cloned().collect();
    keys.extend(fts_hits.keys().cloned());
    let mut ranked: Vec<HybridRankedRow> = keys
        .into_iter()
        .map(|key| {
            let dist = vector_hits.get(&key).map(|hit| hit.value);
            let score = fts_hits.get(&key).map(|hit| hit.value);
            let mut hybrid = 0.0_f32;
            if let Some(distance) = dist {
                hybrid = args
                    .alpha
                    .mul_add(distance_similarity(distance, dist_min, dist_max), hybrid);
            }
            if let Some(score) = score {
                hybrid = (1.0 - args.alpha)
                    .mul_add(normalize_value(score, score_min, score_max), hybrid);
            }
            (key, dist, score, hybrid)
        })
        .collect();
    ranked.sort_by(|a, b| cmp_desc_f32(b.3, a.3));
    ranked.truncate(args.k);
    let schema = hybrid_output_schema(handle);
    if ranked.is_empty() {
        return Ok(RecordBatch::new_empty(schema));
    }
    let mut ranked_rows: Vec<RankedRow> = Vec::with_capacity(ranked.len());
    for (key, _, _, _) in &ranked {
        let (batch, row_idx) = if let Some(hit) = vector_hits.get(key) {
            (&vector_batches[hit.batch_idx].batch, hit.row_idx)
        } else {
            let hit = fts_hits
                .get(key)
                .ok_or_else(|| FfiError::new(code, format!("{label}: missing ranked row")))?;
            (&fts_batches[hit.batch_idx].batch, hit.row_idx)
        };
        ranked_rows.push(RankedRow { batch, row_idx });
    }
    let mut columns = assemble_ranked_columns(handle, &ranked_rows, code, label)?;
    let mut dist_builder = Float32Builder::with_capacity(ranked.len());
    let mut score_builder = Float32Builder::with_capacity(ranked.len());
    let mut hybrid_builder = Float32Builder::with_capacity(ranked.len());
    for (_, dist, score, hybrid) in &ranked {
        match dist {
            Some(value) if value.is_finite() => dist_builder.append_value(*value),
            _ => dist_builder.append_null(),
        }
        match score {
            Some(value) if value.is_finite() => score_builder.append_value(*value),
            _ => score_builder.append_null(),
        }
        if hybrid.is_finite() {
            hybrid_builder.append_value(*hybrid);
        } else {
            hybrid_builder.append_null();
        }
    }
    columns.push(Arc::new(dist_builder.finish()));
    columns.push(Arc::new(score_builder.finish()));
    columns.push(Arc::new(hybrid_builder.finish()));
    RecordBatch::try_new(schema, columns)
        .map_err(|err| FfiError::new(code, format!("{label}: hybrid batch: {err}")))
}

fn build_row_converter(
    handle: &DatasetHandle,
    identity_columns: &[String],
    code: ErrorCode,
    label: &str,
) -> FfiResult<RowConverter> {
    let mut fields = Vec::with_capacity(identity_columns.len());
    for column in identity_columns {
        let field = handle.arrow_schema.field_with_name(column).map_err(|err| {
            FfiError::new(code, format!("{label}: identity column {column}: {err}"))
        })?;
        fields.push(SortField::new(field.data_type().clone()));
    }
    RowConverter::new(fields).map_err(|err| FfiError::new(code, format!("{label}: {err}")))
}
