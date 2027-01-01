use std::collections::{BTreeSet, HashMap};
use std::ffi::{c_char, c_void};
use std::sync::Arc;

use lance::index::optimize::{
    commit_optimize_indices, plan_optimize_indices, IndexSegmentResult, OptimizeIndexTask,
};
use lance::index::DatasetIndexExt;
use lance::Dataset;
use lance_index::optimize::OptimizeOptions;
use lance_index::IndexType;
use lance_table::feature_flags::CoveringContract;
use lance_table::format::pb::IndexMetadata as IndexMetadataProto;
use lance_table::format::IndexMetadata;
use prost::Message;
use serde::Deserialize;
use serde_json::Value;

use crate::error::ErrorCode;
use crate::runtime;

use super::index::{
    build_index_params, is_vector_index_type, normalize_index_type, run_with_large_stack,
};
use super::index_metadata::{current_fragments, index_coverage, FragmentInfo};
use super::out::{to_c_status, to_c_status_with_string_out, write_metrics_json};
use super::outcome;
use super::util::{
    canonicalize_lance_field_path, cstr_to_str, dataset_error, dataset_handle_mut,
    parse_options_json, resolve_field_paths, runtime_error, slice_from_ptr, FfiError, FfiResult,
};

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct ApplyIndexChangeOptionsInput {
    mode: Option<String>,
    replace: Option<bool>,
    train: Option<bool>,
    index_uuid: Option<String>,
    transaction_properties: Option<Value>,
    max_rows_per_task: Option<u64>,
    max_rows_per_segment: Option<u64>,
    num_indices_to_merge: Option<usize>,
    enable_partition_rebalancing: Option<bool>,
    max_rows_to_consolidate: Option<u64>,
    segments_to_consolidate: Option<Vec<String>>,
    if_not_exists: Option<bool>,
}

#[derive(Debug, serde::Serialize)]
struct IndexChangeMetrics {
    mode: String,
    index_name: String,
    created: bool,
    dataset_version_before: u64,
    dataset_version_after: u64,
    segments_before: usize,
    segments_after: usize,
    rows_indexed: u64,
    size_bytes: u64,
    #[serde(skip_serializing_if = "Option::is_none")]
    requested_fragments: Option<Vec<u64>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    added_fragments: Option<Vec<u64>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    skipped_fragments: Option<Vec<u64>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    tasks: Option<usize>,
    #[serde(skip_serializing_if = "Option::is_none")]
    new_segments: Option<usize>,
    #[serde(skip_serializing_if = "Option::is_none")]
    removed_segments: Option<usize>,
    #[serde(skip_serializing_if = "Option::is_none")]
    num_indices_to_merge: Option<usize>,
}

fn invalid(message: impl Into<String>) -> FfiError {
    FfiError::new(ErrorCode::InvalidArgument, message)
}

fn base64_encode_bytes(bytes: &[u8]) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let first = chunk[0];
        let second = chunk.get(1).copied();
        let third = chunk.get(2).copied();
        out.push(char::from(ALPHABET[usize::from(first >> 2)]));
        out.push(char::from(ALPHABET[usize::from(
            ((first & 0x03) << 4) | (second.unwrap_or(0) >> 4),
        )]));
        if let Some(second) = second {
            out.push(char::from(ALPHABET[usize::from(
                ((second & 0x0f) << 2) | (third.unwrap_or(0) >> 6),
            )]));
        } else {
            out.push('=');
        }
        if let Some(third) = third {
            out.push(char::from(ALPHABET[usize::from(third & 0x3f)]));
        } else {
            out.push('=');
        }
    }
    out
}

fn base64_decode_text(text: &str) -> FfiResult<Vec<u8>> {
    let mut output = Vec::with_capacity(text.len() / 4 * 3);
    let bytes = text.as_bytes();
    let mut index = 0usize;
    while index < bytes.len() {
        let mut values = [0u8; 4];
        let mut count = 0usize;
        while index < bytes.len() && count < 4 {
            let ch = bytes[index];
            index += 1;
            if ch.is_ascii_whitespace() {
                continue;
            }
            values[count] = match ch {
                b'A'..=b'Z' => ch - b'A',
                b'a'..=b'z' => ch - b'a' + 26,
                b'0'..=b'9' => ch - b'0' + 52,
                b'+' => 62,
                b'/' => 63,
                b'=' => 64,
                _ => return Err(invalid("invalid base64 in index descriptor")),
            };
            count += 1;
        }
        if count == 0 {
            break;
        }
        if count == 4 {
            let a = values[0];
            let b = values[1];
            if a >= 64 || b >= 64 {
                return Err(invalid("invalid base64 padding in index descriptor"));
            }
            output.push((a << 2) | (b >> 4));
            if values[2] < 64 {
                if values[2] >= 64 {
                    return Err(invalid("invalid base64 in index descriptor"));
                }
                output.push((b << 4) | (values[2] >> 2));
                if values[3] < 64 {
                    output.push((values[2] << 6) | values[3]);
                } else if values[3] != 64 {
                    return Err(invalid("invalid base64 in index descriptor"));
                }
            } else if values[3] != 64 {
                return Err(invalid("invalid base64 padding in index descriptor"));
            }
        } else {
            return Err(invalid("invalid base64 group in index descriptor"));
        }
    }
    Ok(output)
}

fn parse_uuid<T: serde::de::DeserializeOwned>(text: &str) -> FfiResult<T> {
    serde_json::from_value(Value::String(text.trim().to_string()))
        .map_err(|err| invalid(format!("invalid uuid '{text}': {err}")))
}

fn parse_uuid_list<T: serde::de::DeserializeOwned>(texts: &[String]) -> FfiResult<Vec<T>> {
    texts.iter().map(|text| parse_uuid::<T>(text)).collect()
}

fn canonical_index_type(index_type: &str) -> &str {
    match index_type {
        "BLOOM_FILTER" => "BLOOMFILTER",
        "LABEL_LIST" => "LABELLIST",
        "N_GRAM" => "NGRAM",
        other => other,
    }
}

fn require_positive(value: Option<u64>, name: &str) -> FfiResult<Option<u64>> {
    match value {
        Some(0) => Err(invalid(format!("{name} must be > 0"))),
        other => Ok(other),
    }
}

fn row_group_limit(task: Option<u64>, segment: Option<u64>) -> Option<u64> {
    match (task, segment) {
        (Some(task), Some(segment)) => Some(task.min(segment)),
        (Some(task), None) => Some(task),
        (None, Some(segment)) => Some(segment),
        (None, None) => None,
    }
}

fn parse_transaction_properties(
    value: Option<&Value>,
) -> FfiResult<Option<HashMap<String, String>>> {
    let Some(value) = value else {
        return Ok(None);
    };
    let parsed;
    let value = match value {
        Value::Null => return Ok(None),
        Value::String(text) => {
            let trimmed = text.trim();
            if trimmed.is_empty() {
                return Ok(None);
            }
            parsed = serde_json::from_str::<Value>(trimmed).map_err(|err| {
                invalid(format!("transaction_properties is not valid json: {err}"))
            })?;
            &parsed
        }
        other => other,
    };
    if value.is_null() {
        return Ok(None);
    }
    let Value::Object(properties) = value else {
        return Err(invalid(
            "transaction_properties must be a JSON object of strings",
        ));
    };
    let mut out = HashMap::with_capacity(properties.len());
    for (key, value) in properties {
        let Some(text) = value.as_str() else {
            return Err(invalid(format!(
                "transaction_properties.{key} must be a string, got {value}"
            )));
        };
        out.insert(key.clone(), text.to_string());
    }
    Ok(Some(out))
}

fn parse_fragment_ids(ptr: *const u64, len: usize) -> FfiResult<Option<Vec<u64>>> {
    if len == 0 {
        return Ok(if ptr.is_null() {
            None
        } else {
            Some(Vec::new())
        });
    }
    let slice = unsafe { slice_from_ptr(ptr, len, "fragment_ids")? };
    Ok(Some(slice.to_vec()))
}

unsafe fn optional_cstr_string(
    ptr: *const c_char,
    what: &'static str,
) -> FfiResult<Option<String>> {
    if ptr.is_null() {
        return Ok(None);
    }
    let text = unsafe { cstr_to_str(ptr, what)? };
    let trimmed = text.trim();
    if trimmed.is_empty() {
        Ok(None)
    } else {
        Ok(Some(trimmed.to_string()))
    }
}

fn fragment_id_u32(id: u64) -> FfiResult<u32> {
    u32::try_from(id).map_err(|_| {
        invalid(format!(
            "fragment id {id} does not fit in an unsigned 32-bit integer"
        ))
    })
}

fn type_url_to_index_type(type_url: &str) -> Option<&'static str> {
    let lower = type_url.to_ascii_lowercase();
    if lower.contains("invertedindexdetails") {
        Some("INVERTED")
    } else if lower.contains("btreeindexdetails") {
        Some("BTREE")
    } else if lower.contains("bitmapindexdetails") {
        Some("BITMAP")
    } else if lower.contains("zonemapindexdetails") {
        Some("ZONEMAP")
    } else if lower.contains("bloomfilterindexdetails") {
        Some("BLOOMFILTER")
    } else if lower.contains("ngramindexdetails") {
        Some("NGRAM")
    } else if lower.contains("labellistindexdetails") {
        Some("LABELLIST")
    } else {
        None
    }
}

async fn existing_index_type(
    ds: &Dataset,
    name: &str,
    segments: &[IndexMetadata],
) -> FfiResult<Option<String>> {
    if let Ok(descriptions) = ds.describe_indices(None).await {
        if let Some(description) = descriptions
            .iter()
            .find(|description| description.name() == name)
        {
            let normalized = normalize_index_type(description.index_type());
            if !normalized.is_empty() && normalized != "UNKNOWN" && normalized != "VECTOR" {
                return Ok(Some(canonical_index_type(&normalized).to_string()));
            }
        }
    }
    let Some(details) = segments
        .iter()
        .find_map(|segment| segment.index_details.as_ref())
    else {
        return Ok(None);
    };
    Ok(type_url_to_index_type(&details.type_url).map(str::to_string))
}

fn validate_existing_segments(name: &str, segments: &[IndexMetadata]) -> FfiResult<()> {
    if segments
        .iter()
        .any(|segment| segment.fragment_bitmap.is_none())
    {
        return Err(invalid(format!(
            "index '{name}' has segments without fragment_bitmap (legacy format); rebuild it with mode='create' and replace=true"
        )));
    }
    if segments
        .iter()
        .any(|segment| segment.index_details.is_none())
    {
        return Err(invalid(format!(
            "index '{name}' has legacy segments without index details; rebuild it with mode='create' and replace=true"
        )));
    }
    let domains: BTreeSet<bool> = segments
        .iter()
        .map(IndexMetadata::results_are_row_addrs)
        .collect();
    if domains.len() > 1 {
        return Err(invalid(format!(
            "index '{name}' mixes row-id and row-address segments; rebuild it with mode='create' and replace=true"
        )));
    }
    Ok(())
}

fn existing_keyed_columns(
    ds: &Dataset,
    name: &str,
    segments: &[IndexMetadata],
) -> FfiResult<Vec<String>> {
    let first = segments
        .first()
        .ok_or_else(|| invalid(format!("index '{name}' has no segments")))?;
    let keyed = first.keyed_fields();
    if keyed.is_empty() {
        return Err(invalid(format!("index '{name}' has no keyed field")));
    }
    resolve_field_paths(
        ds.schema(),
        keyed,
        ErrorCode::DatasetDescribeIndices,
        "index metadata",
    )
}

async fn resolve_existing_definition(
    ds: &Dataset,
    name: &str,
    segments: &[IndexMetadata],
    input_type: Option<&str>,
    input_column: Option<&str>,
    params_json: Option<&str>,
) -> FfiResult<String> {
    validate_existing_segments(name, segments)?;
    let inferred = existing_index_type(ds, name, segments).await?;
    let existing_type = match (input_type, inferred) {
        (Some(input), Some(inferred)) => {
            let normalized = canonical_index_type(&normalize_index_type(input)).to_string();
            if normalized != inferred {
                return Err(invalid(format!(
                    "index_type '{normalized}' does not match existing index '{name}' of type '{inferred}'"
                )));
            }
            inferred
        }
        (Some(input), None) => {
            let normalized = canonical_index_type(&normalize_index_type(input)).to_string();
            build_index_params(&normalized, None)?;
            normalized
        }
        (None, Some(inferred)) => inferred,
        (None, None) => {
            return Err(invalid(format!(
                "cannot determine index_type for existing index '{name}'; pass index_type"
            )))
        }
    };
    build_index_params(&existing_type, None)?;
    if let Some(column) = input_column {
        let canonical = canonicalize_lance_field_path(ds.schema(), column, "index column")?;
        let keyed = existing_keyed_columns(ds, name, segments)?;
        if keyed.len() != 1 || keyed[0] != canonical {
            return Err(invalid(format!(
                "index '{name}' is keyed on {}, not '{canonical}'",
                keyed.join(",")
            )));
        }
    }
    if let Some(params) = params_json {
        build_index_params(&existing_type, Some(params))?;
    }
    Ok(existing_type)
}

struct SelectedFragments {
    requested: Vec<u64>,
    added: Vec<u64>,
    skipped: Vec<u64>,
}

fn select_append_fragments(
    fragments: &[FragmentInfo],
    covered: &BTreeSet<u64>,
    existing: bool,
    explicit: Option<&[u64]>,
) -> FfiResult<SelectedFragments> {
    if let Some(ids) = explicit {
        let current: BTreeSet<u64> = fragments.iter().map(|fragment| fragment.id).collect();
        let mut unique = BTreeSet::new();
        for &id in ids {
            fragment_id_u32(id)?;
            if !current.contains(&id) {
                return Err(invalid(format!(
                    "fragment_id {id} does not exist in the current dataset version"
                )));
            }
            unique.insert(id);
        }
        let requested: Vec<u64> = unique.into_iter().collect();
        let added: Vec<u64> = requested
            .iter()
            .copied()
            .filter(|id| !covered.contains(id))
            .collect();
        let skipped: Vec<u64> = requested
            .iter()
            .copied()
            .filter(|id| covered.contains(id))
            .collect();
        Ok(SelectedFragments {
            requested,
            added,
            skipped,
        })
    } else {
        let requested: Vec<u64> = if existing {
            fragments
                .iter()
                .map(|fragment| fragment.id)
                .filter(|id| !covered.contains(id))
                .collect()
        } else {
            fragments.iter().map(|fragment| fragment.id).collect()
        };
        for &id in &requested {
            fragment_id_u32(id)?;
        }
        Ok(SelectedFragments {
            added: requested.clone(),
            requested,
            skipped: Vec::new(),
        })
    }
}

fn group_selected_fragments(
    fragments: &[FragmentInfo],
    selected: &[u64],
    limit: Option<u64>,
    force_single: bool,
) -> FfiResult<Vec<Vec<u32>>> {
    if selected.is_empty() {
        return Ok(Vec::new());
    }
    let rows: HashMap<u64, u64> = fragments
        .iter()
        .map(|fragment| {
            (
                fragment.id,
                fragment
                    .num_rows
                    .and_then(|rows| u64::try_from(rows).ok())
                    .unwrap_or(0),
            )
        })
        .collect();
    let ids: Vec<u32> = selected
        .iter()
        .map(|&id| fragment_id_u32(id))
        .collect::<FfiResult<_>>()?;
    if force_single || limit.is_none() {
        return Ok(vec![ids]);
    }
    let limit = limit.unwrap_or(u64::MAX);
    let mut groups: Vec<Vec<u32>> = Vec::new();
    let mut used = 0u64;
    for id in ids {
        let rows = rows.get(&u64::from(id)).copied().unwrap_or(0);
        if let Some(last) = groups.last_mut() {
            if used.saturating_add(rows) <= limit {
                last.push(id);
                used = used.saturating_add(rows);
                continue;
            }
        }
        groups.push(vec![id]);
        used = rows;
    }
    Ok(groups)
}

async fn load_segments(
    ds: &Dataset,
    name: &str,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<IndexMetadata>> {
    ds.load_indices_by_name(name)
        .await
        .map_err(|err| dataset_error(&err, code, what))
}

fn base_metrics(
    mode: &str,
    index_name: &str,
    created: bool,
    dataset_version_before: u64,
    ds: &Dataset,
    before: &[IndexMetadata],
    after: &[IndexMetadata],
) -> IndexChangeMetrics {
    let fragments = current_fragments(ds);
    let coverage = index_coverage(after, &fragments);
    let before_ids: BTreeSet<String> = before
        .iter()
        .map(|segment| segment.uuid.to_string())
        .collect();
    let after_ids: BTreeSet<String> = after
        .iter()
        .map(|segment| segment.uuid.to_string())
        .collect();
    let removed = before_ids.difference(&after_ids).count();
    let new = after_ids.difference(&before_ids).count();
    IndexChangeMetrics {
        mode: mode.to_string(),
        index_name: index_name.to_string(),
        created,
        dataset_version_before,
        dataset_version_after: ds.manifest.version,
        segments_before: before.len(),
        segments_after: after.len(),
        rows_indexed: coverage.rows_indexed,
        size_bytes: coverage.size_bytes,
        requested_fragments: None,
        added_fragments: None,
        skipped_fragments: None,
        tasks: None,
        new_segments: Some(new),
        removed_segments: Some(removed),
        num_indices_to_merge: None,
    }
}

#[allow(clippy::too_many_arguments)]
async fn build_uncommitted_segments(
    ds: &mut Dataset,
    index_name: &str,
    column: &str,
    index_type: IndexType,
    params: &(dyn lance_index::IndexParams + Send + Sync),
    groups: &[Vec<u32>],
    replace: bool,
    train: bool,
    index_uuid: Option<&str>,
) -> FfiResult<Vec<IndexMetadata>> {
    if groups.len() > 1 && index_uuid.is_some() {
        return Err(invalid(
            "index_uuid cannot be used when the build produces multiple segments",
        ));
    }
    let mut built = Vec::with_capacity(groups.len());
    for group in groups {
        let columns = [column];
        let metadata = {
            let mut builder = ds.create_index_builder(&columns, index_type, params);
            builder = builder
                .name(index_name.to_string())
                .replace(replace)
                .train(train)
                .fragments(group.clone());
            if let Some(text) = index_uuid {
                let uuid = parse_uuid(text)?;
                builder = builder.index_uuid(uuid);
            }
            builder.execute_uncommitted().await.map_err(|err| {
                dataset_error(
                    &err,
                    ErrorCode::DatasetCreateIndex,
                    "dataset create index segment",
                )
            })?
        };
        built.push(metadata);
    }
    Ok(built)
}

async fn commit_new_segments(
    ds: &mut Dataset,
    index_name: &str,
    column: &str,
    built: Vec<IndexMetadata>,
    replace_existing: bool,
    existing_before: &[IndexMetadata],
    transaction_properties: Option<HashMap<String, String>>,
) -> FfiResult<()> {
    if built.is_empty() {
        return Err(invalid("no index segments were built"));
    }
    if let Some(properties) = transaction_properties {
        let read_version = ds.manifest.version;
        let replaces: Vec<_> = if replace_existing {
            existing_before.iter().map(|segment| segment.uuid).collect()
        } else {
            Vec::new()
        };
        let mut results = Vec::with_capacity(built.len());
        for (index, segment) in built.into_iter().enumerate() {
            let plan_id = segment.uuid;
            let group = u32::try_from(index).unwrap_or(u32::MAX);
            results.push(IndexSegmentResult {
                plan_id,
                read_version,
                group,
                segment,
                replaces: if index == 0 {
                    replaces.clone()
                } else {
                    Vec::new()
                },
            });
        }
        let mut options = OptimizeOptions::default();
        options.index_names = Some(vec![index_name.to_string()]);
        options.transaction_properties = Some(Arc::new(properties));
        commit_optimize_indices(ds, results, &options)
            .await
            .map_err(|err| {
                dataset_error(&err, ErrorCode::DatasetCreateIndex, "commit index segments")
            })?;
        return Ok(());
    }
    ds.commit_existing_index_segments(index_name, column, built)
        .await
        .map_err(|err| dataset_error(&err, ErrorCode::DatasetCreateIndex, "commit index segments"))
}

fn validate_index_change_common_options(
    mode: &str,
    input: &ApplyIndexChangeOptionsInput,
    replace: bool,
) -> FfiResult<()> {
    if replace && mode != "create" {
        return Err(invalid("replace is only valid for mode='create'"));
    }
    if input.train.is_some() && !matches!(mode, "create" | "append") {
        return Err(invalid(format!("train is not valid for mode='{mode}'")));
    }
    Ok(())
}

fn validate_index_change_mode_options(
    mode: &str,
    input: &ApplyIndexChangeOptionsInput,
    existed: bool,
    num_indices_to_merge: Option<usize>,
    max_rows_to_consolidate: Option<u64>,
    max_rows_per_segment: Option<u64>,
) -> FfiResult<()> {
    if num_indices_to_merge.is_some() && mode != "merge" {
        return Err(invalid(
            "num_indices_to_merge is only valid for mode='merge'",
        ));
    }
    if input.enable_partition_rebalancing == Some(true) && !matches!(mode, "merge" | "retrain") {
        return Err(invalid(format!(
            "enable_partition_rebalancing is not valid for mode='{mode}'"
        )));
    }
    if mode != "consolidate"
        && (max_rows_to_consolidate.is_some() || input.segments_to_consolidate.is_some())
    {
        return Err(invalid(
            "consolidate options are only valid for mode='consolidate'",
        ));
    }
    if mode == "consolidate" {
        validate_consolidate_options(
            max_rows_to_consolidate,
            input.segments_to_consolidate.as_deref(),
            max_rows_per_segment,
        )?;
    }
    if mode == "append" && existed && input.train == Some(false) {
        return Err(invalid(
            "train=false is only valid when append creates a new index",
        ));
    }
    Ok(())
}

fn validate_consolidate_options(
    max_rows_to_consolidate: Option<u64>,
    segments_to_consolidate: Option<&[String]>,
    max_rows_per_segment: Option<u64>,
) -> FfiResult<()> {
    match (max_rows_to_consolidate, segments_to_consolidate) {
        (Some(_), Some(_)) => Err(invalid(
            "max_rows_to_consolidate and segments_to_consolidate are mutually exclusive",
        )),
        (None, None) => Err(invalid(
            "consolidate requires max_rows_to_consolidate or segments_to_consolidate",
        )),
        (Some(_), None) => {
            if max_rows_per_segment.is_some() {
                Err(invalid(
                    "max_rows_per_segment cannot be combined with max_rows_to_consolidate",
                ))
            } else {
                Ok(())
            }
        }
        (None, Some(texts)) => {
            if texts.is_empty() {
                Err(invalid("segments_to_consolidate must be non-empty"))
            } else {
                Ok(())
            }
        }
    }
}

#[allow(clippy::too_many_lines, clippy::cognitive_complexity)]
async fn apply_index_change_async(
    ds: &mut Dataset,
    index_name: String,
    column: Option<String>,
    index_type: Option<String>,
    params_json: Option<String>,
    input: ApplyIndexChangeOptionsInput,
    explicit_fragments: Option<Vec<u64>>,
) -> FfiResult<IndexChangeMetrics> {
    let mode = input
        .mode
        .as_deref()
        .unwrap_or("create")
        .trim()
        .to_ascii_lowercase();
    if !matches!(
        mode.as_str(),
        "create" | "append" | "merge" | "retrain" | "consolidate"
    ) {
        return Err(invalid(format!("unsupported index change mode: {mode}")));
    }
    let replace = input.replace.unwrap_or(false);
    let train = input.train.unwrap_or(true);
    let max_rows_per_task = require_positive(input.max_rows_per_task, "max_rows_per_task")?;
    let max_rows_per_segment =
        require_positive(input.max_rows_per_segment, "max_rows_per_segment")?;
    let max_rows_to_consolidate =
        require_positive(input.max_rows_to_consolidate, "max_rows_to_consolidate")?;
    if input.num_indices_to_merge == Some(0) {
        return Err(invalid("num_indices_to_merge must be > 0"));
    }
    let num_indices_to_merge = input.num_indices_to_merge;
    let transaction_properties =
        parse_transaction_properties(input.transaction_properties.as_ref())?;
    let index_uuid = input
        .index_uuid
        .as_deref()
        .map(str::trim)
        .filter(|text| !text.is_empty())
        .map(str::to_string);
    let limit = row_group_limit(max_rows_per_task, max_rows_per_segment);
    let input_type = index_type
        .as_deref()
        .map(str::trim)
        .filter(|text| !text.is_empty());
    let input_column = column
        .as_deref()
        .map(str::trim)
        .filter(|text| !text.is_empty());
    let params = params_json
        .as_deref()
        .map(str::trim)
        .filter(|text| !text.is_empty());

    let version_before = ds.manifest.version;
    let existing_before = load_segments(
        ds,
        &index_name,
        ErrorCode::DatasetCreateIndex,
        "load indices by name",
    )
    .await?;
    let existed = !existing_before.is_empty();

    match mode.as_str() {
        "create" => {
            validate_index_change_common_options(&mode, &input, replace)?;
            validate_index_change_mode_options(
                &mode,
                &input,
                existed,
                num_indices_to_merge,
                max_rows_to_consolidate,
                max_rows_per_segment,
            )?;
            if existed && !replace && input.if_not_exists == Some(true) {
                let mut metrics = base_metrics(
                    "create",
                    &index_name,
                    false,
                    version_before,
                    ds,
                    &existing_before,
                    &existing_before,
                );
                metrics.tasks = Some(0);
                return Ok(metrics);
            }
            let column =
                input_column.ok_or_else(|| invalid("column is required for mode='create'"))?;
            let normalized =
                input_type.ok_or_else(|| invalid("index_type is required for mode='create'"))?;
            let canonical_type =
                canonical_index_type(&normalize_index_type(normalized)).to_string();
            let canonical_column =
                canonicalize_lance_field_path(ds.schema(), column, "index column")?;
            let (lance_index_type, params_box) = build_index_params(&canonical_type, params)?;
            let tasks;
            if train && limit.is_some() {
                let fragments = current_fragments(ds);
                if fragments.is_empty() {
                    return Err(invalid("no fragments to index"));
                }
                let ids: Vec<u64> = fragments.iter().map(|fragment| fragment.id).collect();
                let groups = group_selected_fragments(&fragments, &ids, limit, false)?;
                let built_metas = build_uncommitted_segments(
                    ds,
                    &index_name,
                    &canonical_column,
                    lance_index_type,
                    params_box.as_ref(),
                    &groups,
                    replace,
                    train,
                    index_uuid.as_deref(),
                )
                .await?;
                tasks = built_metas.len();
                commit_new_segments(
                    ds,
                    &index_name,
                    &canonical_column,
                    built_metas,
                    replace,
                    &existing_before,
                    transaction_properties,
                )
                .await?;
            } else {
                let columns = [canonical_column.as_str()];
                {
                    let mut builder =
                        ds.create_index_builder(&columns, lance_index_type, params_box.as_ref());
                    builder = builder
                        .name(index_name.clone())
                        .replace(replace)
                        .train(train);
                    if let Some(text) = index_uuid.as_deref() {
                        let uuid = parse_uuid(text)?;
                        builder = builder.index_uuid(uuid);
                    }
                    if let Some(properties) = transaction_properties {
                        builder = builder.transaction_properties(properties);
                    }
                    builder.await.map_err(|err| {
                        dataset_error(&err, ErrorCode::DatasetCreateIndex, "dataset create_index")
                    })?;
                }
                tasks = 1;
            }
            let after = load_segments(
                ds,
                &index_name,
                ErrorCode::DatasetCreateIndex,
                "load created index",
            )
            .await?;
            let created = !existed && !after.is_empty();
            let mut metrics = base_metrics(
                "create",
                &index_name,
                created,
                version_before,
                ds,
                &existing_before,
                &after,
            );
            metrics.tasks = Some(tasks);
            Ok(metrics)
        }
        "append" => {
            validate_index_change_common_options(&mode, &input, replace)?;
            validate_index_change_mode_options(
                &mode,
                &input,
                existed,
                num_indices_to_merge,
                max_rows_to_consolidate,
                max_rows_per_segment,
            )?;
            let fragments = current_fragments(ds);
            if existed {
                if index_uuid.is_some() {
                    return Err(invalid(
                        "index_uuid is only valid when append creates a new index",
                    ));
                }
                resolve_existing_definition(
                    ds,
                    &index_name,
                    &existing_before,
                    input_type,
                    input_column,
                    params,
                )
                .await?;
                let coverage = index_coverage(&existing_before, &fragments);
                let covered: BTreeSet<u64> = coverage.covered.iter().copied().collect();
                let selected = select_append_fragments(
                    &fragments,
                    &covered,
                    true,
                    explicit_fragments.as_deref(),
                )?;
                if selected.added.is_empty() {
                    let mut metrics = base_metrics(
                        "append",
                        &index_name,
                        false,
                        version_before,
                        ds,
                        &existing_before,
                        &existing_before,
                    );
                    metrics.requested_fragments = Some(selected.requested);
                    metrics.added_fragments = Some(selected.added);
                    metrics.skipped_fragments = Some(selected.skipped);
                    metrics.tasks = Some(0);
                    return Ok(metrics);
                }
                let groups = group_selected_fragments(&fragments, &selected.added, limit, false)?;
                let reference = existing_before
                    .last()
                    .cloned()
                    .ok_or_else(|| invalid(format!("index '{index_name}' has no segments")))?;
                let read_version = ds.manifest.version;
                let mut results = Vec::with_capacity(groups.len());
                for (index, group) in groups.iter().enumerate() {
                    let task = OptimizeIndexTask {
                        plan_id: reference.uuid,
                        read_version,
                        group: u32::try_from(index).unwrap_or(u32::MAX),
                        fragments: group.clone(),
                        reference: reference.clone(),
                        old_segments: Vec::new(),
                        num_indices_to_merge: Some(0),
                        enable_partition_rebalancing: false,
                        retrain: false,
                    };
                    if let Some(result) = task.execute(ds).await.map_err(|err| {
                        dataset_error(&err, ErrorCode::DatasetOptimizeIndices, "append index task")
                    })? {
                        results.push(result);
                    }
                }
                let mut commit_options = OptimizeOptions::append();
                commit_options.index_names = Some(vec![index_name.clone()]);
                commit_options.transaction_properties = transaction_properties.map(Arc::new);
                commit_optimize_indices(ds, results, &commit_options)
                    .await
                    .map_err(|err| {
                        dataset_error(
                            &err,
                            ErrorCode::DatasetOptimizeIndices,
                            "commit append index",
                        )
                    })?;
                let after = load_segments(
                    ds,
                    &index_name,
                    ErrorCode::DatasetOptimizeIndices,
                    "load appended index",
                )
                .await?;
                let mut metrics = base_metrics(
                    "append",
                    &index_name,
                    false,
                    version_before,
                    ds,
                    &existing_before,
                    &after,
                );
                metrics.requested_fragments = Some(selected.requested);
                metrics.added_fragments = Some(selected.added);
                metrics.skipped_fragments = Some(selected.skipped);
                metrics.tasks = Some(groups.len());
                Ok(metrics)
            } else {
                let column = input_column
                    .ok_or_else(|| invalid("column is required when append creates a new index"))?;
                let normalized = input_type.ok_or_else(|| {
                    invalid("index_type is required when append creates a new index")
                })?;
                let canonical_type =
                    canonical_index_type(&normalize_index_type(normalized)).to_string();
                let canonical_column =
                    canonicalize_lance_field_path(ds.schema(), column, "index column")?;
                let (lance_index_type, params_box) = build_index_params(&canonical_type, params)?;
                let selected = select_append_fragments(
                    &fragments,
                    &BTreeSet::new(),
                    false,
                    explicit_fragments.as_deref(),
                )?;
                if selected.added.is_empty() {
                    return Err(invalid(
                        "append on a new index requires at least one fragment",
                    ));
                }
                let groups = group_selected_fragments(&fragments, &selected.added, limit, !train)?;
                let built_metas = build_uncommitted_segments(
                    ds,
                    &index_name,
                    &canonical_column,
                    lance_index_type,
                    params_box.as_ref(),
                    &groups,
                    false,
                    train,
                    index_uuid.as_deref(),
                )
                .await?;
                let tasks = built_metas.len();
                commit_new_segments(
                    ds,
                    &index_name,
                    &canonical_column,
                    built_metas,
                    false,
                    &existing_before,
                    transaction_properties,
                )
                .await?;
                let after = load_segments(
                    ds,
                    &index_name,
                    ErrorCode::DatasetCreateIndex,
                    "load appended index",
                )
                .await?;
                let mut metrics = base_metrics(
                    "append",
                    &index_name,
                    true,
                    version_before,
                    ds,
                    &existing_before,
                    &after,
                );
                metrics.requested_fragments = Some(selected.requested);
                metrics.added_fragments = Some(selected.added);
                metrics.skipped_fragments = Some(selected.skipped);
                metrics.tasks = Some(tasks);
                Ok(metrics)
            }
        }
        "merge" | "retrain" | "consolidate" => {
            if !existed {
                return Err(invalid(format!(
                    "index '{index_name}' does not exist for mode='{mode}'"
                )));
            }
            validate_index_change_common_options(&mode, &input, replace)?;
            if index_uuid.is_some() {
                return Err(invalid(format!(
                    "index_uuid is not valid for mode='{mode}'"
                )));
            }
            let existing_type = resolve_existing_definition(
                ds,
                &index_name,
                &existing_before,
                input_type,
                input_column,
                params,
            )
            .await?;
            if matches!(mode.as_str(), "retrain" | "consolidate")
                && !is_vector_index_type(&existing_type)
            {
                return Err(invalid(format!(
                    "mode '{mode}' is only supported for vector indexes; index '{index_name}' is {existing_type}"
                )));
            }
            validate_index_change_mode_options(
                &mode,
                &input,
                existed,
                num_indices_to_merge,
                max_rows_to_consolidate,
                max_rows_per_segment,
            )?;
            let mut options = OptimizeOptions::default();
            options.index_names = Some(vec![index_name.clone()]);
            options.transaction_properties = transaction_properties.map(Arc::new);
            let mut resolved_num = None;
            match mode.as_str() {
                "merge" => {
                    let num = num_indices_to_merge.unwrap_or(1);
                    options.num_indices_to_merge = Some(num);
                    options.enable_partition_rebalancing =
                        input.enable_partition_rebalancing.unwrap_or(false);
                    options.max_rows_per_task = max_rows_per_task;
                    options.max_rows_per_segment = max_rows_per_segment;
                    options.retrain = false;
                    resolved_num = Some(num);
                }
                "retrain" => {
                    options.retrain = true;
                    options.enable_partition_rebalancing =
                        input.enable_partition_rebalancing.unwrap_or(false);
                    options.max_rows_per_task = max_rows_per_task;
                    options.max_rows_per_segment = max_rows_per_segment;
                }
                "consolidate" => {
                    if let Some(rows) = max_rows_to_consolidate {
                        options.max_rows_to_consolidate = Some(rows);
                        options.max_rows_per_task = max_rows_per_task;
                    } else if let Some(texts) = &input.segments_to_consolidate {
                        let segments = parse_uuid_list(texts)?;
                        options.segments_to_consolidate = Some(segments);
                        options.max_rows_per_task = max_rows_per_task;
                        options.max_rows_per_segment = max_rows_per_segment;
                    } else {
                        unreachable!();
                    }
                }
                _ => unreachable!(),
            }
            let plan = plan_optimize_indices(ds, &options).await.map_err(|err| {
                dataset_error(
                    &err,
                    ErrorCode::DatasetOptimizeIndices,
                    "plan optimize indices",
                )
            })?;
            let tasks = plan.tasks.len();
            let mut built = Vec::new();
            for task in &plan.tasks {
                if let Some(result) = task.execute(ds).await.map_err(|err| {
                    dataset_error(
                        &err,
                        ErrorCode::DatasetOptimizeIndices,
                        "execute optimize index task",
                    )
                })? {
                    built.push(result);
                }
            }
            let mut merged = Vec::new();
            for merge in &plan.merges {
                if let Some(result) = merge.execute(ds, &built).await.map_err(|err| {
                    dataset_error(
                        &err,
                        ErrorCode::DatasetOptimizeIndices,
                        "execute optimize index merge",
                    )
                })? {
                    merged.push(result);
                }
            }
            commit_optimize_indices(ds, merged, &options)
                .await
                .map_err(|err| {
                    dataset_error(
                        &err,
                        ErrorCode::DatasetOptimizeIndices,
                        "commit optimize indices",
                    )
                })?;
            let after = load_segments(
                ds,
                &index_name,
                ErrorCode::DatasetOptimizeIndices,
                "load optimized index",
            )
            .await?;
            let mut metrics = base_metrics(
                &mode,
                &index_name,
                false,
                version_before,
                ds,
                &existing_before,
                &after,
            );
            metrics.tasks = Some(tasks);
            metrics.num_indices_to_merge = resolved_num;
            Ok(metrics)
        }
        _ => unreachable!(),
    }
}

#[allow(clippy::too_many_arguments)]
fn apply_index_change_inner(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    options_json: *const c_char,
    fragment_ids: *const u64,
    fragment_ids_len: usize,
    out_metrics_json: *mut *mut c_char,
) -> FfiResult<()> {
    let index_name = unsafe { cstr_to_str(index_name, "index_name")? };
    let index_name = index_name.trim();
    if index_name.is_empty() {
        return Err(invalid("index_name must be non-empty"));
    }
    let index_name = index_name.to_string();
    let column = unsafe { optional_cstr_string(column, "column")? };
    let index_type = unsafe { optional_cstr_string(index_type, "index_type")? };
    let params_json = unsafe { optional_cstr_string(params_json, "params_json")? };
    let options: ApplyIndexChangeOptionsInput =
        unsafe { parse_options_json(options_json, "apply_index_change")? };
    let explicit_fragments = parse_fragment_ids(fragment_ids, fragment_ids_len)?;
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let before_version = handle.dataset().manifest.version;
    let mut ds = handle.dataset.as_ref().clone();
    let (ds, outcome) = run_with_large_stack(move || {
        let outcome = runtime::block_on(apply_index_change_async(
            &mut ds,
            index_name,
            column,
            index_type,
            params_json,
            options,
            explicit_fragments,
        ))
        .map_err(runtime_error)
        .and_then(|inner| inner);
        (ds, outcome)
    })?;
    match outcome {
        Ok(metrics) => {
            handle.refresh(ds);
            write_metrics_json(
                &metrics,
                out_metrics_json,
                "apply_index_change metrics_json",
                ErrorCode::DatasetCreateIndex,
            )
        }
        Err(err) => {
            if ds.manifest.version != before_version {
                handle.refresh(ds);
            }
            Err(err)
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_apply_index_change(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    options_json: *const c_char,
    fragment_ids: *const u64,
    fragment_ids_len: usize,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                apply_index_change_inner(
                    dataset,
                    index_name,
                    column,
                    index_type,
                    params_json,
                    options_json,
                    fragment_ids,
                    fragment_ids_len,
                    out_metrics_json,
                )
            }),
        )
    })
}

#[allow(clippy::too_many_arguments)]
unsafe fn build_index_fragment_inner(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    fragment_id: u64,
    replace: u8,
    train: u8,
) -> FfiResult<String> {
    let index_name = unsafe { cstr_to_str(index_name, "index_name")? }.trim().to_string();
    if index_name.is_empty() {
        return Err(invalid("index_name must be non-empty"));
    }
    let column = unsafe { cstr_to_str(column, "column")? }.trim().to_string();
    if column.is_empty() {
        return Err(invalid("column must be non-empty"));
    }
    let index_type = unsafe { cstr_to_str(index_type, "index_type")? }.trim().to_string();
    let params_json = unsafe { optional_cstr_string(params_json, "params_json")? };
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let mut ds = handle.dataset.as_ref().clone();
    let (ds, outcome) = run_with_large_stack(move || {
        let outcome = runtime::block_on(async {
            let canonical_type = canonical_index_type(&normalize_index_type(&index_type)).to_string();
            let canonical_column = canonicalize_lance_field_path(ds.schema(), &column, "index column")?;
            let (lance_index_type, params_box) =
                build_index_params(&canonical_type, params_json.as_deref())?;
            let fragment = fragment_id_u32(fragment_id)?;
            let groups = vec![vec![fragment]];
            let built = build_uncommitted_segments(
                &mut ds,
                &index_name,
                &canonical_column,
                lance_index_type,
                params_box.as_ref(),
                &groups,
                replace != 0,
                train != 0,
                None,
            )
            .await?;
            let segment = built
                .first()
                .ok_or_else(|| invalid("index fragment build returned no segment"))?;
            let contract = CoveringContract::of(&ds.manifest);
            let proto = segment
                .to_manifest_proto(contract)
                .map_err(|err| dataset_error(&err, ErrorCode::DatasetCreateIndex, "serialize index segment"))?;
            let encoded = proto.encode_to_vec();
            let fragments = current_fragments(&ds);
            let rows = fragments
                .iter()
                .find(|fragment| fragment.id == fragment_id)
                .and_then(|fragment| fragment.num_rows)
                .and_then(|rows| u64::try_from(rows).ok())
                .unwrap_or(0);
            let size = segment.total_size_bytes().unwrap_or(0);
            Ok::<_, FfiError>(serde_json::json!({
                "index_name": index_name,
                "fragment_id": fragment_id,
                "rows_indexed": rows,
                "size_bytes": size,
                "segment_b64": base64_encode_bytes(&encoded),
            }))
        })
        .map_err(runtime_error)
        .and_then(|inner| inner);
        (ds, outcome)
    })?;
    if ds.manifest.version != handle.dataset().manifest.version {
        handle.refresh(ds);
    }
    let value = outcome?;
    serde_json::to_string(&value)
        .map_err(|err| FfiError::new(ErrorCode::DatasetCreateIndex, format!("serialize fragment result: {err}")))
}

#[allow(clippy::too_many_arguments)]
#[no_mangle]
pub unsafe extern "C" fn lance_dataset_build_index_fragment(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    fragment_id: u64,
    replace: u8,
    train: u8,
    out_result_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_result_json, "build_index_fragment", || {
            unsafe {
                build_index_fragment_inner(
                    dataset,
                    index_name,
                    column,
                    index_type,
                    params_json,
                    fragment_id,
                    replace,
                    train,
                )
            }
        })
    })
}

#[allow(clippy::too_many_arguments)]
unsafe fn commit_index_fragments_inner(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    replace: u8,
    fragments_json: *const c_char,
) -> FfiResult<String> {
    let index_name = unsafe { cstr_to_str(index_name, "index_name")? }.trim().to_string();
    if index_name.is_empty() {
        return Err(invalid("index_name must be non-empty"));
    }
    let column = unsafe { cstr_to_str(column, "column")? }.trim().to_string();
    if column.is_empty() {
        return Err(invalid("column must be non-empty"));
    }
    let index_type = unsafe { cstr_to_str(index_type, "index_type")? }.trim().to_string();
    let params_json = unsafe { optional_cstr_string(params_json, "params_json")? };
    let fragments_text = unsafe { cstr_to_str(fragments_json, "fragments_json")? }.to_string();
    let parsed: Value = serde_json::from_str(&fragments_text)
        .map_err(|err| invalid(format!("invalid fragments_json: {err}")))?;
    let items = parsed
        .as_array()
        .ok_or_else(|| invalid("fragments_json must be a JSON array"))?;
    let mut descriptor_texts = Vec::with_capacity(items.len());
    for item in items {
        let text = item
            .get("segment_b64")
            .and_then(Value::as_str)
            .ok_or_else(|| invalid("fragment result is missing segment_b64"))?;
        descriptor_texts.push(text.to_string());
    }
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let mut ds = handle.dataset.as_ref().clone();
    let (ds, outcome) = run_with_large_stack(move || {
        let outcome = runtime::block_on(async {
            let canonical_type = canonical_index_type(&normalize_index_type(&index_type)).to_string();
            let canonical_column = canonicalize_lance_field_path(ds.schema(), &column, "index column")?;
            let (_lance_index_type, _params_box) =
                build_index_params(&canonical_type, params_json.as_deref())?;
            let contract = CoveringContract::of(&ds.manifest);
            let mut built = Vec::with_capacity(descriptor_texts.len());
            for text in descriptor_texts {
                let bytes = base64_decode_text(&text)?;
                let proto = IndexMetadataProto::decode(bytes.as_slice())
                    .map_err(|err| invalid(format!("invalid index segment descriptor: {err}")))?;
                let segment = IndexMetadata::from_manifest_proto(proto, contract).map_err(|err| {
                    dataset_error(&err, ErrorCode::DatasetCreateIndex, "decode index segment")
                })?;
                if segment.name != index_name {
                    return Err(invalid(format!(
                        "index segment belongs to '{}', not '{index_name}'",
                        segment.name
                    )));
                }
                built.push(segment);
            }
            if built.is_empty() {
                return Err(invalid("no index fragments were provided"));
            }
            let version_before = ds.manifest.version;
            let existing_before = load_segments(
                &ds,
                &index_name,
                ErrorCode::DatasetCreateIndex,
                "load indices before commit",
            )
            .await?;
            let tasks = built.len();
            commit_new_segments(
                &mut ds,
                &index_name,
                &canonical_column,
                built,
                replace != 0,
                &existing_before,
                None,
            )
            .await?;
            let after = load_segments(
                &ds,
                &index_name,
                ErrorCode::DatasetCreateIndex,
                "load committed index",
            )
            .await?;
            let mut metrics = base_metrics(
                "create",
                &index_name,
                existing_before.is_empty(),
                version_before,
                &ds,
                &existing_before,
                &after,
            );
            metrics.tasks = Some(tasks);
            Ok::<_, FfiError>(serde_json::to_value(metrics).map_err(|err| {
                FfiError::new(
                    ErrorCode::DatasetCreateIndex,
                    format!("serialize commit metrics: {err}"),
                )
            })?)
        })
        .map_err(runtime_error)
        .and_then(|inner| inner);
        (ds, outcome)
    })?;
    if ds.manifest.version != handle.dataset().manifest.version {
        handle.refresh(ds);
    }
    let value = outcome?;
    serde_json::to_string(&value)
        .map_err(|err| FfiError::new(ErrorCode::DatasetCreateIndex, format!("serialize commit result: {err}")))
}

#[allow(clippy::too_many_arguments)]
#[no_mangle]
pub unsafe extern "C" fn lance_dataset_commit_index_fragments(
    dataset: *mut c_void,
    index_name: *const c_char,
    column: *const c_char,
    index_type: *const c_char,
    params_json: *const c_char,
    replace: u8,
    fragments_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_metrics_json, "commit_index_fragments", || {
            unsafe {
                commit_index_fragments_inner(
                    dataset,
                    index_name,
                    column,
                    index_type,
                    params_json,
                    replace,
                    fragments_json,
                )
            }
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_fragment_ids_json(
    dataset: *mut c_void,
    out_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_json, "fragment_ids_json", || {
            let handle = unsafe { dataset_handle_mut(dataset)? };
            let fragments = current_fragments(handle.dataset());
            let values: Vec<Value> = fragments
                .into_iter()
                .map(|fragment| {
                    serde_json::json!({
                        "fragment_id": fragment.id,
                        "rows": fragment.num_rows.unwrap_or(0),
                        "bytes": fragment.bytes,
                    })
                })
                .collect();
            serde_json::to_string(&values).map_err(|err| {
                FfiError::new(ErrorCode::DatasetDescribeIndices, format!("serialize fragments: {err}"))
            })
        })
    })
}

#[cfg(test)]
#[path = "index_lifecycle_tests.rs"]
mod tests;
