use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::sync::Arc;

use arrow::array::{RecordBatch, StringArray, UInt64Array};
use arrow_schema::{DataType, Field, Schema};
use lance::index::vector::{IndexFileVersion, VectorIndexParams};
use lance::index::DatasetIndexExt;
use lance::Dataset;
use lance_index::optimize::OptimizeOptions;
use lance_index::scalar::ScalarIndexParams;
use lance_index::vector::bq::{RQBuildParams, RQRotationType};
use lance_index::vector::hnsw::builder::HnswBuildParams;
use lance_index::vector::ivf::IvfBuildParams;
use lance_index::vector::pq::PQBuildParams;
use lance_index::vector::sq::builder::SQBuildParams;
use lance_index::IndexType;
use lance_linalg::distance::DistanceType;
use serde::{Deserialize, Serialize};

use crate::error::ErrorCode;
use crate::runtime;

use super::outcome;
use super::output::{to_c_handle, to_c_status, write_metrics_json};
use super::types::{SchemaHandle, StreamHandle};
use super::util::{
    block_on_result, canonicalize_lance_field_path, commit_dataset_error, cstr_to_str,
    dataset_handle, dataset_handle_mut, free_owned_list_with_len, narrow_fragment_id,
    parse_options_json, resolve_field_paths, runtime_error, to_c_pointer_with_len_tracked,
    to_c_strings_checked, FfiError, FfiResult, ListProducer, OwnedList,
};

const SCALAR_INDEXED_COLUMNS_LIST: ListProducer =
    ListProducer::new("lance_free_scalar_indexed_columns");

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct OptimizeIndexOptionsInput {
    mode: Option<String>,
    retrain: Option<bool>,
    num_indices_to_merge: Option<usize>,
}

#[derive(Debug, Serialize)]
struct OptimizeIndexMetricsOutput {
    index_name: String,
    mode: String,
    retrain: bool,
    num_indices_to_merge: Option<usize>,
}

#[no_mangle]
pub unsafe extern "C" fn lance_get_index_list_schema(dataset: *mut c_void) -> *mut c_void {
    ffi_guard!({ to_c_handle(get_index_list_schema_inner(dataset)) })
}

fn get_index_list_schema_inner(dataset: *mut c_void) -> FfiResult<SchemaHandle> {
    let _ = unsafe { dataset_handle(dataset)? };
    Ok(index_list_schema())
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_index_list_stream(dataset: *mut c_void) -> *mut c_void {
    ffi_guard!({ to_c_handle(create_index_list_stream_inner(dataset)) })
}

fn create_index_list_stream_inner(dataset: *mut c_void) -> FfiResult<StreamHandle> {
    let handle = unsafe { dataset_handle(dataset)? };

    let dataset = handle.dataset.as_ref().clone();
    let descs = block_on_result(
        async { dataset.describe_indices(None).await },
        ErrorCode::DatasetDescribeIndices,
        "dataset describe_indices",
    )?;

    let mut index_names = Vec::with_capacity(descs.len());
    let mut index_types = Vec::with_capacity(descs.len());
    let mut fields = Vec::with_capacity(descs.len());
    let mut rows_indexed = Vec::with_capacity(descs.len());
    let mut details: Vec<Option<String>> = Vec::with_capacity(descs.len());

    let fragments = DatasetFragments::collect(&dataset);
    let dataset_total_rows = match runtime::block_on(async { dataset.count_rows(None).await }) {
        Ok(Ok(v)) => u64::try_from(v).unwrap_or(u64::MAX),
        _ => u64::MAX,
    };

    for d in descs {
        index_names.push(d.name().to_string());
        index_types.push(d.index_type().to_string());

        let cols = resolve_field_paths(
            dataset.schema(),
            d.field_ids(),
            ErrorCode::DatasetDescribeIndices,
            INDEX_LIST_FIELD_PATH_ENTRY,
        )?;
        fields.push(cols.join(","));

        rows_indexed.push(estimate_rows_indexed(
            dataset_total_rows,
            &fragments,
            d.as_ref(),
        ));
        match d.details() {
            Ok(v) => details.push(Some(v)),
            Err(_) => details.push(None),
        }
    }

    let schema = index_list_schema();
    let batch = RecordBatch::try_new(
        schema,
        vec![
            Arc::new(StringArray::from(index_names)),
            Arc::new(StringArray::from(index_types)),
            Arc::new(StringArray::from(fields)),
            Arc::new(UInt64Array::from(rows_indexed)),
            Arc::new(StringArray::from(details)),
        ],
    )
    .map_err(|err| {
        FfiError::new(
            ErrorCode::IndexStreamCreate,
            format!("index list batch: {err}"),
        )
    })?;

    Ok(StreamHandle::Batches(vec![batch].into_iter()))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_scalar_indexed_columns(
    dataset: *mut c_void,
    out_len: *mut usize,
) -> *mut *mut c_char {
    ffi_guard!({
        to_c_pointer_with_len_tracked(
            out_len,
            "indexed columns",
            SCALAR_INDEXED_COLUMNS_LIST,
            || list_scalar_indexed_columns_inner(dataset),
            |cols| OwnedList::new(cols.into_iter().map(CString::into_raw).collect()),
        )
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_scalar_indexed_columns(ptr: *mut *mut c_char, len: usize) {
    ffi_guard!({
        unsafe {
            free_owned_list_with_len(ptr, if ptr.is_null() { 0 } else { len }, |item| {
                if !item.is_null() {
                    drop(std::ffi::CString::from_raw(*item));
                }
            });
        }
    });
}

fn list_scalar_indexed_columns_inner(dataset: *mut c_void) -> FfiResult<Vec<CString>> {
    let handle = unsafe { dataset_handle(dataset)? };
    let dataset = handle.dataset.as_ref().clone();

    let descs = block_on_result(
        async { dataset.describe_indices(None).await },
        ErrorCode::DatasetDescribeIndices,
        "dataset describe_indices",
    )?;

    let schema = dataset.schema();
    let mut cols = Vec::new();
    for d in descs {
        let idx_type = d.index_type().to_string();
        let normalized = normalize_index_type(&idx_type);
        if is_vector_index_type(&normalized) {
            continue;
        }
        cols.extend(resolve_field_paths(
            schema,
            d.field_ids(),
            ErrorCode::DatasetDescribeIndices,
            SCALAR_INDEXED_COLUMNS_ENTRY,
        )?);
    }
    to_c_strings_checked(
        cols,
        "lance_dataset_list_scalar_indexed_columns column name",
    )
}

struct DatasetFragments {
    ids: roaring::RoaringBitmap,
    rows: std::collections::HashMap<u32, u64>,
    every_id_fits: bool,
}

impl DatasetFragments {
    fn collect(dataset: &Dataset) -> Self {
        let mut ids = roaring::RoaringBitmap::new();
        let mut rows = std::collections::HashMap::new();
        let mut every_id_fits = true;
        for frag in dataset.get_fragments() {
            let Some(frag_id) = narrow_fragment_id(frag.id()) else {
                every_id_fits = false;
                continue;
            };
            ids.insert(frag_id);
            if let Some(count) = frag.metadata().num_rows() {
                if let Ok(count) = u64::try_from(count) {
                    rows.insert(frag_id, count);
                }
            }
        }
        Self {
            ids,
            rows,
            every_id_fits,
        }
    }
}

fn estimate_rows_indexed(
    dataset_total_rows: u64,
    fragments: &DatasetFragments,
    desc: &dyn lance_index::IndexDescription,
) -> u64 {
    let mut bitmap = roaring::RoaringBitmap::new();
    for meta in desc.metadata() {
        if let Some(b) = &meta.fragment_bitmap {
            bitmap |= b;
        }
    }
    if bitmap.is_empty() {
        if desc.metadata().iter().all(|m| {
            m.fragment_bitmap
                .as_ref()
                .is_some_and(roaring::RoaringBitmap::is_empty)
        }) {
            return 0;
        }
        return desc.rows_indexed();
    }

    estimate_rows_indexed_from_bitmap(dataset_total_rows, fragments, &bitmap, desc.rows_indexed())
}

fn estimate_rows_indexed_from_bitmap(
    dataset_total_rows: u64,
    fragments: &DatasetFragments,
    bitmap: &roaring::RoaringBitmap,
    fallback_rows_indexed: u64,
) -> u64 {
    if fragments.every_id_fits && dataset_total_rows != u64::MAX && *bitmap == fragments.ids {
        return dataset_total_rows;
    }

    let mut total = 0u64;
    for frag_id in bitmap {
        if let Some(rows) = fragments.rows.get(&frag_id) {
            total = total.saturating_add(*rows);
        }
    }
    if total > 0 {
        total
    } else {
        fallback_rows_indexed
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_create_index(
    dataset: *mut c_void,
    index_name: *const c_char,
    columns: *const *const c_char,
    columns_len: usize,
    index_type: *const c_char,
    params_json: *const c_char,
    replace: u8,
    train: u8,
) -> i32 {
    ffi_guard!({
        to_c_status(dataset_create_index_inner(DatasetCreateIndexArgs {
            dataset,
            index_name,
            columns,
            columns_len,
            index_type,
            params_json,
            replace,
            train,
        }))
    })
}

#[derive(Clone, Copy)]
struct DatasetCreateIndexArgs {
    dataset: *mut c_void,
    index_name: *const c_char,
    columns: *const *const c_char,
    columns_len: usize,
    index_type: *const c_char,
    params_json: *const c_char,
    replace: u8,
    train: u8,
}

fn dataset_create_index_inner(args: DatasetCreateIndexArgs) -> FfiResult<()> {
    let DatasetCreateIndexArgs {
        dataset,
        index_name,
        columns,
        columns_len,
        index_type,
        params_json,
        replace,
        train,
    } = args;
    let handle = unsafe { dataset_handle_mut(dataset)? };

    if columns_len == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "columns must be non-empty",
        ));
    }
    if columns.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "columns is null with non-zero length",
        ));
    }

    let index_type = unsafe { cstr_to_str(index_type, "index_type")? };
    let index_type_norm = normalize_index_type(index_type);
    let params_json = if params_json.is_null() {
        None
    } else {
        let s = unsafe { cstr_to_str(params_json, "params_json")? };
        if s.is_empty() {
            None
        } else {
            Some(s.to_string())
        }
    };

    let columns = unsafe { super::util::optional_cstr_array(columns, columns_len, "columns")? };
    if columns.len() != 1 {
        return Err(FfiError::new(
            ErrorCode::DatasetCreateIndex,
            "only single-column indices are supported",
        ));
    }

    let index_name = if index_name.is_null() {
        None
    } else {
        let s = unsafe { cstr_to_str(index_name, "index_name")? };
        if s.is_empty() {
            None
        } else {
            Some(s.to_string())
        }
    };

    let canonical_columns = canonicalize_index_columns(handle.dataset().schema(), &columns)?;

    let (lance_index_type, params) = build_index_params(&index_type_norm, params_json.as_deref())?;

    let mut ds: Dataset = handle.dataset.as_ref().clone();
    let replace = replace != 0;
    let train = train != 0;

    let (ds, outcome) = run_with_large_stack(move || {
        let outcome = runtime::block_on(async {
            let cols: [&str; 1] = [canonical_columns[0].as_str()];
            let mut builder = ds.create_index_builder(&cols, lance_index_type, params.as_ref());
            if let Some(name) = index_name {
                builder = builder.name(name);
            }
            builder.replace(replace).train(train).await
        });
        (ds, outcome.map_err(runtime_error))
    })?;

    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetCreateIndex,
        "dataset create_index",
    )
    .map(|_| ())
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_drop_index(
    dataset: *mut c_void,
    index_name: *const c_char,
) -> i32 {
    ffi_guard!({ to_c_status(dataset_drop_index_inner(dataset, index_name)) })
}

fn dataset_drop_index_inner(dataset: *mut c_void, index_name: *const c_char) -> FfiResult<()> {
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let index_name = unsafe { cstr_to_str(index_name, "index_name")? };
    if index_name.is_empty() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "index_name must be non-empty",
        ));
    }

    let mut ds: Dataset = handle.dataset.as_ref().clone();
    let outcome =
        runtime::block_on(async { ds.drop_index(index_name).await }).map_err(runtime_error);
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetDropIndex,
        "dataset drop_index",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_optimize_index_with_options(
    dataset: *mut c_void,
    index_name: *const c_char,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                dataset_optimize_index_with_options_inner(
                    dataset,
                    index_name,
                    options_json,
                    out_metrics_json,
                    false,
                )
            }),
        )
    })
}

#[derive(Debug)]
pub(super) struct OptimizeIndexMode {
    pub(super) name: String,
    pub(super) options: OptimizeOptions,
    pub(super) retrain: bool,
    pub(super) num_indices_to_merge: Option<usize>,
}

pub(super) fn resolve_optimize_index_mode(
    mode: &str,
    num_indices_to_merge: Option<usize>,
) -> FfiResult<OptimizeIndexMode> {
    let invalid = |message: String| FfiError::new(ErrorCode::InvalidArgument, message);
    match mode {
        "append" => {
            if num_indices_to_merge.is_some() {
                return Err(invalid(String::from(
                    "num_indices_to_merge is only valid for mode='merge'",
                )));
            }
            Ok(OptimizeIndexMode {
                name: String::from("append"),
                options: OptimizeOptions::append(),
                retrain: false,
                num_indices_to_merge: Some(0),
            })
        }
        "merge" => {
            let num = num_indices_to_merge.unwrap_or(1);
            if num == 0 {
                return Err(invalid(String::from(
                    "num_indices_to_merge must be > 0 for mode='merge'",
                )));
            }
            Ok(OptimizeIndexMode {
                name: String::from("merge"),
                options: OptimizeOptions::merge(num),
                retrain: false,
                num_indices_to_merge: Some(num),
            })
        }
        "retrain" => {
            if num_indices_to_merge.is_some() {
                return Err(invalid(String::from(
                    "num_indices_to_merge is invalid for mode='retrain'",
                )));
            }
            Ok(OptimizeIndexMode {
                name: String::from("retrain"),
                options: OptimizeOptions::retrain(),
                retrain: true,
                num_indices_to_merge: None,
            })
        }
        other => Err(invalid(format!("unsupported optimize mode: {other}"))),
    }
}

fn parse_optimize_index_options_json(
    options_json: *const c_char,
    legacy_retrain: bool,
) -> FfiResult<(OptimizeOptions, String, bool, Option<usize>)> {
    let input: OptimizeIndexOptionsInput =
        unsafe { parse_options_json(options_json, "optimize_index") }?;

    let mode = if let Some(mode) = input.mode.as_ref() {
        mode.trim().to_ascii_lowercase()
    } else if input.retrain.unwrap_or(false) || legacy_retrain {
        String::from("retrain")
    } else {
        String::from("append")
    };
    let resolved = resolve_optimize_index_mode(&mode, input.num_indices_to_merge)?;

    Ok((
        resolved.options,
        resolved.name,
        resolved.retrain,
        resolved.num_indices_to_merge,
    ))
}

fn dataset_optimize_index_with_options_inner(
    dataset: *mut c_void,
    index_name: *const c_char,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
    legacy_retrain: bool,
) -> FfiResult<()> {
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let index_name = unsafe { cstr_to_str(index_name, "index_name")? };
    if index_name.is_empty() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "index_name must be non-empty",
        ));
    }
    let index_name_owned = index_name.to_string();

    let (mut options, mode, retrain, num_indices_to_merge) =
        parse_optimize_index_options_json(options_json, legacy_retrain)?;
    options = options.index_names(vec![index_name_owned.clone()]);

    let mut ds: Dataset = handle.dataset.as_ref().clone();
    let (ds, outcome) = run_with_large_stack(move || {
        let outcome = runtime::block_on(async { ds.optimize_indices(&options).await });
        (ds, outcome.map_err(runtime_error))
    })?;
    commit_dataset_error(
        handle,
        ds,
        outcome,
        ErrorCode::DatasetOptimizeIndices,
        "dataset optimize_indices",
    )?;
    let metrics = OptimizeIndexMetricsOutput {
        index_name: index_name_owned,
        mode,
        retrain,
        num_indices_to_merge,
    };

    write_metrics_json(
        &metrics,
        out_metrics_json,
        "optimize_index metrics_json",
        ErrorCode::DatasetOptimizeIndices,
    )
}

pub(super) fn normalize_index_type(index_type: &str) -> String {
    index_type
        .trim()
        .to_ascii_uppercase()
        .replace(['-', ' '], "_")
}

fn canonicalize_index_columns(
    schema: &lance_core::datatypes::Schema,
    columns: &[String],
) -> FfiResult<Vec<String>> {
    columns
        .iter()
        .map(|column| canonicalize_lance_field_path(schema, column, "index column"))
        .collect()
}

pub(super) fn build_index_params(
    index_type: &str,
    params_json: Option<&str>,
) -> FfiResult<(IndexType, Box<dyn lance_index::IndexParams + Send + Sync>)> {
    if is_vector_index_type(index_type) {
        let params = build_vector_params(index_type, params_json)?;
        return Ok((IndexType::Vector, Box::new(params)));
    }

    let scalar_type = match index_type {
        "BTREE" => IndexType::BTree,
        "BITMAP" => IndexType::Bitmap,
        "ZONEMAP" => IndexType::ZoneMap,
        "BLOOMFILTER" | "BLOOM_FILTER" => IndexType::BloomFilter,
        "INVERTED" => IndexType::Inverted,
        "NGRAM" | "N_GRAM" => IndexType::NGram,
        "LABELLIST" | "LABEL_LIST" => IndexType::LabelList,
        other => {
            return Err(FfiError::new(
                ErrorCode::DatasetCreateIndex,
                format!("unsupported index_type: {other}"),
            ))
        }
    };

    let mut params = ScalarIndexParams::for_builtin(scalar_type.try_into().map_err(|err| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("scalar index type: {err}"),
        )
    })?);
    if let Some(json) = params_json {
        reject_unknown_scalar_params(index_type, json)?;
        params.params = Some(json.to_string());
    } else if scalar_type == IndexType::Inverted {
        params.params =
            Some(r#"{"base_tokenizer":"simple","language":"English","stem":false}"#.to_string());
    }
    Ok((scalar_type, Box::new(params)))
}

pub(super) fn is_vector_index_type(index_type: &str) -> bool {
    matches!(
        index_type,
        "IVF_FLAT"
            | "IVF_PQ"
            | "IVF_SQ"
            | "IVF_RQ"
            | "IVF_HNSW_FLAT"
            | "IVF_HNSW_PQ"
            | "IVF_HNSW_SQ"
            | "IVF_HNSW_RQ"
    )
}

const VECTOR_COMMON_PARAMS: &[&str] =
    &["metric_type", "runtime_hints", "skip_transpose", "version"];

const IVF_ALLOWED_PARAMS: &[&str] = &[
    "ivf_max_iters",
    "ivf_sample_rate",
    "num_partitions",
    "shuffle_partition_batches",
    "shuffle_partition_concurrency",
    "streaming_coreset_rate",
    "streaming_refine_passes",
    "streaming_sample_rate",
    "target_partition_size",
];

const PQ_ALLOWED_PARAMS: &[&str] = &[
    "max_iterations",
    "num_bits",
    "num_sub_vectors",
    "pq_kmeans_redos",
    "pq_sample_rate",
];

const SQ_ALLOWED_PARAMS: &[&str] = &["num_bits", "sample_rate"];

const HNSW_ALLOWED_PARAMS: &[&str] = &[
    "hnsw_ef_construction",
    "hnsw_m",
    "hnsw_max_level",
    "hnsw_prefetch_distance",
];

const RQ_ALLOWED_PARAMS: &[&str] = &["num_bits", "rotation_type"];

fn allowed_vector_params(index_type: &str) -> Option<Vec<&'static str>> {
    let mut allowed = VECTOR_COMMON_PARAMS.to_vec();
    match index_type {
        "IVF_FLAT" => {}
        "IVF_PQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(PQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_SQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(SQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_RQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(RQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_HNSW_FLAT" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(HNSW_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_HNSW_PQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(HNSW_ALLOWED_PARAMS);
            allowed.extend_from_slice(PQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_HNSW_SQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(HNSW_ALLOWED_PARAMS);
            allowed.extend_from_slice(SQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        "IVF_HNSW_RQ" => {
            allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
            allowed.extend_from_slice(HNSW_ALLOWED_PARAMS);
            allowed.extend_from_slice(RQ_ALLOWED_PARAMS);
            return Some(allowed);
        }
        _ => return None,
    }
    allowed.extend_from_slice(IVF_ALLOWED_PARAMS);
    Some(allowed)
}

fn reject_unknown_vector_params(
    index_type: &str,
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<()> {
    let Some(allowed) = allowed_vector_params(index_type) else {
        return Ok(());
    };
    let mut unknown: Vec<&str> = params
        .keys()
        .map(String::as_str)
        .filter(|key| !allowed.contains(key))
        .collect();
    if unknown.is_empty() {
        return Ok(());
    }
    unknown.sort_unstable();
    Err(FfiError::new(
        ErrorCode::DatasetCreateIndex,
        format!(
            "unsupported {index_type} vector index param(s): {}",
            unknown.join(", ")
        ),
    ))
}

const SCALAR_INDEX_ALLOWED_PARAMS: &[(&str, &[&str])] = &[
    ("BITMAP", &["shard_id"]),
    ("BLOOMFILTER", &["number_of_items", "probability"]),
    ("BLOOM_FILTER", &["number_of_items", "probability"]),
    ("BTREE", &["range_id", "zone_size"]),
    (
        "INVERTED",
        &[
            "analyzer",
            "ascii_folding",
            "base_tokenizer",
            "block_size",
            "custom_stop_words",
            "document_granularity",
            "format_version",
            "index_operators",
            "language",
            "lance_tokenizer",
            "lower_case",
            "max_ngram_length",
            "max_token_length",
            "memory_limit",
            "min_ngram_length",
            "num_workers",
            "prefix_only",
            "preserve_original",
            "remove_stop_words",
            "split_identifiers",
            "split_on_numerics",
            "stem",
            "with_position",
        ],
    ),
    ("LABELLIST", &[]),
    ("LABEL_LIST", &[]),
    ("NGRAM", &[]),
    ("N_GRAM", &[]),
    (
        "ZONEMAP",
        &["rows_per_zone", "store_null_bitmap", "use_seeds"],
    ),
];

fn allowed_scalar_params(index_type: &str) -> Option<&'static [&'static str]> {
    SCALAR_INDEX_ALLOWED_PARAMS
        .iter()
        .find(|(name, _)| *name == index_type)
        .map(|(_, allowed)| *allowed)
}

fn reject_unknown_scalar_params(index_type: &str, params_json: &str) -> FfiResult<()> {
    let Some(allowed) = allowed_scalar_params(index_type) else {
        return Ok(());
    };
    let value: serde_json::Value = serde_json::from_str(params_json).map_err(|err| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("params_json for {index_type} index is not valid json: {err}"),
        )
    })?;
    let serde_json::Value::Object(params) = value else {
        return Err(FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("params_json for {index_type} index must be a JSON object"),
        ));
    };
    let mut unknown: Vec<&str> = params
        .keys()
        .map(String::as_str)
        .filter(|key| !allowed.contains(key))
        .collect();
    if unknown.is_empty() {
        return Ok(());
    }
    unknown.sort_unstable();
    Err(FfiError::new(
        ErrorCode::DatasetCreateIndex,
        format!(
            "unsupported {index_type} scalar index param(s): {}",
            unknown.join(", ")
        ),
    ))
}

fn read_string_param<'a>(
    params: &'a serde_json::Map<String, serde_json::Value>,
    name: &str,
) -> FfiResult<Option<&'a str>> {
    let Some(value) = params.get(name) else {
        return Ok(None);
    };
    value.as_str().map(Some).ok_or_else(|| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("vector index param {name} must be a string, got {value}"),
        )
    })
}

fn read_param<T>(
    params: &serde_json::Map<String, serde_json::Value>,
    name: &str,
    max: u64,
) -> FfiResult<Option<T>>
where
    T: TryFrom<u64>,
{
    let Some(value) = params.get(name) else {
        return Ok(None);
    };
    let raw = value.as_u64().ok_or_else(|| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("vector index param {name} must be a non-negative integer, got {value}"),
        )
    })?;
    T::try_from(raw).map(Some).map_err(|_| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("vector index param {name} out of range 0..={max}, got {raw}"),
        )
    })
}

fn parse_hnsw_params(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<HnswBuildParams> {
    let mut hnsw = HnswBuildParams::default();
    if let Some(v) = read_param::<usize>(params, "hnsw_m", u64::MAX)? {
        hnsw.m = v;
    }
    if let Some(v) = read_param::<usize>(params, "hnsw_ef_construction", u64::MAX)? {
        hnsw.ef_construction = v;
    }
    if let Some(v) = read_param::<u16>(params, "hnsw_max_level", u64::from(u16::MAX))? {
        hnsw.max_level = v;
    }
    hnsw.prefetch_distance = match params.get("hnsw_prefetch_distance") {
        None => hnsw.prefetch_distance,
        Some(serde_json::Value::Null) => None,
        Some(_) => read_param::<usize>(params, "hnsw_prefetch_distance", u64::MAX)?,
    };
    Ok(hnsw)
}

fn read_bool_param(
    params: &serde_json::Map<String, serde_json::Value>,
    name: &str,
) -> FfiResult<Option<bool>> {
    let Some(value) = params.get(name) else {
        return Ok(None);
    };
    value.as_bool().map(Some).ok_or_else(|| {
        FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("vector index param {name} must be a boolean, got {value}"),
        )
    })
}

fn read_runtime_hints(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<HashMap<String, String>> {
    let Some(value) = params.get("runtime_hints") else {
        return Ok(HashMap::new());
    };
    let serde_json::Value::Object(hints) = value else {
        return Err(FfiError::new(
            ErrorCode::DatasetCreateIndex,
            format!("vector index param runtime_hints must be a JSON object, got {value}"),
        ));
    };
    let mut out = HashMap::with_capacity(hints.len());
    for (key, value) in hints {
        let Some(text) = value.as_str() else {
            return Err(FfiError::new(
                ErrorCode::DatasetCreateIndex,
                format!("runtime_hints.{key} must be a string, got {value}"),
            ));
        };
        out.insert(key.clone(), text.to_string());
    }
    Ok(out)
}

fn parse_ivf_params(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<IvfBuildParams> {
    let num_partitions = read_param::<usize>(params, "num_partitions", u64::MAX)?;
    let target_partition_size = read_param::<usize>(params, "target_partition_size", u64::MAX)?;
    let mut ivf = match (num_partitions, target_partition_size) {
        (Some(num_partitions), Some(target_partition_size)) => {
            let mut ivf = IvfBuildParams::new(num_partitions);
            ivf.target_partition_size = Some(target_partition_size);
            ivf
        }
        (Some(num_partitions), None) => IvfBuildParams::new(num_partitions),
        (None, Some(target_partition_size)) => {
            IvfBuildParams::with_target_partition_size(target_partition_size)
        }
        (None, None) => IvfBuildParams::new(256),
    };
    if let Some(value) = read_param::<usize>(params, "ivf_max_iters", u64::MAX)? {
        ivf.max_iters = value;
    }
    if let Some(value) = read_param::<usize>(params, "ivf_sample_rate", u64::MAX)? {
        ivf.sample_rate = value;
    }
    if let Some(value) = read_param::<usize>(params, "streaming_sample_rate", u64::MAX)? {
        ivf.streaming_sample_rate = Some(value);
    }
    if let Some(value) = read_param::<usize>(params, "streaming_coreset_rate", u64::MAX)? {
        ivf.streaming_coreset_rate = Some(value);
    }
    if let Some(value) = read_param::<usize>(params, "streaming_refine_passes", u64::MAX)? {
        ivf.streaming_refine_passes = value;
    }
    if let Some(value) = read_param::<usize>(params, "shuffle_partition_batches", u64::MAX)? {
        ivf.shuffle_partition_batches = value;
    }
    if let Some(value) = read_param::<usize>(params, "shuffle_partition_concurrency", u64::MAX)? {
        ivf.shuffle_partition_concurrency = value;
    }
    Ok(ivf)
}

fn parse_pq_params(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<PQBuildParams> {
    let mut pq = PQBuildParams::default();
    let num_bits = read_param::<u8>(params, "num_bits", u64::from(u8::MAX))?.unwrap_or(8);
    pq.num_bits = usize::from(num_bits);
    if let Some(value) = read_param::<usize>(params, "num_sub_vectors", u64::MAX)? {
        pq.num_sub_vectors = value;
    }
    if let Some(value) = read_param::<usize>(params, "max_iterations", u64::MAX)? {
        pq.max_iters = value;
    }
    if let Some(value) = read_param::<usize>(params, "pq_sample_rate", u64::MAX)? {
        pq.sample_rate = value;
    }
    if let Some(value) = read_param::<usize>(params, "pq_kmeans_redos", u64::MAX)? {
        pq.kmeans_redos = value;
    }
    Ok(pq)
}

fn parse_sq_params(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<SQBuildParams> {
    let mut sq = SQBuildParams::default();
    if let Some(value) = read_param::<u16>(params, "num_bits", u64::from(u16::MAX))? {
        sq.num_bits = value;
    }
    if let Some(value) = read_param::<usize>(params, "sample_rate", u64::MAX)? {
        sq.sample_rate = value;
    }
    Ok(sq)
}

fn parse_rq_params(
    params: &serde_json::Map<String, serde_json::Value>,
) -> FfiResult<RQBuildParams> {
    let num_bits = read_param::<u8>(params, "num_bits", u64::from(u8::MAX))?.unwrap_or(8);
    let rotation_type = match read_string_param(params, "rotation_type")? {
        None => RQRotationType::default(),
        Some(value) => value.parse::<RQRotationType>().map_err(|err| {
            FfiError::new(
                ErrorCode::DatasetCreateIndex,
                format!("rotation_type: {err}"),
            )
        })?,
    };
    Ok(RQBuildParams::with_rotation_type(num_bits, rotation_type))
}

fn build_vector_params(
    index_type: &str,
    params_json: Option<&str>,
) -> FfiResult<VectorIndexParams> {
    let mut params = serde_json::Map::<String, serde_json::Value>::new();
    if let Some(json) = params_json {
        let v: serde_json::Value = serde_json::from_str(json).map_err(|err| {
            FfiError::new(
                ErrorCode::DatasetCreateIndex,
                format!("params_json is not valid json: {err}"),
            )
        })?;
        if let serde_json::Value::Object(m) = v {
            params = m;
        } else {
            return Err(FfiError::new(
                ErrorCode::DatasetCreateIndex,
                "params_json must be a JSON object",
            ));
        }
    }

    reject_unknown_vector_params(index_type, &params)?;

    let metric = read_string_param(&params, "metric_type")?.unwrap_or("l2");
    let metric_type = DistanceType::try_from(metric).map_err(|err| {
        FfiError::new(ErrorCode::DatasetCreateIndex, format!("metric_type: {err}"))
    })?;

    let version = read_string_param(&params, "version")?.unwrap_or("v3");
    let version = IndexFileVersion::try_from(version)
        .map_err(|err| FfiError::new(ErrorCode::DatasetCreateIndex, format!("version: {err}")))?;
    let skip_transpose = read_bool_param(&params, "skip_transpose")?.unwrap_or(false);
    let runtime_hints = read_runtime_hints(&params)?;
    let ivf = parse_ivf_params(&params)?;

    let mut out = match index_type {
        "IVF_FLAT" => VectorIndexParams::with_ivf_flat_params(metric_type, ivf),
        "IVF_PQ" => {
            let pq = parse_pq_params(&params)?;
            VectorIndexParams::with_ivf_pq_params(metric_type, ivf, pq)
        }
        "IVF_RQ" => {
            let rq = parse_rq_params(&params)?;
            VectorIndexParams::with_ivf_rq_params(metric_type, ivf, rq)
        }
        "IVF_SQ" => {
            let sq = parse_sq_params(&params)?;
            VectorIndexParams::with_ivf_sq_params(metric_type, ivf, sq)
        }
        "IVF_HNSW_FLAT" => {
            let hnsw = parse_hnsw_params(&params)?;
            VectorIndexParams::ivf_hnsw(metric_type, ivf, hnsw)
        }
        "IVF_HNSW_PQ" => {
            let hnsw = parse_hnsw_params(&params)?;
            let pq = parse_pq_params(&params)?;
            VectorIndexParams::with_ivf_hnsw_pq_params(metric_type, ivf, hnsw, pq)
        }
        "IVF_HNSW_SQ" => {
            let hnsw = parse_hnsw_params(&params)?;
            let sq = parse_sq_params(&params)?;
            VectorIndexParams::with_ivf_hnsw_sq_params(metric_type, ivf, hnsw, sq)
        }
        "IVF_HNSW_RQ" => {
            let hnsw = parse_hnsw_params(&params)?;
            let rq = parse_rq_params(&params)?;
            VectorIndexParams::with_ivf_hnsw_rq_params(metric_type, ivf, hnsw, rq)
        }
        other => {
            return Err(FfiError::new(
                ErrorCode::DatasetCreateIndex,
                format!("unsupported vector index_type: {other}"),
            ))
        }
    };

    out.version(version);
    out.skip_transpose = skip_transpose;
    out.runtime_hints = runtime_hints;
    Ok(out)
}

pub(super) fn run_with_large_stack<T>(f: impl FnOnce() -> T + Send + 'static) -> FfiResult<T>
where
    T: Send + 'static,
{
    const STACK_SIZE: usize = 32 * 1024 * 1024;
    let handle = std::thread::Builder::new()
        .name("lance_duckdb_index".to_string())
        .stack_size(STACK_SIZE)
        .spawn(f)
        .map_err(|err| FfiError::new(ErrorCode::Runtime, format!("spawn: {err}")))?;
    handle
        .join()
        .map_err(|_| FfiError::new(ErrorCode::Runtime, "thread panicked"))
}

fn index_list_schema() -> SchemaHandle {
    let schema = Schema::new(vec![
        Field::new("index_name", DataType::Utf8, false),
        Field::new("index_type", DataType::Utf8, false),
        Field::new("fields", DataType::Utf8, false),
        Field::new("rows_indexed", DataType::UInt64, false),
        Field::new("details", DataType::Utf8, true),
    ]);
    Arc::new(schema)
}

const INDEX_LIST_FIELD_PATH_ENTRY: &str = "lance_create_index_list_stream";
const SCALAR_INDEXED_COLUMNS_ENTRY: &str = "lance_dataset_list_scalar_indexed_columns";

#[cfg(test)]
pub(super) const INDEX_LIST_COLUMNS: [super::test_support::ExpectedField<'static>; 5] = [
    ("index_name", DataType::Utf8, false),
    ("index_type", DataType::Utf8, false),
    ("fields", DataType::Utf8, false),
    ("rows_indexed", DataType::UInt64, false),
    ("details", DataType::Utf8, true),
];

#[cfg(test)]
mod tests {
    use super::super::arrow_export::{lance_free_batch, lance_free_schema};
    use super::super::stream::{lance_close_stream, lance_stream_next};
    use super::super::test_support::{
        assert_schema_fields, close_dataset, write_numbered_rows_dataset,
    };
    use super::super::types::{DatasetHandle, SchemaHandle};
    use super::*;
    use arrow::array::Array;
    use arrow_schema::{DataType, Field as ArrowField, Fields, Schema as ArrowSchema};
    use lance::index::vector::StageParams;
    use lance_core::datatypes::Schema as LanceSchema;

    fn dataset_with_fragment_id(dataset: *mut c_void, fragment_id: u64) -> Dataset {
        let handle = unsafe { &*(dataset as *const DatasetHandle) };
        let mut manifest = (*handle.dataset.manifest).clone();
        let mut fragments = (*manifest.fragments).clone();
        fragments[0].id = fragment_id;
        manifest.fragments = Arc::new(fragments);
        let mut changed = (*handle.dataset).clone();
        changed.manifest = Arc::new(manifest);
        changed
    }

    fn nested_schema() -> lance_core::datatypes::Schema {
        let arrow = ArrowSchema::new(vec![
            ArrowField::new(
                "left_struct",
                DataType::Struct(Fields::from(vec![ArrowField::new(
                    "value",
                    DataType::Int32,
                    true,
                )])),
                true,
            ),
            ArrowField::new(
                "right_struct",
                DataType::Struct(Fields::from(vec![ArrowField::new(
                    "value",
                    DataType::Int32,
                    true,
                )])),
                true,
            ),
            ArrowField::new(
                "dotted",
                DataType::Struct(Fields::from(vec![ArrowField::new(
                    "literal.dot",
                    DataType::Int32,
                    true,
                )])),
                true,
            ),
        ]);
        let mut schema = lance_core::datatypes::Schema::try_from(&arrow).unwrap();
        schema.set_field_id(None);
        schema
    }

    #[test]
    fn canonicalizes_nested_index_columns() {
        let schema = nested_schema();

        assert_eq!(
            canonicalize_lance_field_path(&schema, "left_struct.value", "index column").unwrap(),
            "left_struct.value"
        );
        assert_eq!(
            canonicalize_lance_field_path(&schema, "right_struct.value", "index column").unwrap(),
            "right_struct.value"
        );
        assert_eq!(
            canonicalize_lance_field_path(&schema, "dotted.`literal.dot`", "index column").unwrap(),
            "dotted.`literal.dot`"
        );
    }

    #[test]
    fn canonicalizes_case_insensitive_index_columns() {
        let schema = nested_schema();

        assert_eq!(
            canonicalize_lance_field_path(&schema, "LEFT_STRUCT.VALUE", "index column").unwrap(),
            "left_struct.value"
        );
        assert_eq!(
            canonicalize_lance_field_path(&schema, "DOTTED.`LITERAL.DOT`", "index column").unwrap(),
            "dotted.`literal.dot`"
        );
    }

    #[test]
    fn rejects_ambiguous_leaf_without_parent_path() {
        let schema = nested_schema();
        let err = canonicalize_lance_field_path(&schema, "value", "index column").unwrap_err();

        assert!(err.message.contains("index column not found"));
    }

    #[test]
    fn rejects_null_out_len() {
        let columns = unsafe {
            lance_dataset_list_scalar_indexed_columns(std::ptr::null_mut(), std::ptr::null_mut())
        };

        assert!(columns.is_null());
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
    }

    fn unresolved_field_id(schema: &LanceSchema) -> u32 {
        let next = schema.max_field_id().unwrap_or(-1) + 1;
        u32::try_from(next).expect("field ids fit in u32")
    }

    #[test]
    fn index_list_rejects_index_field_ids_missing_from_the_dataset_schema() {
        let schema = nested_schema();
        let good = u32::try_from(schema.fields[0].id).expect("field ids fit in u32");
        let missing = unresolved_field_id(&schema);

        assert_eq!(
            resolve_field_paths(
                &schema,
                &[good],
                ErrorCode::DatasetDescribeIndices,
                INDEX_LIST_FIELD_PATH_ENTRY
            )
            .unwrap(),
            vec!["left_struct".to_string()]
        );

        let err = resolve_field_paths(
            &schema,
            &[good, missing],
            ErrorCode::DatasetDescribeIndices,
            INDEX_LIST_FIELD_PATH_ENTRY,
        )
        .expect_err("an unresolved field id must fail the index list export");

        assert!(matches!(err.code, ErrorCode::DatasetDescribeIndices));
        assert!(
            err.message.contains(INDEX_LIST_FIELD_PATH_ENTRY),
            "{}",
            err.message
        );
        assert!(
            err.message.contains(&format!("field id {missing}")),
            "{}",
            err.message
        );
        assert!(!err.message.contains("_field_id_"), "{}", err.message);
    }

    #[test]
    fn scalar_indexed_columns_reject_index_field_ids_missing_from_the_dataset_schema() {
        let schema = nested_schema();
        let missing = unresolved_field_id(&schema);

        let err = resolve_field_paths(
            &schema,
            &[missing],
            ErrorCode::DatasetDescribeIndices,
            SCALAR_INDEXED_COLUMNS_ENTRY,
        )
        .expect_err("an unresolved field id must fail the scalar indexed column list");

        assert!(matches!(err.code, ErrorCode::DatasetDescribeIndices));
        assert!(
            err.message.contains(SCALAR_INDEXED_COLUMNS_ENTRY),
            "{}",
            err.message
        );
        assert!(
            err.message.contains(&format!("field id {missing}")),
            "{}",
            err.message
        );
    }

    #[test]
    fn rejects_non_string_metric_type_and_version() {
        for (index_type, params_json, name) in [
            ("IVF_FLAT", r#"{"metric_type":7}"#, "metric_type"),
            ("IVF_PQ", r#"{"metric_type":null}"#, "metric_type"),
            ("IVF_HNSW_FLAT", r#"{"version":true}"#, "version"),
            ("IVF_SQ", r#"{"version":3}"#, "version"),
        ] {
            let err = build_vector_params(index_type, Some(params_json)).unwrap_err();
            assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
            assert!(
                err.message.contains(&format!("{name} must be a string")),
                "{}",
                err.message
            );
        }
    }

    #[test]
    fn rejects_unknown_vector_params_per_index_type() {
        for (index_type, params_json, name) in [
            ("IVF_FLAT", r#"{"hnsw_m":32}"#, "hnsw_m"),
            ("IVF_PQ", r#"{"num_partiton":16}"#, "num_partiton"),
            ("IVF_RQ", r#"{"sample_rate":256}"#, "sample_rate"),
            (
                "IVF_HNSW_FLAT",
                r#"{"num_sub_vectors":16}"#,
                "num_sub_vectors",
            ),
            ("IVF_HNSW_PQ", r#"{"sample_rate":256}"#, "sample_rate"),
        ] {
            let err = build_vector_params(index_type, Some(params_json)).unwrap_err();
            assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
            assert!(
                err.message.contains(index_type) && err.message.contains(name),
                "{}",
                err.message
            );
        }
    }

    #[test]
    fn vector_index_allow_list_covers_each_index_type() {
        let common_and_ivf = [
            "metric_type",
            "runtime_hints",
            "skip_transpose",
            "version",
            "num_partitions",
            "target_partition_size",
            "ivf_max_iters",
            "ivf_sample_rate",
            "streaming_sample_rate",
            "streaming_coreset_rate",
            "streaming_refine_passes",
            "shuffle_partition_batches",
            "shuffle_partition_concurrency",
        ];
        for index_type in [
            "IVF_FLAT",
            "IVF_PQ",
            "IVF_RQ",
            "IVF_SQ",
            "IVF_HNSW_FLAT",
            "IVF_HNSW_PQ",
            "IVF_HNSW_SQ",
            "IVF_HNSW_RQ",
        ] {
            let allowed = allowed_vector_params(index_type).expect("index type has no allow list");
            for name in common_and_ivf {
                assert!(allowed.contains(&name), "{index_type} is missing {name}");
            }
        }

        let flat = allowed_vector_params("IVF_FLAT").expect("IVF_FLAT allow list");
        assert!(!flat.contains(&"hnsw_m"));
        assert!(!flat.contains(&"num_sub_vectors"));
        assert!(!flat.contains(&"num_bits"));
        let pq = allowed_vector_params("IVF_PQ").expect("IVF_PQ allow list");
        for name in [
            "num_bits",
            "num_sub_vectors",
            "max_iterations",
            "pq_sample_rate",
            "pq_kmeans_redos",
        ] {
            assert!(pq.contains(&name), "IVF_PQ is missing {name}");
        }
        assert!(!pq.contains(&"hnsw_m"));
        let sq = allowed_vector_params("IVF_SQ").expect("IVF_SQ allow list");
        assert!(sq.contains(&"num_bits") && sq.contains(&"sample_rate"));
        assert!(!sq.contains(&"max_iterations"));
        let rq = allowed_vector_params("IVF_RQ").expect("IVF_RQ allow list");
        assert!(rq.contains(&"num_bits") && rq.contains(&"rotation_type"));
        assert!(!rq.contains(&"sample_rate"));
        for (index_type, stage_keys) in [
            (
                "IVF_HNSW_FLAT",
                vec![
                    "hnsw_m",
                    "hnsw_ef_construction",
                    "hnsw_max_level",
                    "hnsw_prefetch_distance",
                ],
            ),
            (
                "IVF_HNSW_PQ",
                vec!["hnsw_m", "num_sub_vectors", "pq_kmeans_redos"],
            ),
            ("IVF_HNSW_SQ", vec!["hnsw_m", "sample_rate"]),
            ("IVF_HNSW_RQ", vec!["hnsw_m", "rotation_type"]),
        ] {
            let allowed = allowed_vector_params(index_type).expect("index type has no allow list");
            for name in stage_keys {
                assert!(allowed.contains(&name), "{index_type} is missing {name}");
            }
        }
        assert!(allowed_vector_params("b-tree").is_none());
    }

    #[test]
    #[allow(clippy::too_many_lines, clippy::cognitive_complexity)]
    fn accepts_full_vector_parameter_set() {
        let params = build_vector_params(
            "IVF_PQ",
            Some(
                r#"{
                    "metric_type": "l2",
                    "version": "v3",
                    "skip_transpose": true,
                    "runtime_hints": {"lance.ivf.max_iters": "7"},
                    "num_partitions": 16,
                    "target_partition_size": 1024,
                    "ivf_max_iters": 7,
                    "ivf_sample_rate": 64,
                    "streaming_sample_rate": 32,
                    "streaming_coreset_rate": 16,
                    "streaming_refine_passes": 2,
                    "shuffle_partition_batches": 8,
                    "shuffle_partition_concurrency": 3,
                    "num_bits": 8,
                    "num_sub_vectors": 2,
                    "max_iterations": 11,
                    "pq_sample_rate": 12,
                    "pq_kmeans_redos": 3
                }"#,
            ),
        )
        .unwrap();
        let [StageParams::Ivf(ivf), StageParams::PQ(pq)] = params.stages.as_slice() else {
            panic!("unexpected ivf_pq stages: {:?}", params.stages)
        };
        assert_eq!(ivf.num_partitions, Some(16));
        assert_eq!(ivf.target_partition_size, Some(1024));
        assert_eq!(ivf.max_iters, 7);
        assert_eq!(ivf.sample_rate, 64);
        assert_eq!(ivf.streaming_sample_rate, Some(32));
        assert_eq!(ivf.streaming_coreset_rate, Some(16));
        assert_eq!(ivf.streaming_refine_passes, 2);
        assert_eq!(ivf.shuffle_partition_batches, 8);
        assert_eq!(ivf.shuffle_partition_concurrency, 3);
        assert_eq!(pq.num_bits, 8);
        assert_eq!(pq.num_sub_vectors, 2);
        assert_eq!(pq.max_iters, 11);
        assert_eq!(pq.sample_rate, 12);
        assert_eq!(pq.kmeans_redos, 3);
        assert!(params.skip_transpose);
        assert_eq!(
            params
                .runtime_hints
                .get("lance.ivf.max_iters")
                .map(String::as_str),
            Some("7")
        );
        assert!(matches!(params.version, IndexFileVersion::V3));

        let params = build_vector_params(
            "IVF_SQ",
            Some(
                r#"{
                    "target_partition_size": 2048,
                    "ivf_max_iters": 4,
                    "ivf_sample_rate": 12,
                    "num_bits": 9,
                    "sample_rate": 32
                }"#,
            ),
        )
        .unwrap();
        let [StageParams::Ivf(ivf), StageParams::SQ(sq)] = params.stages.as_slice() else {
            panic!("unexpected ivf_sq stages: {:?}", params.stages)
        };
        assert_eq!(ivf.num_partitions, None);
        assert_eq!(ivf.target_partition_size, Some(2048));
        assert_eq!(ivf.max_iters, 4);
        assert_eq!(ivf.sample_rate, 12);
        assert_eq!(sq.num_bits, 9);
        assert_eq!(sq.sample_rate, 32);

        let params = build_vector_params(
            "IVF_HNSW_RQ",
            Some(
                r#"{
                    "metric_type": "l2",
                    "num_partitions": 4,
                    "hnsw_m": 8,
                    "hnsw_ef_construction": 16,
                    "hnsw_max_level": 4,
                    "hnsw_prefetch_distance": null,
                    "num_bits": 5,
                    "rotation_type": "matrix"
                }"#,
            ),
        )
        .unwrap();
        let [StageParams::Ivf(ivf), StageParams::Hnsw(hnsw), StageParams::RQ(rq)] =
            params.stages.as_slice()
        else {
            panic!("unexpected ivf_hnsw_rq stages: {:?}", params.stages)
        };
        assert_eq!(ivf.num_partitions, Some(4));
        assert_eq!(hnsw.m, 8);
        assert_eq!(hnsw.ef_construction, 16);
        assert_eq!(hnsw.max_level, 4);
        assert_eq!(hnsw.prefetch_distance, None);
        assert_eq!(rq.num_bits, 5);
        assert_eq!(rq.rotation_type, RQRotationType::Matrix);
    }

    #[test]
    fn rejects_invalid_vector_common_parameter_types() {
        let err = build_vector_params("IVF_RQ", Some(r#"{"rotation_type":"bogus"}"#)).unwrap_err();
        assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
        assert!(err.message.contains("rotation_type"), "{}", err.message);
        let err = build_vector_params("IVF_FLAT", Some(r#"{"skip_transpose":"yes"}"#)).unwrap_err();
        assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
        assert!(err.message.contains("must be a boolean"), "{}", err.message);
        let err = build_vector_params("IVF_PQ", Some(r#"{"runtime_hints":{"a":1}}"#)).unwrap_err();
        assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
        assert!(err.message.contains("must be a string"), "{}", err.message);
    }

    #[test]
    fn scalar_allow_list_covers_design_parameters() {
        let inverted = allowed_scalar_params("INVERTED").expect("INVERTED allow list");
        for name in [
            "analyzer",
            "document_granularity",
            "lance_tokenizer",
            "base_tokenizer",
            "language",
            "with_position",
            "max_token_length",
            "lower_case",
            "stem",
            "remove_stop_words",
            "custom_stop_words",
            "ascii_folding",
            "min_ngram_length",
            "max_ngram_length",
            "prefix_only",
            "block_size",
            "split_identifiers",
            "split_on_numerics",
            "preserve_original",
            "index_operators",
            "memory_limit",
            "num_workers",
            "format_version",
        ] {
            assert!(inverted.contains(&name), "INVERTED is missing {name}");
        }
        assert!(allowed_scalar_params("ZONEMAP")
            .expect("ZONEMAP allow list")
            .contains(&"store_null_bitmap"));
        for (index_type, params_json) in [
            (
                "INVERTED",
                r#"{"analyzer":"standard","format_version":3,"index_operators":["AND"]}"#,
            ),
            (
                "ZONEMAP",
                r#"{"rows_per_zone":1024,"use_seeds":true,"store_null_bitmap":true}"#,
            ),
            ("BTREE", r#"{"zone_size":16,"range_id":1}"#),
            ("BITMAP", r#"{"shard_id":1}"#),
            (
                "BLOOMFILTER",
                r#"{"number_of_items":100,"probability":0.01}"#,
            ),
            ("NGRAM", "{}"),
            ("LABELLIST", "{}"),
        ] {
            build_index_params(index_type, Some(params_json)).unwrap();
        }
        for (index_type, params_json, name) in [
            ("INVERTED", r#"{"bogus":1}"#, "bogus"),
            ("ZONEMAP", r#"{"bogus":1}"#, "bogus"),
            ("BTREE", r#"{"bogus":1}"#, "bogus"),
            ("NGRAM", r#"{"bogus":1}"#, "bogus"),
        ] {
            let err = build_index_params(index_type, Some(params_json))
                .err()
                .expect("scalar params should be rejected");
            assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
            assert!(
                err.message.contains("unsupported") && err.message.contains(name),
                "{}",
                err.message
            );
        }
    }

    #[test]
    fn rejects_num_bits_above_u8() {
        for index_type in ["IVF_PQ", "IVF_HNSW_PQ"] {
            let err = build_vector_params(index_type, Some(r#"{"num_bits":300}"#)).unwrap_err();
            assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
            assert!(
                err.message
                    .contains("num_bits out of range 0..=255, got 300"),
                "{}",
                err.message
            );
        }
    }

    #[test]
    fn rejects_hnsw_max_level_above_u16() {
        let err =
            build_vector_params("IVF_HNSW_FLAT", Some(r#"{"hnsw_max_level":70000}"#)).unwrap_err();
        assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
        assert!(err
            .message
            .contains("hnsw_max_level out of range 0..=65535, got 70000"));
    }

    #[test]
    fn rejects_non_integer_vector_params() {
        for (index_type, params_json) in [
            ("IVF_PQ", r#"{"num_bits":"8"}"#),
            ("IVF_HNSW_FLAT", r#"{"hnsw_m":64.0}"#),
        ] {
            let err = build_vector_params(index_type, Some(params_json)).unwrap_err();
            assert!(matches!(err.code, ErrorCode::DatasetCreateIndex));
            assert!(
                err.message.contains("must be a non-negative integer"),
                "{}",
                err.message
            );
        }
    }

    #[test]
    fn keeps_vector_param_defaults_when_absent() {
        let params = build_vector_params("IVF_PQ", None).unwrap();
        let [StageParams::Ivf(ivf), StageParams::PQ(pq)] = params.stages.as_slice() else {
            panic!("unexpected ivf_pq stages: {:?}", params.stages)
        };
        assert_eq!(ivf.num_partitions, Some(256));
        assert_eq!(pq.num_bits, 8);
        assert_eq!(pq.num_sub_vectors, 16);
        assert_eq!(pq.max_iters, 50);

        let params = build_vector_params("IVF_HNSW_FLAT", Some("{}")).unwrap();
        let [StageParams::Ivf(_), StageParams::Hnsw(hnsw)] = params.stages.as_slice() else {
            panic!("unexpected ivf_hnsw stages: {:?}", params.stages)
        };
        assert_eq!(hnsw.m, 20);
        assert_eq!(hnsw.ef_construction, 150);
        assert_eq!(hnsw.max_level, 7);
        assert_eq!(hnsw.prefetch_distance, Some(2));
    }

    #[test]
    fn rows_indexed_ignores_a_fragment_id_beyond_u32() {
        let (dir, dataset) =
            write_numbered_rows_dataset("hyleon-ffi-index-list-oversized-fragment", 10, false);
        let changed = dataset_with_fragment_id(dataset, u64::from(u32::MAX) + 1);

        let fragments = DatasetFragments::collect(&changed);
        assert!(!fragments.every_id_fits);
        assert!(fragments.ids.is_empty());
        assert!(fragments.rows.is_empty());

        let mut bitmap = roaring::RoaringBitmap::new();
        bitmap.insert(0);
        assert_eq!(
            estimate_rows_indexed_from_bitmap(10, &fragments, &bitmap, 42),
            42
        );

        close_dataset(dataset, &dir);
    }

    #[test]
    fn the_full_table_row_count_shortcut_needs_every_fragment_id_to_fit_u32() {
        let (dir, dataset) =
            write_numbered_rows_dataset("hyleon-ffi-index-list-full-table-shortcut", 10, false);
        let handle = unsafe { &*(dataset as *const DatasetHandle) };
        let mut fragments = DatasetFragments::collect(handle.dataset.as_ref());

        let bitmap = fragments.ids.clone();
        assert_eq!(
            estimate_rows_indexed_from_bitmap(20, &fragments, &bitmap, 10),
            20
        );

        fragments.every_id_fits = false;
        assert_eq!(
            estimate_rows_indexed_from_bitmap(20, &fragments, &bitmap, 10),
            10
        );

        close_dataset(dataset, &dir);
    }

    fn create_btree_index(dataset: *mut c_void, column: &str) {
        let index_name = CString::new(column).unwrap();
        let index_type = CString::new("BTREE").unwrap();
        let columns = [index_name.as_ptr()];
        let rc = unsafe {
            lance_dataset_create_index(
                dataset,
                std::ptr::null(),
                columns.as_ptr(),
                columns.len(),
                index_type.as_ptr(),
                std::ptr::null(),
                0,
                1,
            )
        };
        assert_eq!(rc, 0);
    }

    fn next_index_list_batch(stream: *mut c_void) -> (*const RecordBatch, i32) {
        let mut batch: *mut c_void = std::ptr::null_mut();
        let rc = unsafe { lance_stream_next(stream, &raw mut batch) };
        (batch as *const RecordBatch, rc)
    }

    #[test]
    fn index_list_schema_declares_the_five_result_columns() {
        let (dir, dataset) = write_numbered_rows_dataset("hyleon-ffi-index-list-schema", 3, false);

        let schema_handle = unsafe { lance_get_index_list_schema(dataset) };
        assert!(!schema_handle.is_null());
        let schema = unsafe { &*(schema_handle as *const SchemaHandle) };

        assert_schema_fields(schema, &INDEX_LIST_COLUMNS);

        unsafe { lance_free_schema(schema_handle) };
        close_dataset(dataset, &dir);
    }

    #[test]
    fn index_list_stream_reports_the_index_rows_and_fields() {
        let (dir, dataset) = write_numbered_rows_dataset("hyleon-ffi-index-list-stream", 7, false);
        create_btree_index(dataset, "id");

        let stream = unsafe { lance_create_index_list_stream(dataset) };
        assert!(!stream.is_null());
        let (batch, rc) = next_index_list_batch(stream);
        assert_eq!(rc, 0);
        let batch = unsafe { &*batch };

        assert_eq!(batch.num_rows(), 1);
        assert_eq!(batch.schema().fields().len(), 5);
        let names = batch
            .column(0)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        let types = batch
            .column(1)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        let fields = batch
            .column(2)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        let rows = batch
            .column(3)
            .as_any()
            .downcast_ref::<UInt64Array>()
            .unwrap();
        let details = batch
            .column(4)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();

        assert_eq!(names.value(0), "id_idx");
        assert!(!types.value(0).is_empty());
        assert_eq!(fields.value(0), "id");
        assert_eq!(rows.value(0), 7);
        assert!(details.is_null(0) || !details.value(0).is_empty());

        unsafe { lance_free_batch(std::ptr::from_ref::<RecordBatch>(batch) as *mut c_void) };
        let (batch, rc) = next_index_list_batch(stream);
        assert_eq!(rc, 1);
        assert!(batch.is_null());
        unsafe { lance_close_stream(stream) };
        close_dataset(dataset, &dir);
    }

    #[test]
    fn index_list_stream_is_empty_without_indices() {
        let (dir, dataset) = write_numbered_rows_dataset("hyleon-ffi-index-list-empty", 2, false);

        let stream = unsafe { lance_create_index_list_stream(dataset) };
        assert!(!stream.is_null());
        let (batch, rc) = next_index_list_batch(stream);
        assert_eq!(rc, 0);
        let batch = unsafe { &*batch };
        assert_eq!(batch.num_rows(), 0);
        assert_eq!(batch.schema().fields().len(), 5);

        unsafe { lance_free_batch(std::ptr::from_ref::<RecordBatch>(batch) as *mut c_void) };
        let (batch, rc) = next_index_list_batch(stream);
        assert_eq!(rc, 1);
        assert!(batch.is_null());
        unsafe { lance_close_stream(stream) };
        close_dataset(dataset, &dir);
    }

    #[test]
    fn resolve_optimize_index_mode_matches_each_mode() {
        let append = resolve_optimize_index_mode("append", None).unwrap();
        assert_eq!(append.name, "append");
        assert!(!append.retrain);
        assert_eq!(append.options.num_indices_to_merge, Some(0));
        assert_eq!(append.num_indices_to_merge, Some(0));

        let merge = resolve_optimize_index_mode("merge", None).unwrap();
        assert_eq!(merge.name, "merge");
        assert!(!merge.retrain);
        assert_eq!(merge.options.num_indices_to_merge, Some(1));
        assert_eq!(merge.num_indices_to_merge, Some(1));

        let merge_many = resolve_optimize_index_mode("merge", Some(3)).unwrap();
        assert_eq!(merge_many.options.num_indices_to_merge, Some(3));
        assert_eq!(merge_many.num_indices_to_merge, Some(3));

        let retrain = resolve_optimize_index_mode("retrain", None).unwrap();
        assert_eq!(retrain.name, "retrain");
        assert!(retrain.retrain);
        assert!(retrain.options.retrain);
        assert_eq!(retrain.options.num_indices_to_merge, None);
        assert_eq!(retrain.num_indices_to_merge, None);
    }

    #[test]
    fn resolve_optimize_index_mode_rejects_invalid_combinations() {
        let append = resolve_optimize_index_mode("append", Some(2)).unwrap_err();
        assert_eq!(append.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            append
                .message
                .contains("num_indices_to_merge is only valid for mode='merge'"),
            "{}",
            append.message
        );

        let merge = resolve_optimize_index_mode("merge", Some(0)).unwrap_err();
        assert_eq!(merge.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            merge
                .message
                .contains("num_indices_to_merge must be > 0 for mode='merge'"),
            "{}",
            merge.message
        );

        let retrain = resolve_optimize_index_mode("retrain", Some(2)).unwrap_err();
        assert_eq!(retrain.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            retrain
                .message
                .contains("num_indices_to_merge is invalid for mode='retrain'"),
            "{}",
            retrain.message
        );

        let unknown = resolve_optimize_index_mode("bogus", None).unwrap_err();
        assert_eq!(unknown.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            unknown.message.contains("unsupported optimize mode: bogus"),
            "{}",
            unknown.message
        );
    }

    #[test]
    fn parse_optimize_index_options_json_shares_the_mode_rules() {
        let options = CString::new(r#"{"mode":"MERGE","num_indices_to_merge":4}"#).unwrap();
        let (parsed, name, retrain, count) =
            parse_optimize_index_options_json(options.as_ptr(), false).unwrap();
        assert_eq!(name, "merge");
        assert!(!retrain);
        assert_eq!(count, Some(4));
        assert_eq!(parsed.num_indices_to_merge, Some(4));

        let options = CString::new(r#"{"mode":"append","num_indices_to_merge":4}"#).unwrap();
        let err = parse_optimize_index_options_json(options.as_ptr(), false)
            .err()
            .unwrap();
        assert_eq!(err.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            err.message.contains("num_indices_to_merge is only valid"),
            "{}",
            err.message
        );

        let options = CString::new(r#"{"retrain":true}"#).unwrap();
        let (_parsed, name, retrain, count) =
            parse_optimize_index_options_json(options.as_ptr(), false).unwrap();
        assert_eq!(name, "retrain");
        assert!(retrain);
        assert_eq!(count, None);

        let options = CString::new("{}").unwrap();
        let (_parsed, name, retrain, count) =
            parse_optimize_index_options_json(options.as_ptr(), true).unwrap();
        assert_eq!(name, "retrain");
        assert!(retrain);
        assert_eq!(count, None);
    }
}
