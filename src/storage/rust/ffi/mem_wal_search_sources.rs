use std::collections::hash_map::Entry;
use std::collections::HashMap;
use std::sync::Arc;

use arrow::row::RowConverter;
use arrow_array::{new_null_array, Array, ArrayRef, Float32Array, RecordBatch, UInt64Array};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::arrow_schema_with_field_ids;
use lance::dataset::mem_wal::scanner::{InMemoryMemTableRef, InMemoryMemTables, LsmScanner};
use lance::dataset::mem_wal::util::sstable_uri;
use lance::deps::datafusion::common::tree_node::{Transformed, TreeNode};
use lance::deps::datafusion::common::ScalarValue;
use lance::deps::datafusion::logical_expr::Expr;
use lance::Dataset;
use lance_core::datatypes::Schema as LanceSchema;
use lance_index::mem_wal::ShardId;
use lance_index::scalar::FullTextSearchQuery;

use crate::constants::{DISTANCE_COLUMN, SCORE_COLUMN};
use crate::error::ErrorCode;

use super::super::knn_scan::{
    build_knn_scanner as build_dataset_knn_scanner, KnnQuery, KnnScanConfig,
};
use super::super::mem_wal_replay::{open_generation, MemWalReadSnapshot};
use super::super::types::DatasetHandle;
use super::super::util::{block_on_result, FfiError, FfiResult};
use super::{
    apply_lsm_knn_options, build_dataset_fts_scanner, collect_dataset_scanner, collect_lsm_batches,
    compare_optional_metric, FtsSearchArgs, KnnSearchArgs,
};

pub(super) enum NoPkSource {
    Dataset {
        dataset: Arc<Dataset>,
    },
    Memory {
        shard_id: ShardId,
        memtable: InMemoryMemTableRef,
    },
}

pub(super) struct NoPkBatch {
    pub(super) source_idx: usize,
    pub(super) batch: RecordBatch,
}

pub(super) struct ArmHit {
    pub(super) batch_idx: usize,
    pub(super) row_idx: usize,
    pub(super) value: f32,
    order: usize,
}
pub(super) type MemoryRowAddresses = HashMap<Vec<u8>, Vec<u64>>;

fn available_projection(
    projection: &[String],
    metric: &str,
    source_schema: &LanceSchema,
) -> Arc<[String]> {
    projection
        .iter()
        .filter(|column| {
            let name = column.as_str();
            name == metric || name == "_rowaddr" || source_schema.field(name).is_some()
        })
        .cloned()
        .collect::<Vec<_>>()
        .into()
}

fn rewrite_filter_for_source(
    filter: Option<&Expr>,
    base_schema: &LanceSchema,
    source_schema: &LanceSchema,
    code: ErrorCode,
    label: &str,
) -> FfiResult<Option<Expr>> {
    let Some(filter) = filter else {
        return Ok(None);
    };
    let rewritten = filter
        .clone()
        .transform(|expr| match expr {
            Expr::Column(column) if source_schema.resolve(&column.name).is_none() => {
                if let Some(field) = base_schema
                    .resolve(&column.name)
                    .and_then(|fields| fields.last().copied())
                {
                    if let Ok(value) = ScalarValue::try_from(field.data_type()) {
                        return Ok(Transformed::yes(Expr::Literal(value, None)));
                    }
                }
                Ok(Transformed::no(Expr::Column(column)))
            }
            other => Ok(Transformed::no(other)),
        })
        .map_err(|err| FfiError::new(code, format!("{label}: filter rewrite: {err}")))?;
    Ok(Some(rewritten.data))
}

fn normalize_no_pk_batch(
    handle: &DatasetHandle,
    batch: &RecordBatch,
    metric: Option<&str>,
    include_row_addr: bool,
    code: ErrorCode,
    label: &str,
) -> FfiResult<RecordBatch> {
    let rows = batch.num_rows();
    let capacity = handle.base_projection.len() + 2;
    let mut fields: Vec<Arc<Field>> = Vec::with_capacity(capacity);
    let mut columns: Vec<ArrayRef> = Vec::with_capacity(capacity);
    for column in handle.base_projection.iter() {
        let field = handle.arrow_schema.field_with_name(column).map_err(|err| {
            FfiError::new(code, format!("{label}: projection column {column}: {err}"))
        })?;
        fields.push(Arc::new(field.clone()));
        let array = match batch.schema().index_of(column) {
            Ok(index) => {
                let source = batch.column(index);
                if source.data_type() == field.data_type() {
                    Arc::clone(source)
                } else {
                    arrow::compute::cast(source.as_ref(), field.data_type()).map_err(|err| {
                        FfiError::new(code, format!("{label}: cast {column}: {err}"))
                    })?
                }
            }
            Err(_) => new_null_array(field.data_type(), rows),
        };
        columns.push(array);
    }
    if let Some(metric) = metric {
        fields.push(Arc::new(Field::new(metric, DataType::Float32, true)));
        let array = batch.schema().index_of(metric).map_or_else(
            |_| new_null_array(&DataType::Float32, rows),
            |index| Arc::clone(batch.column(index)),
        );
        columns.push(array);
    }
    if include_row_addr {
        fields.push(Arc::new(Field::new("_rowaddr", DataType::UInt64, true)));
        let array = batch.schema().index_of("_rowaddr").map_or_else(
            |_| new_null_array(&DataType::UInt64, rows),
            |index| Arc::clone(batch.column(index)),
        );
        columns.push(array);
    }
    RecordBatch::try_new(Arc::new(ArrowSchema::new(fields)), columns)
        .map_err(|err| FfiError::new(code, format!("{label}: normalize batch: {err}")))
}

pub(super) fn convert_identity_keys(
    converter: &RowConverter,
    batch: &RecordBatch,
    columns: &[String],
    code: ErrorCode,
    label: &str,
) -> FfiResult<Vec<Vec<u8>>> {
    let mut arrays = Vec::with_capacity(columns.len());
    for column in columns {
        let index = batch.schema().index_of(column).map_err(|err| {
            FfiError::new(
                code,
                format!("{label}: missing identity column {column}: {err}"),
            )
        })?;
        arrays.push(Arc::clone(batch.column(index)));
    }
    let rows = converter
        .convert_columns(&arrays)
        .map_err(|err| FfiError::new(code, format!("{label}: identity rows: {err}")))?;
    Ok((0..batch.num_rows())
        .map(|row| rows.row(row).as_ref().to_vec())
        .collect())
}

fn build_no_pk_memory_scanner(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    shard_id: ShardId,
    memtable: &InMemoryMemTableRef,
) -> LsmScanner {
    let identity_schema = Arc::new(arrow_schema_with_field_ids(handle.dataset().schema()));
    LsmScanner::without_base_table(
        handle.arrow_schema.clone(),
        handle.dataset().uri(),
        Vec::new(),
        Vec::new(),
    )
    .with_identity_schema(identity_schema)
    .with_mem_wal_dir_id(&state.dir_id)
    .with_in_memory_memtables(
        shard_id,
        InMemoryMemTables {
            active: memtable.clone(),
            frozen: Vec::new(),
        },
    )
}

#[allow(clippy::too_many_arguments)]
fn build_in_memory_knn_scanner(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    shard_id: ShardId,
    memtable: &InMemoryMemTableRef,
    args: &KnnSearchArgs<'_>,
    vector_column: &str,
    code: ErrorCode,
    label: &str,
) -> FfiResult<LsmScanner> {
    let query = Float32Array::from_iter_values(args.query_values.iter().copied());
    let mut scanner = build_no_pk_memory_scanner(handle, state, shard_id, memtable)
        .nearest(vector_column, &query, args.k)
        .map_err(|err| FfiError::new(code, format!("{label} nearest: {err}")))?;
    scanner = apply_lsm_knn_options(scanner, args.nprobes, args.refine_factor, code, label)?;
    if let Some(filter) = args.filter.clone() {
        scanner = scanner.filter_expr(filter);
    }
    scanner
        .project(args.projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))
}

#[allow(clippy::too_many_arguments)]
fn build_in_memory_fts_scanner(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    shard_id: ShardId,
    memtable: &InMemoryMemTableRef,
    args: &FtsSearchArgs<'_>,
    text_column: &str,
    code: ErrorCode,
    label: &str,
) -> FfiResult<LsmScanner> {
    let query = FullTextSearchQuery::new(args.query.to_string())
        .with_column(text_column.to_string())
        .map_err(|err| FfiError::new(code, format!("{label} query: {err}")))?
        .limit(Some(args.k));
    let mut scanner = build_no_pk_memory_scanner(handle, state, shard_id, memtable);
    if let Some(filter) = args.filter.clone() {
        scanner = scanner.filter_expr(filter);
    }
    scanner = scanner
        .full_text_search(query)
        .map_err(|err| FfiError::new(code, format!("{label} search: {err}")))?;
    scanner
        .project(args.projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))
}

pub(super) fn no_pk_sources(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Vec<NoPkSource>> {
    let mut sources = vec![NoPkSource::Dataset {
        dataset: handle.dataset_arc(),
    }];
    let base_uri = handle.dataset().uri().to_string();
    for snapshot in &state.snapshots {
        for sstable in &snapshot.sstables {
            let uri = sstable_uri(&base_uri, &state.dir_id, &snapshot.shard_id, &sstable.path);
            let generation = block_on_result(open_generation(handle.dataset(), &uri), code, label)?;
            sources.push(NoPkSource::Dataset {
                dataset: Arc::new(generation),
            });
        }
    }
    let mut shards: Vec<_> = state.in_memory.iter().collect();
    shards.sort_by_key(|(shard_id, _)| **shard_id);
    for (shard_id, memtables) in shards {
        let mut refs: Vec<&InMemoryMemTableRef> = std::iter::once(&memtables.active)
            .chain(memtables.frozen.iter())
            .collect();
        refs.sort_by_key(|memtable| memtable.generation);
        for memtable in refs {
            sources.push(NoPkSource::Memory {
                shard_id: *shard_id,
                memtable: memtable.clone(),
            });
        }
    }
    Ok(sources)
}

pub(super) fn collect_no_pk_knn_batches(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    sources: &[NoPkSource],
    args: &KnnSearchArgs<'_>,
    vector_column: &str,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Vec<NoPkBatch>> {
    let base_schema = handle.dataset().schema();
    let mut batches = Vec::new();
    for (source_idx, source) in sources.iter().enumerate() {
        match source {
            NoPkSource::Dataset { dataset } => {
                let source_schema = dataset.schema();
                if source_schema.field(vector_column).is_none() {
                    continue;
                }
                let projection =
                    available_projection(&args.projection, DISTANCE_COLUMN, source_schema);
                let filter = if source_idx == 0 {
                    args.filter.clone()
                } else {
                    rewrite_filter_for_source(
                        args.filter.as_ref(),
                        base_schema,
                        source_schema,
                        code,
                        label,
                    )?
                };
                let mut scan = build_dataset_knn_scanner(
                    dataset,
                    KnnScanConfig {
                        query: KnnQuery {
                            vector_column,
                            query_values: args.query_values,
                        },
                        k: args.k,
                        nprobes: args.nprobes,
                        refine_factor: args.refine_factor,
                        prefilter: args.prefilter,
                        use_index: args.use_index,
                        filter,
                        projection,
                    },
                    code,
                    label,
                )?;
                scan.with_row_address();
                for batch in block_on_result(collect_dataset_scanner(scan), code, label)? {
                    let batch = normalize_no_pk_batch(
                        handle,
                        &batch,
                        Some(DISTANCE_COLUMN),
                        true,
                        code,
                        label,
                    )?;
                    batches.push(NoPkBatch { source_idx, batch });
                }
            }
            NoPkSource::Memory { shard_id, memtable } => {
                if memtable.schema.field_with_name(vector_column).is_err() {
                    continue;
                }
                let scanner = build_in_memory_knn_scanner(
                    handle,
                    state,
                    *shard_id,
                    memtable,
                    args,
                    vector_column,
                    code,
                    label,
                )?;
                for batch in block_on_result(collect_lsm_batches(&scanner), code, label)? {
                    let batch = normalize_no_pk_batch(
                        handle,
                        &batch,
                        Some(DISTANCE_COLUMN),
                        false,
                        code,
                        label,
                    )?;
                    batches.push(NoPkBatch { source_idx, batch });
                }
            }
        }
    }
    Ok(batches)
}

pub(super) fn collect_no_pk_fts_batches(
    handle: &DatasetHandle,
    state: &MemWalReadSnapshot,
    sources: &[NoPkSource],
    args: &FtsSearchArgs<'_>,
    text_column: &str,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Vec<NoPkBatch>> {
    let base_schema = handle.dataset().schema();
    let mut batches = Vec::new();
    for (source_idx, source) in sources.iter().enumerate() {
        match source {
            NoPkSource::Dataset { dataset } => {
                let source_schema = dataset.schema();
                if source_schema.field(text_column).is_none() {
                    continue;
                }
                let projection =
                    available_projection(&args.projection, SCORE_COLUMN, source_schema);
                let filter = if source_idx == 0 {
                    args.filter.clone()
                } else {
                    rewrite_filter_for_source(
                        args.filter.as_ref(),
                        base_schema,
                        source_schema,
                        code,
                        label,
                    )?
                };
                let scan_args = FtsSearchArgs {
                    text_column,
                    query: args.query,
                    k: args.k,
                    prefilter: args.prefilter,
                    filter,
                    projection,
                };
                let mut scan =
                    build_dataset_fts_scanner(dataset, &scan_args, text_column, code, label)?;
                scan.with_row_address();
                for batch in block_on_result(collect_dataset_scanner(scan), code, label)? {
                    let batch = normalize_no_pk_batch(
                        handle,
                        &batch,
                        Some(SCORE_COLUMN),
                        true,
                        code,
                        label,
                    )?;
                    batches.push(NoPkBatch { source_idx, batch });
                }
            }
            NoPkSource::Memory { shard_id, memtable } => {
                if memtable.schema.field_with_name(text_column).is_err() {
                    continue;
                }
                let scanner = build_in_memory_fts_scanner(
                    handle,
                    state,
                    *shard_id,
                    memtable,
                    args,
                    text_column,
                    code,
                    label,
                )?;
                for batch in block_on_result(collect_lsm_batches(&scanner), code, label)? {
                    let batch = normalize_no_pk_batch(
                        handle,
                        &batch,
                        Some(SCORE_COLUMN),
                        false,
                        code,
                        label,
                    )?;
                    batches.push(NoPkBatch { source_idx, batch });
                }
            }
        }
    }
    Ok(batches)
}

fn build_memory_row_addresses(
    handle: &DatasetHandle,
    memtable: &InMemoryMemTableRef,
    converter: &RowConverter,
    code: ErrorCode,
    label: &str,
) -> FfiResult<MemoryRowAddresses> {
    let mut addresses: MemoryRowAddresses = HashMap::new();
    let visible = memtable.index_store.visible_count();
    for position in 0..visible {
        let Some(stored) = memtable.batch_store.get(position) else {
            break;
        };
        let batch = normalize_no_pk_batch(handle, &stored.data, None, false, code, label)?;
        if batch.num_rows() == 0 {
            continue;
        }
        let keys = convert_identity_keys(
            converter,
            &batch,
            handle.base_projection.as_ref(),
            code,
            label,
        )?;
        for (row, key) in keys.into_iter().enumerate() {
            addresses
                .entry(key)
                .or_default()
                .push(stored.row_offset + row as u64);
        }
    }
    for values in addresses.values_mut() {
        values.sort_unstable();
    }
    Ok(addresses)
}

pub(super) fn build_memory_rows(
    handle: &DatasetHandle,
    sources: &[NoPkSource],
    converter: &RowConverter,
    code: ErrorCode,
    label: &str,
) -> FfiResult<Vec<Option<MemoryRowAddresses>>> {
    let mut rows = Vec::with_capacity(sources.len());
    for source in sources {
        match source {
            NoPkSource::Dataset { .. } => rows.push(None),
            NoPkSource::Memory { memtable, .. } => rows.push(Some(build_memory_row_addresses(
                handle, memtable, converter, code, label,
            )?)),
        }
    }
    Ok(rows)
}

fn encode_address_key(source_idx: usize, address: u64) -> Vec<u8> {
    let mut key = Vec::with_capacity(1 + std::mem::size_of::<usize>() + 8);
    key.push(0);
    key.extend_from_slice(&source_idx.to_le_bytes());
    key.extend_from_slice(&address.to_le_bytes());
    key
}

fn encode_fallback_key(source_idx: usize, occurrence: u64, content: &[u8]) -> Vec<u8> {
    let mut key = Vec::with_capacity(1 + std::mem::size_of::<usize>() + 8 + content.len());
    key.push(1);
    key.extend_from_slice(&source_idx.to_le_bytes());
    key.extend_from_slice(&occurrence.to_le_bytes());
    key.extend_from_slice(content);
    key
}

fn next_occurrence(
    occurrences: &mut HashMap<usize, HashMap<Vec<u8>, u64>>,
    source_idx: usize,
    content: &[u8],
) -> u64 {
    let next = occurrences
        .entry(source_idx)
        .or_default()
        .entry(content.to_vec())
        .or_insert(0);
    let current = *next;
    *next = next.saturating_add(1);
    current
}

struct NoPkKeyState<'a> {
    handle: &'a DatasetHandle,
    sources: &'a [NoPkSource],
    memory_rows: &'a [Option<MemoryRowAddresses>],
    converter: &'a RowConverter,
    occurrences: HashMap<usize, HashMap<Vec<u8>, u64>>,
    code: ErrorCode,
    label: &'static str,
}

impl NoPkKeyState<'_> {
    fn keys(&mut self, entry: &NoPkBatch) -> FfiResult<Vec<Option<Vec<u8>>>> {
        let source_idx = entry.source_idx;
        let rows = entry.batch.num_rows();
        match &self.sources[source_idx] {
            NoPkSource::Dataset { .. } => {
                let rowaddr = entry
                    .batch
                    .column_by_name("_rowaddr")
                    .and_then(|column| column.as_any().downcast_ref::<UInt64Array>());
                let need_fallback =
                    (0..rows).any(|row| rowaddr.is_none_or(|values| values.is_null(row)));
                let contents = need_fallback
                    .then(|| {
                        convert_identity_keys(
                            self.converter,
                            &entry.batch,
                            self.handle.base_projection.as_ref(),
                            self.code,
                            self.label,
                        )
                    })
                    .transpose()?;
                let mut keys = Vec::with_capacity(rows);
                for row in 0..rows {
                    if let Some(address) =
                        rowaddr.and_then(|values| (!values.is_null(row)).then(|| values.value(row)))
                    {
                        keys.push(Some(encode_address_key(source_idx, address)));
                    } else {
                        let content: &[u8] = contents
                            .as_ref()
                            .map_or(&[], |values| values[row].as_slice());
                        let occurrence =
                            next_occurrence(&mut self.occurrences, source_idx, content);
                        keys.push(Some(encode_fallback_key(source_idx, occurrence, content)));
                    }
                }
                Ok(keys)
            }
            NoPkSource::Memory { .. } => {
                let contents = convert_identity_keys(
                    self.converter,
                    &entry.batch,
                    self.handle.base_projection.as_ref(),
                    self.code,
                    self.label,
                )?;
                let addresses = self.memory_rows[source_idx].as_ref();
                let mut keys = Vec::with_capacity(rows);
                for content in contents {
                    let occurrence = next_occurrence(&mut self.occurrences, source_idx, &content);
                    let address = addresses
                        .and_then(|rows| rows.get(&content))
                        .and_then(|list| {
                            usize::try_from(occurrence)
                                .ok()
                                .and_then(|index| list.get(index))
                        })
                        .copied();
                    keys.push(Some(address.map_or_else(
                        || encode_fallback_key(source_idx, occurrence, &content),
                        |address| encode_address_key(source_idx, address),
                    )));
                }
                Ok(keys)
            }
        }
    }
}

pub(super) fn collect_arm_hits(
    batches: &[NoPkBatch],
    metric_column: &str,
    keep_min: bool,
    mut keys_for_batch: impl FnMut(&NoPkBatch) -> FfiResult<Vec<Option<Vec<u8>>>>,
    code: ErrorCode,
    label: &str,
) -> FfiResult<HashMap<Vec<u8>, ArmHit>> {
    let mut hits: HashMap<Vec<u8>, ArmHit> = HashMap::new();
    let mut order = 0usize;
    for (batch_idx, entry) in batches.iter().enumerate() {
        let batch = &entry.batch;
        let metric_idx = batch.schema().index_of(metric_column).map_err(|err| {
            FfiError::new(code, format!("{label}: missing {metric_column}: {err}"))
        })?;
        let values = batch
            .column(metric_idx)
            .as_any()
            .downcast_ref::<Float32Array>()
            .ok_or_else(|| {
                FfiError::new(code, format!("{label}: {metric_column} is not Float32"))
            })?;
        let keys = keys_for_batch(entry)?;
        for (row_idx, key) in keys.into_iter().enumerate() {
            let current_order = order;
            order = order.saturating_add(1);
            if values.is_null(row_idx) {
                continue;
            }
            let Some(key) = key else {
                continue;
            };
            let value = values.value(row_idx);
            match hits.entry(key) {
                Entry::Vacant(entry) => {
                    entry.insert(ArmHit {
                        batch_idx,
                        row_idx,
                        value,
                        order: current_order,
                    });
                }
                Entry::Occupied(mut entry) => {
                    let old = entry.get().value;
                    let replace = if keep_min { value < old } else { value > old };
                    if replace {
                        entry.insert(ArmHit {
                            batch_idx,
                            row_idx,
                            value,
                            order: current_order,
                        });
                    }
                }
            }
        }
    }
    Ok(hits)
}

#[allow(clippy::too_many_arguments)]
pub(super) fn collect_no_pk_arm_hits(
    handle: &DatasetHandle,
    sources: &[NoPkSource],
    memory_rows: &[Option<MemoryRowAddresses>],
    converter: &RowConverter,
    batches: &[NoPkBatch],
    metric_column: &str,
    keep_min: bool,
    limit: usize,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<HashMap<Vec<u8>, ArmHit>> {
    let mut state = NoPkKeyState {
        handle,
        sources,
        memory_rows,
        converter,
        occurrences: HashMap::new(),
        code,
        label,
    };
    let hits = collect_arm_hits(
        batches,
        metric_column,
        keep_min,
        |entry| state.keys(entry),
        code,
        label,
    )?;
    if hits.len() <= limit {
        return Ok(hits);
    }
    let mut kept: Vec<(Vec<u8>, ArmHit)> = hits.into_iter().collect();
    kept.sort_by(|(_, a), (_, b)| {
        compare_optional_metric(Some(a.value), Some(b.value), !keep_min)
            .then_with(|| a.order.cmp(&b.order))
    });
    kept.truncate(limit);
    Ok(kept.into_iter().collect())
}

pub(super) struct RankedRow<'a> {
    pub(super) batch: &'a RecordBatch,
    pub(super) row_idx: usize,
}

pub(super) fn assemble_ranked_columns(
    handle: &DatasetHandle,
    rows: &[RankedRow<'_>],
    code: ErrorCode,
    label: &str,
) -> FfiResult<Vec<ArrayRef>> {
    let mut column_parts: Vec<Vec<ArrayRef>> = (0..handle.base_projection.len())
        .map(|_| Vec::with_capacity(rows.len()))
        .collect();
    for row in rows {
        for (column_idx, column) in handle.base_projection.iter().enumerate() {
            let index = row.batch.schema().index_of(column).map_err(|err| {
                FfiError::new(
                    code,
                    format!("{label}: missing projection column {column}: {err}"),
                )
            })?;
            column_parts[column_idx].push(row.batch.column(index).slice(row.row_idx, 1));
        }
    }
    let mut columns = Vec::with_capacity(column_parts.len());
    for parts in column_parts {
        if parts.len() == 1 {
            columns.push(Arc::clone(&parts[0]));
        } else {
            let refs: Vec<&dyn Array> = parts.iter().map(std::convert::AsRef::as_ref).collect();
            let concatenated = arrow_select::concat::concat(&refs)
                .map_err(|err| FfiError::new(code, format!("{label}: concat: {err}")))?;
            columns.push(concatenated);
        }
    }
    Ok(columns)
}
