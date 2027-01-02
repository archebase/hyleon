use std::collections::HashSet;
use std::ffi::{c_char, c_void};
use std::fmt::Display;
use std::sync::Arc;

use arrow_array::{Array, BooleanArray, RecordBatch};
use arrow_schema::Schema as ArrowSchema;
use futures::TryStreamExt;
use lance::dataset::builder::DatasetBuilder;
use lance::dataset::mem_wal::scanner::{
    LsmDataSourceCollector, LsmPointLookupPlanner, LsmScanner, ShardSnapshot,
};
use lance::dataset::mem_wal::util::sstable_uri;
use lance::dataset::mem_wal::{
    arrow_schema_with_field_ids, reconcile_batches, DatasetMemWalExt, ShardManifestStore, TOMBSTONE,
};
use lance::dataset::optimize::{compact_files, CompactionMetrics, CompactionOptions};
use lance::dataset::transaction::{Operation, Transaction};
use lance::dataset::{
    CommitBuilder, InsertBuilder, MergeInsertBuilder, MergeInsertJob, MergeStats, WhenMatched,
    WhenNotMatched, WriteMode, WriteParams,
};
use lance::deps::datafusion::common::ScalarValue;
use lance::index::DatasetIndexExt;
use lance::Dataset;
use lance_arrow::json::convert_json_columns;
use lance_index::is_system_index;
use lance_index::mem_wal::{
    CompactedSsTable, MemWalIndexDetails, ShardId, ShardManifest, ShardStatus, SsTable,
    MEM_WAL_INDEX_NAME,
};
use lance_index::optimize::OptimizeOptions;
use object_store::path::Path as ObjectPath;
use serde::{Deserialize, Serialize};

use crate::error::ErrorCode;
use crate::runtime;

use super::index::resolve_optimize_index_mode;
use super::optimize_fragments::compact_selected_fragments;
use super::outcome;
use super::output::{to_c_status, write_metrics_json};
use super::types::MemWalVisibility;
use super::util::{dataset_handle_mut, parse_options_json, runtime_error, FfiError, FfiResult};

const MEM_WAL_STAGE: &str = "mem_wal_compaction";
const FRAGMENT_STAGE: &str = "fragment_compaction";
const INDEX_STAGE: &str = "index_maintenance";

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct OptimizeOptionsInput {
    target_rows_per_fragment: Option<usize>,
    max_rows_per_group: Option<usize>,
    max_bytes_per_file: Option<usize>,
    materialize_deletions: Option<bool>,
    materialize_deletions_threshold: Option<f32>,
    num_threads: Option<usize>,
    batch_size: Option<usize>,
    defer_index_remap: Option<bool>,
    max_source_fragments: Option<usize>,
    max_source_rows: Option<usize>,
    max_source_bytes: Option<u64>,
    max_overlays_per_fragment: Option<usize>,
    fragments: Option<Vec<u64>>,
    mem_wal_compaction: Option<bool>,
    retain_mem_wal_sstables: Option<bool>,
    fragment_compaction: Option<bool>,
    max_mem_wal_generations: Option<usize>,
    max_mem_wal_rows: Option<u64>,
    max_mem_wal_bytes: Option<u64>,
    require_full_mem_wal_visibility: Option<bool>,
    index_maintenance: Option<bool>,
    index_mode: Option<String>,
    num_indices_to_merge: Option<usize>,
}

#[allow(clippy::struct_excessive_bools)]
struct ParsedOptimizeOptions {
    compaction: CompactionOptions,
    mem_wal_compaction: bool,
    retain_mem_wal_sstables: bool,
    fragment_compaction: bool,
    max_mem_wal_generations: usize,
    max_mem_wal_rows: u64,
    max_mem_wal_bytes: u64,
    require_full_mem_wal_visibility: bool,
    index_maintenance: bool,
    index_optimize: OptimizeOptions,
    fragments: Option<Vec<u64>>,
}

#[derive(Debug, Serialize)]
struct OptimizeMetrics {
    #[serde(skip_serializing_if = "Option::is_none")]
    mem_wal_compaction: Option<serde_json::Value>,
    fragment_compaction: Option<CompactionMetrics>,
}

type StageError = (&'static str, String, Vec<&'static str>);

fn detail(what: &str, err: impl Display) -> String {
    format!("{what}: {err}")
}

fn invalid(message: impl Into<String>) -> FfiError {
    FfiError::new(ErrorCode::InvalidArgument, message)
}

fn stage_error(
    stage: &'static str,
    message: impl Into<String>,
    completed: &[&'static str],
) -> StageError {
    (stage, message.into(), completed.to_vec())
}

fn into_optimize_error((stage, message, completed): StageError) -> FfiError {
    let completed = if completed.is_empty() {
        String::from("none")
    } else {
        completed.join(", ")
    };
    FfiError::new(
        ErrorCode::DatasetOptimize,
        format!("optimize stage {stage} failed: {message} (completed: {completed})"),
    )
}

fn parse_index_optimize_options(
    index_mode: Option<String>,
    num_indices_to_merge: Option<usize>,
) -> FfiResult<OptimizeOptions> {
    let mode = index_mode.map_or_else(
        || String::from("append"),
        |mode| mode.trim().to_ascii_lowercase(),
    );
    let resolved = resolve_optimize_index_mode(&mode, num_indices_to_merge)?;
    Ok(resolved.options)
}

fn parse_optimize_options_json(options_json: *const c_char) -> FfiResult<ParsedOptimizeOptions> {
    let input: OptimizeOptionsInput = unsafe { parse_options_json(options_json, "optimize") }?;
    let mut compaction = CompactionOptions::default();
    macro_rules! apply {
        ($($field:ident),*) => { $(compaction.$field = input.$field.unwrap_or(compaction.$field);)* };
    }
    apply!(
        target_rows_per_fragment,
        max_rows_per_group,
        materialize_deletions,
        materialize_deletions_threshold,
        defer_index_remap
    );
    compaction.max_bytes_per_file = input.max_bytes_per_file;
    compaction.num_threads = input.num_threads;
    compaction.batch_size = input.batch_size;
    compaction.max_source_fragments = input.max_source_fragments.filter(|v| *v > 0);
    compaction.max_source_rows = input.max_source_rows.filter(|v| *v > 0);
    compaction.max_source_bytes = input.max_source_bytes.filter(|v| *v > 0);
    compaction.max_overlays_per_fragment = input
        .max_overlays_per_fragment
        .or(compaction.max_overlays_per_fragment);
    compaction
        .validate()
        .map_err(|err| invalid(detail("optimize compaction options", err)))?;
    let index_optimize =
        parse_index_optimize_options(input.index_mode, input.num_indices_to_merge)?;
    Ok(ParsedOptimizeOptions {
        compaction,
        mem_wal_compaction: input.mem_wal_compaction.unwrap_or(true),
        retain_mem_wal_sstables: input.retain_mem_wal_sstables.unwrap_or(false),
        fragment_compaction: input.fragment_compaction.unwrap_or(true),
        max_mem_wal_generations: input.max_mem_wal_generations.unwrap_or(0),
        max_mem_wal_rows: input.max_mem_wal_rows.unwrap_or(0),
        max_mem_wal_bytes: input.max_mem_wal_bytes.unwrap_or(0),
        require_full_mem_wal_visibility: input.require_full_mem_wal_visibility.unwrap_or(false),
        index_maintenance: input.index_maintenance.unwrap_or(true),
        index_optimize,
        fragments: input.fragments,
    })
}

struct ShardSelection {
    shard_id: ShardId,
    shard_spec_id: u32,
    sstables: Vec<SsTable>,
    final_generation: u64,
    snapshot: ShardSnapshot,
}

#[allow(deprecated)]
fn derived_store_params(
    params: Option<&lance::io::ObjectStoreParams>,
) -> lance::io::ObjectStoreParams {
    let mut derived = params.cloned().unwrap_or_default();
    derived.object_store = None;
    derived
}

async fn open_with_params(dataset: &Dataset, uri: &str) -> Result<Dataset, String> {
    let mut builder = DatasetBuilder::from_uri(uri).with_session(dataset.session());
    if let Some(params) = dataset.store_params() {
        builder = builder.with_store_params(derived_store_params(Some(params)));
    }
    builder
        .load()
        .await
        .map_err(|err| detail(&format!("open dataset '{uri}'"), err))
}

async fn open_gen(
    dataset: &Dataset,
    dir_id: &str,
    shard_id: ShardId,
    path: &str,
) -> Result<Dataset, String> {
    open_with_params(
        dataset,
        &sstable_uri(dataset.uri(), dir_id, &shard_id, path),
    )
    .await
}

const fn is_retryable_commit_conflict(err: &lance_core::Error) -> bool {
    matches!(
        err,
        lance_core::Error::RetryableCommitConflict { .. }
            | lance_core::Error::CommitConflict { .. }
            | lance_core::Error::TooMuchWriteContention { .. }
    )
}

async fn refresh_after_conflict(
    dataset: &mut Dataset,
    shard_id: ShardId,
    final_generation: u64,
) -> Result<bool, String> {
    let latest = open_with_params(dataset, dataset.uri()).await?;
    let compacted = latest
        .mem_wal_index_details()
        .await
        .map_err(|err| detail("read MemWAL details after conflict", err))?
        .map_or(0, |details| {
            details
                .compacted_sstables
                .iter()
                .find(|entry| entry.shard_id == shard_id)
                .map_or(0, |entry| entry.generation)
        });
    *dataset = latest;
    Ok(compacted >= final_generation)
}

async fn generation_has_tombstone(generation: &Dataset) -> Result<bool, String> {
    let Some(tombstone) = generation.schema().field(TOMBSTONE) else {
        return Ok(false);
    };
    let mut scanner = generation.scan();
    scanner
        .project(&[tombstone.name.as_str()])
        .map_err(|err| detail("scan generation tombstone", err))?;
    let batch = scanner
        .try_into_batch()
        .await
        .map_err(|err| detail("scan generation tombstone", err))?;
    let Some(column) = batch.column_by_name(&tombstone.name) else {
        return Ok(false);
    };
    let flags = column
        .as_any()
        .downcast_ref::<BooleanArray>()
        .ok_or_else(|| String::from("generation tombstone column is not boolean"))?;
    Ok(flags.iter().any(|value| value == Some(true)))
}

async fn collect_tombstone_candidates(
    dataset: &Dataset,
    dir_id: &str,
    selection: &ShardSelection,
    pk_field_ids: &[i32],
) -> Result<HashSet<Vec<ScalarValue>>, String> {
    let mut candidates = HashSet::new();
    for sstable in &selection.sstables {
        let generation = open_gen(dataset, dir_id, selection.shard_id, &sstable.path).await?;
        let schema = generation.schema();
        let Some(tombstone) = schema.field(TOMBSTONE) else {
            continue;
        };
        let mut key_names = Vec::with_capacity(pk_field_ids.len());
        for field_id in pk_field_ids {
            let field = schema
                .field_by_id(*field_id)
                .ok_or_else(|| detail("missing primary key field", field_id))?;
            key_names.push(field.name.clone());
        }
        let tombstone_name = tombstone.name.clone();
        let mut projection = key_names.clone();
        projection.push(tombstone_name.clone());
        let reason = format!("scan generation {}", sstable.generation);
        let mut scanner = generation.scan();
        scanner
            .project(&projection)
            .map_err(|err| detail(&reason, err))?;
        let batch = scanner
            .try_into_batch()
            .await
            .map_err(|err| detail(&reason, err))?;
        let Some(flags) = batch
            .column_by_name(&tombstone_name)
            .and_then(|column| column.as_any().downcast_ref::<BooleanArray>())
        else {
            continue;
        };
        for row in 0..batch.num_rows() {
            if !flags.value(row) {
                continue;
            }
            let mut key = Vec::with_capacity(key_names.len());
            for name in &key_names {
                let column = batch
                    .column_by_name(name)
                    .ok_or_else(|| detail("missing primary key column", name))?;
                key.push(
                    ScalarValue::try_from_array(column.as_ref(), row)
                        .map_err(|err| detail("read primary key value", err))?,
                );
            }
            candidates.insert(key);
        }
    }
    Ok(candidates)
}

fn tombstone_delete_batches(
    batch: &RecordBatch,
    pk_columns: &[String],
) -> Result<Vec<RecordBatch>, String> {
    if batch.num_rows() == 0 {
        return Ok(Vec::new());
    }
    let flags = batch
        .column_by_name(TOMBSTONE)
        .and_then(|column| column.as_any().downcast_ref::<BooleanArray>())
        .ok_or_else(|| String::from("point lookup result is missing boolean _tombstone"))?;
    let keep: Vec<bool> = (0..batch.num_rows()).map(|row| flags.value(row)).collect();
    if !keep.iter().any(|value| *value) {
        return Ok(Vec::new());
    }
    let filtered = arrow::compute::filter_record_batch(batch, &BooleanArray::from(keep))
        .map_err(|err| detail("filter tombstone keys", err))?;
    let indices: Vec<usize> = pk_columns
        .iter()
        .map(|name| {
            filtered
                .schema()
                .index_of(name)
                .map_err(|err| detail(&format!("project primary key {name}"), err))
        })
        .collect::<Result<_, _>>()?;
    let projected = filtered
        .project(&indices)
        .map_err(|err| detail("project tombstone keys", err))?;
    Ok(vec![projected])
}

#[allow(clippy::too_many_arguments)]
fn pass_job(
    dataset: &Dataset,
    pk_columns: &[String],
    dir_id: &str,
    shard_id: ShardId,
    final_generation: u64,
    when_matched: WhenMatched,
    insert: bool,
    mark_compacted: bool,
) -> Result<MergeInsertJob, String> {
    let mut builder = MergeInsertBuilder::try_new(Arc::new(dataset.clone()), pk_columns.to_vec())
        .map_err(|err| detail("plan MemWAL merge pass", err))?;
    let not_matched = if insert {
        WhenNotMatched::InsertAll
    } else {
        WhenNotMatched::DoNothing
    };
    builder
        .when_matched(when_matched)
        .when_not_matched(not_matched);
    if mark_compacted {
        let compacted = vec![CompactedSsTable::new(shard_id, final_generation)];
        builder.mark_sstables_as_compacted(dir_id, compacted);
    }
    builder
        .try_build()
        .map_err(|err| detail("plan MemWAL merge pass", err))
}

async fn commit_with_conflict_retry<F>(
    dataset: &mut Dataset,
    shard_id: ShardId,
    final_generation: u64,
    label: &str,
    mut build_operation: F,
) -> Result<(), String>
where
    F: AsyncFnMut(&Dataset) -> Result<Operation, String>,
{
    for attempt in 0..3 {
        let operation = build_operation(&*dataset).await?;
        let transaction = Transaction::new(dataset.manifest.version, operation, None);
        match CommitBuilder::new(Arc::new(dataset.clone()))
            .execute(transaction)
            .await
        {
            Ok(new_dataset) => {
                *dataset = new_dataset;
                return Ok(());
            }
            Err(err) if is_retryable_commit_conflict(&err) && attempt < 2 => {
                if refresh_after_conflict(dataset, shard_id, final_generation).await? {
                    return Ok(());
                }
            }
            Err(err) => return Err(detail(label, err)),
        }
    }
    Err(format!("{label}: too many retryable conflicts"))
}

async fn commit_mem_wal_state(
    dataset: &mut Dataset,
    dir_id: &str,
    shard_id: ShardId,
    final_generation: u64,
) -> Result<(), String> {
    commit_with_conflict_retry(
        dataset,
        shard_id,
        final_generation,
        "commit MemWAL state",
        async |_| {
            Ok(Operation::UpdateMemWalState {
                compacted_sstables: vec![CompactedSsTable::new(shard_id, final_generation)],
                dir_id: dir_id.to_string(),
            })
        },
    )
    .await
}

fn lsm_scanner(
    dataset: &Dataset,
    schema: Arc<ArrowSchema>,
    snapshot: ShardSnapshot,
    pk_columns: Vec<String>,
    dir_id: &str,
) -> LsmScanner {
    let mut scanner = LsmScanner::without_base_table(
        schema,
        dataset.uri().to_string(),
        vec![snapshot],
        pk_columns,
    )
    .with_identity_schema(Arc::new(arrow_schema_with_field_ids(dataset.schema())))
    .with_mem_wal_dir_id(dir_id)
    .with_session(dataset.session());
    if let Some(params) = dataset.store_params() {
        scanner = scanner.with_store_params(derived_store_params(Some(params)));
    }
    scanner
}

async fn scan_live_batches(scanner: LsmScanner) -> Result<Vec<RecordBatch>, String> {
    let stream = scanner
        .try_into_stream()
        .await
        .map_err(|err| detail("scan MemWAL generations", err))?;
    let batches = stream
        .try_collect::<Vec<_>>()
        .await
        .map_err(|err| detail("scan MemWAL generations", err))?;
    Ok(batches
        .into_iter()
        .filter(|batch| batch.num_rows() > 0)
        .collect())
}

async fn compact_pk_shard(
    dataset: &mut Dataset,
    dir_id: &str,
    selection: &ShardSelection,
    pk_columns: &[String],
    pk_field_ids: &[i32],
    totals: &mut Option<serde_json::Value>,
) -> Result<(), String> {
    let base_schema: Arc<ArrowSchema> = Arc::new(dataset.schema().into());
    let identity_schema = Arc::new(arrow_schema_with_field_ids(dataset.schema()));
    let candidates = collect_tombstone_candidates(dataset, dir_id, selection, pk_field_ids).await?;
    let delete_batches = if candidates.is_empty() {
        Vec::new()
    } else {
        let keys: Vec<Vec<ScalarValue>> = candidates.into_iter().collect();
        let collector = LsmDataSourceCollector::without_base_table(
            dataset.uri().to_string(),
            vec![selection.snapshot.clone()],
        )
        .with_mem_wal_dir_id(dir_id);
        let mut planner =
            LsmPointLookupPlanner::new(collector, pk_columns.to_vec(), Arc::clone(&base_schema))
                .map_err(|err| detail("plan point lookup", err))?
                .with_identity_schema(identity_schema);
        planner = planner.with_session(dataset.session());
        if let Some(params) = dataset.store_params() {
            planner = planner.with_store_params(derived_store_params(Some(params)));
        }
        let batch = planner
            .lookup_many_keep_tombstone(&keys, Some(pk_columns))
            .await
            .map_err(|err| detail("resolve tombstone keys", err))?;
        tombstone_delete_batches(&batch, pk_columns)?
    };
    let scanner = lsm_scanner(
        dataset,
        Arc::clone(&base_schema),
        selection.snapshot.clone(),
        pk_columns.to_vec(),
        dir_id,
    );
    let upsert_batches = scan_live_batches(scanner).await?;
    if delete_batches.is_empty() && upsert_batches.is_empty() {
        return commit_mem_wal_state(
            dataset,
            dir_id,
            selection.shard_id,
            selection.final_generation,
        )
        .await;
    }
    let passes = [
        (!delete_batches.is_empty()).then_some((
            delete_batches,
            WhenMatched::Delete,
            false,
            upsert_batches.is_empty(),
        )),
        (!upsert_batches.is_empty()).then_some((
            upsert_batches,
            WhenMatched::UpdateAll,
            true,
            true,
        )),
    ];
    for (batches, matched, insert, mark) in passes.into_iter().flatten() {
        let job = pass_job(
            dataset,
            pk_columns,
            dir_id,
            selection.shard_id,
            selection.final_generation,
            matched,
            insert,
            mark,
        )?;
        let (new_dataset, stats) = job
            .execute_batches(batches)
            .await
            .map_err(|err| detail("MemWAL merge pass", err))?;
        *dataset = (*new_dataset).clone();
        add_merge_stats(totals, &stats);
    }
    Ok(())
}

fn add_merge_stats(target: &mut Option<serde_json::Value>, stats: &MergeStats) {
    let next = serde_json::json!({
        "num_inserted_rows": stats.num_inserted_rows,
        "num_updated_rows": stats.num_updated_rows,
        "num_deleted_rows": stats.num_deleted_rows,
        "num_attempts": stats.num_attempts,
        "bytes_written": stats.bytes_written,
        "num_files_written": stats.num_files_written,
        "num_skipped_duplicates": stats.num_skipped_duplicates,
    });
    let Some(serde_json::Value::Object(current)) = target else {
        *target = Some(next);
        return;
    };
    for (key, value) in next.as_object().unwrap() {
        let entry = current
            .entry(key.clone())
            .or_insert(serde_json::Value::from(0));
        let sum = entry.as_u64().unwrap_or(0) + value.as_u64().unwrap_or(0);
        *entry = serde_json::Value::from(sum);
    }
}

async fn scan_append_only_batches(
    dataset: &Dataset,
    dir_id: &str,
    selection: &ShardSelection,
) -> Result<Vec<RecordBatch>, String> {
    let target_schema = Arc::new(arrow_schema_with_field_ids(dataset.schema()));
    let mut batches_out = Vec::new();
    for sstable in &selection.sstables {
        let generation = open_gen(dataset, dir_id, selection.shard_id, &sstable.path).await?;
        if generation_has_tombstone(&generation).await? {
            return Err(format!(
                "non-primary-key MemWAL table has tombstone rows in generation {} of shard {}",
                sstable.generation, selection.shard_id
            ));
        }
        let reason = format!("scan generation {}", sstable.generation);
        let source_schema = arrow_schema_with_field_ids(generation.schema());
        let scanner = generation.scan();
        let stream = scanner
            .try_into_stream()
            .await
            .map_err(|err| detail(&reason, err))?;
        let batches = stream
            .try_collect::<Vec<_>>()
            .await
            .map_err(|err| detail(&reason, err))?;
        let batches = batches
            .into_iter()
            .map(|batch| convert_json_columns(&batch))
            .collect::<Result<Vec<_>, _>>()
            .map_err(|err| detail(&reason, err))?;
        let batches = reconcile_batches(&source_schema, &target_schema, &[], batches)
            .map_err(|err| detail(&reason, err))?;
        batches_out.extend(batches.into_iter().filter(|batch| batch.num_rows() > 0));
    }
    Ok(batches_out)
}

async fn compact_append_only_shard(
    dataset: &mut Dataset,
    dir_id: &str,
    selection: &ShardSelection,
) -> Result<(), String> {
    let batches = scan_append_only_batches(dataset, dir_id, selection).await?;
    if batches.is_empty() {
        return commit_mem_wal_state(
            dataset,
            dir_id,
            selection.shard_id,
            selection.final_generation,
        )
        .await;
    }
    let write_params = WriteParams {
        mode: WriteMode::Append,
        ..Default::default()
    };
    commit_with_conflict_retry(
        dataset,
        selection.shard_id,
        selection.final_generation,
        "commit MemWAL compaction",
        async |dataset| {
            let append_txn = InsertBuilder::new(Arc::new(dataset.clone()))
                .with_params(&write_params)
                .execute_uncommitted(batches.clone())
                .await
                .map_err(|err| detail("write base fragments", err))?;
            let Operation::Append { fragments } = append_txn.operation else {
                return Err(String::from(
                    "unexpected transaction operation for append-only compaction",
                ));
            };
            Ok(Operation::Update {
                removed_fragment_ids: Vec::new(),
                updated_fragments: Vec::new(),
                new_fragments: fragments,
                fields_modified: Vec::new(),
                compacted_sstables: vec![CompactedSsTable::new(
                    selection.shard_id,
                    selection.final_generation,
                )],
                mem_wal_dir_id: Some(dir_id.to_string()),
                fields_for_preserving_frag_bitmap: Vec::new(),
                update_mode: None,
                inserted_rows_filter: None,
                updated_fragment_offsets: None,
            })
        },
    )
    .await
}

#[allow(clippy::too_many_lines, clippy::cognitive_complexity)]
async fn compact_mem_wal(
    dataset: &mut Dataset,
    details: &MemWalIndexDetails,
    options: &ParsedOptimizeOptions,
    visibility: Option<Arc<MemWalVisibility>>,
) -> Result<Option<serde_json::Value>, String> {
    let shard_ids = dataset
        .list_mem_wal_latest_shard_ids()
        .await
        .map_err(|err| detail("list MemWAL shards", err))?;
    if shard_ids.is_empty() {
        return Ok(None);
    }
    let object_store = dataset
        .object_store(None)
        .await
        .map_err(|err| detail("open object store", err))?;
    let base_path: ObjectPath = dataset.branch_location().path;
    let pk_fields: Vec<(i32, String)> = dataset
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| (field.id, field.name.clone()))
        .collect();
    let pk_columns: Vec<String> = pk_fields.iter().map(|(_, name)| name.clone()).collect();
    let pk_field_ids: Vec<i32> = pk_fields.iter().map(|(id, _)| *id).collect();
    let mut merge_metrics: Option<serde_json::Value> = None;
    let mut used_generations = 0usize;
    let mut used_rows = 0u64;
    let mut used_bytes = 0u64;
    let mut selection_stopped = false;
    for shard_id in shard_ids {
        if selection_stopped {
            break;
        }
        let store = ShardManifestStore::new(
            object_store.clone(),
            &base_path,
            &details.dir_id,
            shard_id,
            2,
        );
        let manifest = store
            .latest()
            .await
            .map_err(|err| detail(&format!("read manifest for shard {shard_id}"), err))?;
        let Some(manifest) = manifest else {
            continue;
        };
        if manifest.status != ShardStatus::Active {
            continue;
        }
        let compacted = details
            .compacted_sstables
            .iter()
            .find(|entry| entry.shard_id == shard_id)
            .map_or(0, |entry| entry.generation);
        let mut candidates: Vec<SsTable> = manifest
            .sstables
            .iter()
            .filter(|sstable| sstable.generation > compacted)
            .cloned()
            .collect();
        candidates.sort_by_key(|sstable| sstable.generation);
        if candidates.is_empty() {
            continue;
        }
        if let Some(visibility) = visibility
            .as_deref()
            .filter(|visibility| visibility.ranges_active)
        {
            let shard_text = shard_id.to_string();
            candidates.retain(|sstable| {
                visibility
                    .visible_sstables
                    .contains(&(shard_text.clone(), sstable.generation))
            });
        } else {
            for (expected, sstable) in (compacted + 1..).zip(candidates.iter()) {
                if sstable.generation != expected {
                    return Err(format!(
                        "non-contiguous MemWAL generations for shard {shard_id}: expected generation {expected}, found {}",
                        sstable.generation
                    ));
                }
            }
        }
        if candidates.is_empty() {
            continue;
        }
        let mut selected = Vec::new();
        for sstable in candidates {
            if options.max_mem_wal_generations > 0
                && used_generations >= options.max_mem_wal_generations
            {
                selection_stopped = true;
                break;
            }
            let rows = sstable.physical_rows;
            let bytes = sstable.in_memory_bytes;
            let overflow = (options.max_mem_wal_rows > 0
                && rows
                    .is_none_or(|rows| used_rows.saturating_add(rows) > options.max_mem_wal_rows))
                || (options.max_mem_wal_bytes > 0
                    && bytes.is_none_or(|bytes| {
                        used_bytes.saturating_add(bytes) > options.max_mem_wal_bytes
                    }));
            if overflow {
                selection_stopped = true;
                break;
            }
            used_rows += rows.unwrap_or(0);
            used_bytes += bytes.unwrap_or(0);
            used_generations += 1;
            selected.push(sstable);
        }
        let covered_generation = selected
            .last()
            .map_or(compacted, |sstable| sstable.generation);
        if options.require_full_mem_wal_visibility {
            if let Some(visibility) = visibility
                .as_deref()
                .filter(|visibility| visibility.ranges_active)
            {
                let shard_text = shard_id.to_string();
                let has_uncompacted_visible =
                    visibility
                        .visible_sstables
                        .iter()
                        .any(|(shard, generation)| {
                            shard == &shard_text
                                && *generation > compacted
                                && *generation > covered_generation
                        });
                if has_uncompacted_visible {
                    return Err(format!(
                        "MemWAL visibility at cutoff requires generations beyond the compacted prefix for shard {shard_id}"
                    ));
                }
            }
        }
        if selected.is_empty() {
            continue;
        }
        let final_generation = selected.last().unwrap().generation;
        let mut snapshot = ShardSnapshot::new(shard_id)
            .with_spec_id(manifest.shard_spec_id)
            .with_current_generation(manifest.current_generation);
        for sstable in &selected {
            snapshot = snapshot.with_sstable(sstable.generation, sstable.path.clone());
        }
        let selection = ShardSelection {
            shard_id,
            shard_spec_id: manifest.shard_spec_id,
            sstables: selected,
            final_generation,
            snapshot,
        };
        if pk_columns.is_empty() {
            compact_append_only_shard(dataset, &details.dir_id, &selection)
                .await
                .map_err(|err| detail(&format!("shard {shard_id}"), err))?;
        } else {
            compact_pk_shard(
                dataset,
                &details.dir_id,
                &selection,
                &pk_columns,
                &pk_field_ids,
                &mut merge_metrics,
            )
            .await
            .map_err(|err| detail(&format!("shard {shard_id}"), err))?;
        }
        if !options.retain_mem_wal_sstables {
            let (epoch, _) = store
                .claim_epoch(selection.shard_spec_id)
                .await
                .map_err(|err| {
                    detail(
                        &format!("shard {shard_id}: manifest update failed after data commit"),
                        err,
                    )
                })?;
            store
                .commit_update(epoch, |current| ShardManifest {
                    version: current.next_version(),
                    sstables: current
                        .sstables
                        .iter()
                        .filter(|sstable| sstable.generation > final_generation)
                        .cloned()
                        .collect(),
                    ..current.clone()
                })
                .await
                .map_err(|err| {
                    detail(
                        &format!("shard {shard_id}: manifest update failed after data commit"),
                        err,
                    )
                })?;
        }
    }
    Ok(merge_metrics)
}

async fn run_optimize_stages(
    dataset: &mut Dataset,
    options: &ParsedOptimizeOptions,
    visibility: Option<Arc<MemWalVisibility>>,
) -> Result<OptimizeMetrics, StageError> {
    let mut completed = Vec::new();
    let mut mem_wal_metrics = None;
    let mut mem_wal_ran = false;
    if options.mem_wal_compaction {
        let details = dataset.mem_wal_index_details().await.map_err(|err| {
            stage_error(
                MEM_WAL_STAGE,
                detail("read MemWAL index details", err),
                &completed,
            )
        })?;
        if let Some(details) = details {
            mem_wal_ran = true;
            mem_wal_metrics = compact_mem_wal(dataset, &details, options, visibility.clone())
                .await
                .map_err(|message| stage_error(MEM_WAL_STAGE, message, &completed))?;
        }
    }
    if mem_wal_ran {
        completed.push(MEM_WAL_STAGE);
    }
    let compaction_metrics = if options.fragment_compaction {
        let metrics = if let Some(fragments) = options.fragments.as_deref() {
            compact_selected_fragments(dataset, &options.compaction, fragments).await
        } else {
            compact_files(dataset, options.compaction.clone(), None)
                .await
                .map_err(|err| err.to_string())
        }
        .map_err(|err| stage_error(FRAGMENT_STAGE, err, &completed))?;
        completed.push(FRAGMENT_STAGE);
        Some(metrics)
    } else {
        None
    };
    if options.index_maintenance {
        let indices = dataset
            .load_indices()
            .await
            .map_err(|err| stage_error(INDEX_STAGE, detail("load indices", err), &completed))?;
        if indices.iter().any(|index| !is_system_index(index)) {
            dataset
                .optimize_indices(&options.index_optimize)
                .await
                .map_err(|err| stage_error(INDEX_STAGE, err.to_string(), &completed))?;
            completed.push(INDEX_STAGE);
        }
    }
    Ok(OptimizeMetrics {
        mem_wal_compaction: mem_wal_metrics,
        fragment_compaction: compaction_metrics,
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_optimize_with_options(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                dataset_optimize_with_options_inner(dataset, options_json, out_metrics_json)
            }),
        )
    })
}

fn dataset_optimize_with_options_inner(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> FfiResult<()> {
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let options = parse_optimize_options_json(options_json)?;
    let visibility = handle.mem_wal_visibility.clone();
    let dataset_value = handle.dataset.as_ref().clone();
    let (dataset_value, outcome) = runtime::block_on(async move {
        let mut dataset_value = dataset_value;
        let outcome = run_optimize_stages(&mut dataset_value, &options, visibility).await;
        (dataset_value, outcome)
    })
    .map_err(runtime_error)?;
    handle.refresh(dataset_value);
    let metrics = outcome.map_err(into_optimize_error)?;
    write_metrics_json(
        &metrics,
        out_metrics_json,
        "optimize metrics_json",
        ErrorCode::DatasetOptimize,
    )
}

async fn detach_mem_wal(
    dataset: &mut Dataset,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<()> {
    let details = dataset.mem_wal_index_details().await.map_err(|err| {
        FfiError::new(
            ErrorCode::MemWalInit,
            detail("read MemWAL index details", err),
        )
    })?;
    let Some(details) = details else {
        return Ok(());
    };
    let options = ParsedOptimizeOptions {
        compaction: CompactionOptions::default(),
        mem_wal_compaction: true,
        retain_mem_wal_sstables: true,
        fragment_compaction: false,
        max_mem_wal_generations: 0,
        max_mem_wal_rows: 0,
        max_mem_wal_bytes: 0,
        require_full_mem_wal_visibility: false,
        index_maintenance: false,
        index_optimize: OptimizeOptions::append(),
        fragments: None,
    };
    compact_mem_wal(dataset, &details, &options, visibility)
        .await
        .map_err(|message| {
            FfiError::new(
                ErrorCode::DatasetOptimize,
                format!("detach MemWAL: compact MemWAL generations: {message}"),
            )
        })?;
    let index = dataset
        .load_index_by_name(MEM_WAL_INDEX_NAME)
        .await
        .map_err(|err| FfiError::new(ErrorCode::MemWalInit, detail("load MemWAL index", err)))?
        .ok_or_else(|| {
            FfiError::new(
                ErrorCode::MemWalInit,
                "detach MemWAL: MemWAL index not found",
            )
        })?;
    let transaction = Transaction::new(
        dataset.manifest.version,
        Operation::CreateIndex {
            new_indices: Vec::new(),
            removed_indices: vec![index],
        },
        None,
    );
    let new_dataset = CommitBuilder::new(Arc::new(dataset.clone()))
        .execute(transaction)
        .await
        .map_err(|err| FfiError::new(ErrorCode::MemWalInit, detail("remove MemWAL index", err)))?;
    *dataset = new_dataset;
    Ok(())
}

fn dataset_mem_wal_detach_inner(dataset: *mut c_void) -> FfiResult<()> {
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let visibility = handle.mem_wal_visibility.clone();
    let dataset_value = handle.dataset.as_ref().clone();
    let (dataset_value, outcome) = runtime::block_on(async move {
        let mut dataset_value = dataset_value;
        let outcome = detach_mem_wal(&mut dataset_value, visibility).await;
        (dataset_value, outcome)
    })
    .map_err(runtime_error)?;
    handle.refresh(dataset_value);
    outcome
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_detach(dataset: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(dataset_mem_wal_detach_inner(dataset)) })
}

#[cfg(test)]
#[path = "optimize_tests.rs"]
mod tests;
