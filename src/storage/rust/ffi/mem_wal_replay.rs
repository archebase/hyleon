use std::collections::{HashMap, VecDeque};
use std::ffi::c_void;
use std::sync::{Arc, Mutex, OnceLock, PoisonError};

use arrow::array::{make_array, ArrayData};
use arrow_array::{Array, ArrayRef, RecordBatch};
use arrow_schema::{DataType, Schema as ArrowSchema};
use lance::dataset::builder::DatasetBuilder;
use lance::dataset::mem_wal::index::IndexStore;
use lance::dataset::mem_wal::memtable::batch_store::StoredBatch;
use lance::dataset::mem_wal::memtable::{CacheConfig, MemTable};
use lance::dataset::mem_wal::scanner::{InMemoryMemTableRef, InMemoryMemTables, ShardSnapshot};
use lance::dataset::mem_wal::util::{
    shard_base_path, shard_wal_path, sstable_uri, wal_entry_filename,
};
use lance::dataset::mem_wal::{
    arrow_schema_with_field_ids, reconcile_batches, relax_non_pk_nullability,
    schema_with_tombstone, DatasetMemWalExt, LsmScanner, ShardManifestStore, WalTailer,
};
use lance::Dataset;
use lance_core::datatypes::Schema as LanceSchema;
use lance_index::mem_wal::MemWalIndexDetails;
use lance_index::mem_wal::ShardId;

use crate::error::ErrorCode;

use super::mem_wal::parse_wal_entry_position;
use super::mem_wal_registry;
use super::mem_wal_replay_cache::{
    memtables_resident_bytes, ReplayCache, ReplayCacheKey, ReplayFingerprint, ReplayInput,
    ReplayOutput,
};
use super::mem_wal_txn::HYLEON_MEMWAL_TXID_KEY;
use super::output::to_c_i64;
use super::types::MemWalVisibility;
use super::util::{block_on_result, dataset_handle, FfiError, FfiResult};

const MAX_REPLAY_SEGMENTS: usize = 8;

#[derive(Clone)]
pub struct MemWalReadSnapshot {
    pub dir_id: String,
    pub snapshots: Vec<ShardSnapshot>,
    pub in_memory: HashMap<ShardId, InMemoryMemTables>,
}

fn read_snapshot_resident_bytes(state: &MemWalReadSnapshot) -> usize {
    state.in_memory.values().fold(0_usize, |total, memtables| {
        total.saturating_add(memtables_resident_bytes(memtables))
    })
}

struct ReadSnapshotCacheEntry {
    uri: String,
    signature: String,
    visibility: Arc<MemWalVisibility>,
    state: MemWalReadSnapshot,
    resident_bytes: usize,
}

struct ReadSnapshotCache {
    entries: HashMap<String, ReadSnapshotCacheEntry>,
    order: VecDeque<String>,
    resident_bytes: usize,
}

static READ_SNAPSHOT_CACHE: OnceLock<Mutex<ReadSnapshotCache>> = OnceLock::new();

fn read_snapshot_cache() -> &'static Mutex<ReadSnapshotCache> {
    READ_SNAPSHOT_CACHE.get_or_init(|| {
        Mutex::new(ReadSnapshotCache {
            entries: HashMap::new(),
            order: VecDeque::new(),
            resident_bytes: 0,
        })
    })
}

fn read_snapshot_cache_get(key: &str, signature: &str) -> Option<MemWalReadSnapshot> {
    let mut cache = read_snapshot_cache()
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    let state = cache
        .entries
        .get(key)
        .filter(|entry| entry.signature == signature)
        .map(|entry| entry.state.clone())?;
    if let Some(index) = cache.order.iter().position(|item| item == key) {
        cache.order.remove(index);
    }
    cache.order.push_back(key.to_string());
    drop(cache);
    Some(state)
}

fn read_snapshot_cache_peek_latest(
    key: &str,
) -> Option<(MemWalReadSnapshot, Arc<MemWalVisibility>)> {
    let mut cache = read_snapshot_cache()
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    let entry = cache.entries.get(key)?;
    let result = (entry.state.clone(), Arc::clone(&entry.visibility));
    if let Some(index) = cache.order.iter().position(|item| item == key) {
        cache.order.remove(index);
    }
    cache.order.push_back(key.to_string());
    drop(cache);
    Some(result)
}

fn read_snapshot_cache_insert(
    key: String,
    uri: String,
    signature: String,
    visibility: Arc<MemWalVisibility>,
    state: MemWalReadSnapshot,
) {
    let resident_bytes = read_snapshot_resident_bytes(&state);
    let mut cache = read_snapshot_cache()
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    if let Some(index) = cache.order.iter().position(|item| item == &key) {
        cache.order.remove(index);
    }
    if let Some(previous) = cache.entries.remove(&key) {
        cache.resident_bytes = cache.resident_bytes.saturating_sub(previous.resident_bytes);
    }
    let max_entries = super::cache_config::read_snapshot_cache_max_entries();
    let max_bytes = super::cache_config::read_snapshot_cache_max_bytes();
    if resident_bytes > max_bytes {
        return;
    }
    while cache.entries.len() >= max_entries
        || cache.resident_bytes.saturating_add(resident_bytes) > max_bytes
    {
        let Some(victim) = cache.order.pop_front() else {
            break;
        };
        if let Some(previous) = cache.entries.remove(&victim) {
            cache.resident_bytes = cache.resident_bytes.saturating_sub(previous.resident_bytes);
        }
    }
    cache.order.push_back(key.clone());
    cache.resident_bytes = cache.resident_bytes.saturating_add(resident_bytes);
    cache.entries.insert(
        key,
        ReadSnapshotCacheEntry {
            uri,
            signature,
            visibility,
            state,
            resident_bytes,
        },
    );
}

pub fn invalidate_read_snapshot_cache(path: &str) {
    let canonical = mem_wal_registry::canonical_dataset_uri(path);
    let mut cache = read_snapshot_cache()
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    let victims: Vec<String> = cache
        .entries
        .iter()
        .filter(|(_, entry)| mem_wal_registry::canonical_dataset_uri(&entry.uri) == canonical)
        .map(|(key, _)| key.clone())
        .collect();
    for key in victims {
        if let Some(removed) = cache.entries.remove(&key) {
            cache.resident_bytes = cache.resident_bytes.saturating_sub(removed.resident_bytes);
        }
        if let Some(index) = cache.order.iter().position(|item| item == &key) {
            cache.order.remove(index);
        }
    }
}

impl MemWalReadSnapshot {
    pub fn scanner(&self, dataset: Arc<Dataset>, pk_columns: Vec<String>) -> LsmScanner {
        self.scanner_for_shard(dataset, pk_columns, None)
    }

    pub fn scanner_for_shard(
        &self,
        dataset: Arc<Dataset>,
        pk_columns: Vec<String>,
        shard_filter: Option<&str>,
    ) -> LsmScanner {
        let snapshots: Vec<_> = shard_filter.map_or_else(
            || self.snapshots.clone(),
            |target| {
                self.snapshots
                    .iter()
                    .filter(|snapshot| snapshot.shard_id.to_string() == target)
                    .cloned()
                    .collect()
            },
        );
        let mut scanner = LsmScanner::new(dataset, snapshots, pk_columns)
            .with_mem_wal_dir_id(&self.dir_id)
            .with_memtable_filter_indexes(true);
        for (shard_id, memtables) in &self.in_memory {
            if let Some(target) = shard_filter {
                if shard_id.to_string() != target {
                    continue;
                }
            }
            scanner = scanner.with_in_memory_memtables(*shard_id, memtables.clone());
        }
        scanner
    }

    pub fn has_fresh_sources(&self) -> bool {
        self.snapshots
            .iter()
            .any(|snapshot| !snapshot.sstables.is_empty())
            || self.in_memory.values().any(memtable_group_has_rows)
    }
}

pub fn memtable_has_visible_rows(memtable: &InMemoryMemTableRef) -> bool {
    memtable.index_store.visible_count() > 0 && memtable.batch_store.total_rows() > 0
}

fn memtable_group_has_rows(memtables: &InMemoryMemTables) -> bool {
    memtable_has_visible_rows(&memtables.active)
        || memtables.frozen.iter().any(memtable_has_visible_rows)
}

pub fn primary_key_columns(dataset: &Dataset) -> Vec<String> {
    dataset
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect()
}

struct ReplaySchema {
    schema: Arc<ArrowSchema>,
    pk_columns: Vec<String>,
    pk_field_ids: Vec<i32>,
}

impl ReplaySchema {
    fn new(dataset: &Dataset, pk_columns: &[String]) -> lance::Result<Self> {
        let base = arrow_schema_with_field_ids(dataset.schema());
        let tombstoned = schema_with_tombstone(&base);
        let relaxed = relax_non_pk_nullability(&tombstoned, pk_columns);
        let lance_schema = LanceSchema::try_from(relaxed.as_ref())?;
        let pk_field_ids = lance_schema
            .unenforced_primary_key()
            .iter()
            .map(|field| field.id)
            .collect();
        Ok(Self {
            schema: relaxed,
            pk_columns: pk_columns.to_vec(),
            pk_field_ids,
        })
    }
}

pub async fn load_state(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
) -> lance::Result<MemWalReadSnapshot> {
    load_state_with_cache(dataset, details, ReplayCache::global(), None).await
}

pub async fn load_state_with_visibility(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
    visibility: Option<Arc<MemWalVisibility>>,
) -> lance::Result<MemWalReadSnapshot> {
    load_state_with_cache(dataset, details, ReplayCache::global(), visibility).await
}

fn merged_intervals(mut intervals: Vec<(u64, u64)>) -> Vec<(u64, u64)> {
    intervals.sort_unstable();
    let mut merged: Vec<(u64, u64)> = Vec::new();
    for (start, end) in intervals {
        if end < start {
            continue;
        }
        if let Some(last) = merged.last_mut() {
            if start <= last.1.saturating_add(1) {
                last.1 = last.1.max(end);
                continue;
            }
        }
        merged.push((start, end));
    }
    merged
}

fn subtract_intervals(old: &[(u64, u64)], new: &[(u64, u64)]) -> (bool, Vec<(u64, u64)>) {
    let old = merged_intervals(old.to_vec());
    let new = merged_intervals(new.to_vec());
    let mut additions = Vec::new();
    let mut old_index = 0usize;
    for (new_start, new_end) in &new {
        let mut cursor = *new_start;
        while old_index < old.len() && old[old_index].1 < *new_start {
            old_index += 1;
        }
        let mut index = old_index;
        while index < old.len() && old[index].0 <= *new_end {
            let (old_start, old_end) = old[index];
            if old_start > cursor {
                additions.push((cursor, (old_start - 1).min(*new_end)));
            }
            if old_end >= cursor {
                cursor = old_end.saturating_add(1);
            }
            if cursor > *new_end {
                break;
            }
            index += 1;
        }
        if cursor <= *new_end {
            additions.push((cursor, *new_end));
        }
    }
    let mut subset = true;
    let mut new_index = 0usize;
    for (old_start, old_end) in &old {
        while new_index < new.len() && new[new_index].1 < *old_start {
            new_index += 1;
        }
        if new_index >= new.len() || new[new_index].0 > *old_start || new[new_index].1 < *old_end {
            subset = false;
            break;
        }
    }
    (subset, additions)
}

#[allow(clippy::too_many_arguments)]
#[allow(clippy::too_many_lines)]
async fn try_incremental_replay(
    details: &MemWalIndexDetails,
    visibility: &MemWalVisibility,
    base_state: &MemWalReadSnapshot,
    base_visibility: &MemWalVisibility,
    store: &Arc<lance_io::object_store::ObjectStore>,
    base_path: &object_store::path::Path,
    replay_schema: &ReplaySchema,
) -> lance::Result<Option<MemWalReadSnapshot>> {
    if !visibility.ranges_active || !base_visibility.ranges_active {
        return Ok(None);
    }
    if !visibility
        .visible_txids
        .is_superset(&base_visibility.visible_txids)
    {
        return Ok(None);
    }
    if visibility.visible_sstables != base_visibility.visible_sstables {
        return Ok(None);
    }
    let mut old_ranges: HashMap<String, Vec<(u64, u64)>> = HashMap::new();
    for (shard, start, end) in &base_visibility.visible_ranges {
        old_ranges
            .entry(shard.clone())
            .or_default()
            .push((*start, *end));
    }
    let mut new_ranges: HashMap<String, Vec<(u64, u64)>> = HashMap::new();
    for (shard, start, end) in &visibility.visible_ranges {
        new_ranges
            .entry(shard.clone())
            .or_default()
            .push((*start, *end));
    }
    let mut additions: HashMap<String, Vec<(u64, u64)>> = HashMap::new();
    for (shard, ranges) in &new_ranges {
        let old = old_ranges.remove(shard).unwrap_or_default();
        let (subset, added) = subtract_intervals(&old, ranges);
        if !subset {
            return Ok(None);
        }
        if !added.is_empty() {
            additions.insert(shard.clone(), added);
        }
    }
    if !old_ranges.is_empty() {
        return Ok(None);
    }
    if additions.is_empty() {
        if visibility.visible_txids.len() != base_visibility.visible_txids.len() {
            return Ok(None);
        }
        return Ok(Some(base_state.clone()));
    }
    let mut state = base_state.clone();
    for (shard_text, intervals) in additions {
        let Ok(shard_id) = shard_text.parse::<ShardId>() else {
            return Ok(None);
        };
        if !state
            .snapshots
            .iter()
            .any(|snapshot| snapshot.shard_id == shard_id)
        {
            return Ok(None);
        }
        let Some(existing) = state.in_memory.get(&shard_id).cloned() else {
            return Ok(None);
        };
        let tailer = WalTailer::new(
            Arc::clone(store),
            base_path.clone(),
            &details.dir_id,
            shard_id,
        );
        let mut batches = Vec::new();
        for (start, end) in intervals {
            if end.saturating_sub(start) > 100_000 {
                return Ok(None);
            }
            for position in start..=end {
                let Some(entry) = tailer.read_entry(position).await? else {
                    return Ok(None);
                };
                if !wal_entry_visible(&entry, visibility, &shard_text, position) {
                    continue;
                }
                if entry.batches.is_empty() {
                    continue;
                }
                let source_schema = entry.batches[0].schema();
                let reconciled = reconcile_batches(
                    source_schema.as_ref(),
                    &replay_schema.schema,
                    &replay_schema.pk_columns,
                    entry.batches,
                )?;
                for batch in reconciled {
                    let batch = bind_batch_to_schema(batch, &replay_schema.schema)?;
                    if batch.num_rows() > 0 {
                        batches.push(batch);
                    }
                }
            }
        }
        if batches.is_empty() {
            continue;
        }
        let mut max_generation = existing.active.generation;
        for frozen in &existing.frozen {
            max_generation = max_generation.max(frozen.generation);
        }
        let input = ReplayInput {
            start_position: 0,
            snapshot: Some(existing),
            next_generation: max_generation.saturating_add(1),
        };
        let (memtables, _) = apply_replay_batches(input, batches, replay_schema).await?;
        if let Some(memtables) = memtables {
            state.in_memory.insert(shard_id, memtables);
        }
    }
    Ok(Some(state))
}

#[allow(clippy::too_many_lines)]
#[allow(clippy::cognitive_complexity)]
pub async fn load_state_with_cache(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
    cache: &ReplayCache,
    visibility: Option<Arc<MemWalVisibility>>,
) -> lance::Result<MemWalReadSnapshot> {
    let dir_id = details.dir_id.clone();
    let canonical_uri = mem_wal_registry::canonical_dataset_uri(dataset.uri());
    let cache_enabled = visibility.is_some() && super::cache_config::read_snapshot_cache_enabled();
    let dataset_key = format!(
        "{}\0{}\0{}",
        canonical_uri,
        dataset.version().version,
        dir_id
    );
    let visibility_signature = visibility.as_deref().map(MemWalVisibility::signature);
    if cache_enabled {
        if let Some(signature) = visibility_signature.as_deref() {
            if let Some(state) = read_snapshot_cache_get(&dataset_key, signature) {
                return Ok(state);
            }
        }
    }
    let store = dataset.object_store(None).await?;
    let location = dataset.branch_location();
    let pk_columns = primary_key_columns(dataset);
    let replay_schema = Arc::new(ReplaySchema::new(dataset, &pk_columns)?);
    if cache_enabled {
        if let (Some(signature), Some(current_visibility)) =
            (visibility_signature.as_deref(), visibility.clone())
        {
            if let Some((base_state, base_visibility)) =
                read_snapshot_cache_peek_latest(&dataset_key)
            {
                if let Some(state) = try_incremental_replay(
                    details,
                    &current_visibility,
                    &base_state,
                    &base_visibility,
                    &store,
                    &location.path,
                    &replay_schema,
                )
                .await?
                {
                    read_snapshot_cache_insert(
                        dataset_key.clone(),
                        canonical_uri.clone(),
                        signature.to_string(),
                        current_visibility,
                        state.clone(),
                    );
                    return Ok(state);
                }
            }
        }
    }
    let shard_ids = dataset.list_mem_wal_latest_shard_ids().await?;
    let mut live = if visibility.is_some() {
        HashMap::new()
    } else {
        mem_wal_registry::live_in_memory_memtables(dataset, &details.dir_id).await?
    };
    for shard_id in live.keys() {
        cache.invalidate(&ReplayCacheKey::new(
            canonical_uri.clone(),
            &details.dir_id,
            *shard_id,
        ));
    }
    let mut snapshots = Vec::with_capacity(shard_ids.len());
    let mut in_memory = HashMap::new();
    for shard_id in shard_ids {
        let manifest_store = ShardManifestStore::new(
            Arc::clone(&store),
            &location.path,
            &details.dir_id,
            shard_id,
            2,
        );
        let Some(manifest) = manifest_store.latest().await? else {
            continue;
        };
        let compacted: Option<u64> = details
            .compacted_sstables
            .iter()
            .filter(|compacted| compacted.shard_id == manifest.shard_id)
            .map(|compacted| compacted.generation)
            .max();
        let mut snapshot = ShardSnapshot::new(manifest.shard_id)
            .with_spec_id(manifest.shard_spec_id)
            .with_current_generation(manifest.current_generation);
        let shard_text = manifest.shard_id.to_string();
        for sstable in &manifest.sstables {
            if compacted.is_some_and(|generation| sstable.generation <= generation) {
                continue;
            }
            if let Some(visibility) = visibility.as_deref() {
                if visibility.ranges_active
                    && !visibility
                        .visible_sstables
                        .contains(&(shard_text.clone(), sstable.generation))
                {
                    continue;
                }
            }
            snapshot = snapshot.with_sstable(sstable.generation, sstable.path.clone());
        }
        snapshots.push(snapshot);
        if let Some(memtables) = live.remove(&shard_id) {
            in_memory.insert(shard_id, memtables);
            continue;
        }
        let key = ReplayCacheKey::new(canonical_uri.clone(), &details.dir_id, shard_id);
        let fingerprint = ReplayFingerprint::new(
            &manifest,
            &location.path,
            &replay_schema.schema,
            &pk_columns,
        );
        let start_position = manifest.replay_after_wal_entry_position.saturating_add(1);
        let base_generation = replay_generation(&manifest);
        let flushed_before_generation = manifest.current_generation;
        let memtables = if let Some(visibility) = visibility.as_deref() {
            let input = ReplayInput {
                start_position,
                snapshot: None,
                next_generation: base_generation,
            };
            replay_entries(
                Arc::clone(&store),
                location.path.clone(),
                &dir_id,
                shard_id,
                &replay_schema,
                input,
                flushed_before_generation,
                Some(visibility),
            )
            .await?
            .snapshot
        } else {
            cache
                .resolve(
                    key,
                    fingerprint,
                    manifest.version,
                    start_position,
                    base_generation,
                    |input| {
                        let store = Arc::clone(&store);
                        let base_path = location.path.clone();
                        let dir_id = dir_id.clone();
                        let schema = Arc::clone(&replay_schema);
                        async move {
                            replay_entries(
                                store,
                                base_path,
                                &dir_id,
                                shard_id,
                                &schema,
                                input,
                                flushed_before_generation,
                                None,
                            )
                            .await
                        }
                    },
                )
                .await?
        };
        if let Some(memtables) = memtables {
            in_memory.insert(shard_id, memtables);
        }
    }
    for (shard_id, memtables) in live {
        in_memory.insert(shard_id, memtables);
    }
    let result = MemWalReadSnapshot {
        dir_id,
        snapshots,
        in_memory,
    };
    if cache_enabled {
        if let (Some(signature), Some(current_visibility)) = (visibility_signature, visibility) {
            read_snapshot_cache_insert(
                dataset_key,
                canonical_uri,
                signature,
                current_visibility,
                result.clone(),
            );
        }
    }
    Ok(result)
}

fn replay_generation(manifest: &lance_index::mem_wal::ShardManifest) -> u64 {
    let max_sstable_generation = manifest
        .sstables
        .iter()
        .map(|sstable| sstable.generation)
        .max()
        .unwrap_or(0);
    manifest
        .current_generation
        .max(max_sstable_generation.saturating_add(1))
        .max(1)
}

const WAL_ENTRY_GENERATION_KEY: &str = "generation";

async fn wal_entry_generation(
    store: &lance_io::object_store::ObjectStore,
    wal_dir: &object_store::path::Path,
    position: u64,
) -> lance::Result<Option<u64>> {
    let path = wal_dir.clone().join(wal_entry_filename(position));
    let data = match store.read_object(&path).await {
        Ok(data) => data,
        Err(object_store::Error::NotFound { .. }) => return Ok(None),
        Err(error) => {
            return Err(lance_core::Error::io(format!(
                "failed to read WAL entry {position} at {path}: {error}"
            )));
        }
    };
    let bytes = data.bytes().await.map_err(|error| {
        lance_core::Error::io(format!("failed to read WAL entry bytes at {path}: {error}"))
    })?;
    let reader = arrow_ipc::reader::StreamReader::try_new(std::io::Cursor::new(bytes), None)
        .map_err(|error| {
            lance_core::Error::io(format!(
                "failed to open WAL entry {position} IPC stream at {path}: {error}"
            ))
        })?;
    reader
        .schema()
        .metadata()
        .get(WAL_ENTRY_GENERATION_KEY)
        .map_or(Ok(None), |value| {
            value.parse::<u64>().map(Some).map_err(|error| {
                lance_core::Error::io(format!(
                    "WAL entry {position} at {path} has malformed {WAL_ENTRY_GENERATION_KEY} metadata: {error}"
                ))
            })
        })
}

#[allow(clippy::too_many_arguments)]
async fn replay_entries(
    store: Arc<lance_io::object_store::ObjectStore>,
    base_path: object_store::path::Path,
    dir_id: &str,
    shard_id: ShardId,
    schema: &ReplaySchema,
    input: ReplayInput,
    flushed_before_generation: u64,
    visibility: Option<&MemWalVisibility>,
) -> lance::Result<ReplayOutput> {
    let wal_dir = shard_wal_path(&base_path, dir_id, &shard_id);
    let tailer = WalTailer::new(Arc::clone(&store), base_path, dir_id, shard_id);
    let shard_text = shard_id.to_string();
    let mut position = input.start_position;
    let mut batches = Vec::new();
    let mut decoded_entries = 0_usize;
    loop {
        let Some(entry) = tailer.read_entry(position).await? else {
            break;
        };
        decoded_entries = decoded_entries.saturating_add(1);
        if visibility
            .is_some_and(|visibility| !wal_entry_visible(&entry, visibility, &shard_text, position))
        {
            position = position.checked_add(1).ok_or_else(|| {
                lance_core::Error::io(format!(
                    "WAL position overflow during replay for shard {shard_id}"
                ))
            })?;
            continue;
        }
        let already_flushed = wal_entry_generation(&store, &wal_dir, position)
            .await?
            .is_some_and(|generation| generation < flushed_before_generation);
        if !entry.batches.is_empty() && !already_flushed {
            let source_schema = entry.batches[0].schema();
            let reconciled = reconcile_batches(
                source_schema.as_ref(),
                &schema.schema,
                &schema.pk_columns,
                entry.batches,
            )?;
            for batch in reconciled {
                let batch = bind_batch_to_schema(batch, &schema.schema)?;
                if batch.num_rows() > 0 {
                    batches.push(batch);
                }
            }
        }
        position = position.checked_add(1).ok_or_else(|| {
            lance_core::Error::io(format!(
                "WAL position overflow during replay for shard {shard_id}"
            ))
        })?;
    }
    let (snapshot, next_generation) = apply_replay_batches(input, batches, schema).await?;
    Ok(ReplayOutput {
        snapshot,
        next_position: position,
        next_generation,
        decoded_entries,
    })
}

fn wal_entry_visible(
    entry: &lance::dataset::mem_wal::WalReadEntry,
    visibility: &MemWalVisibility,
    shard: &str,
    position: u64,
) -> bool {
    if visibility.ranges_active && visibility.position_allowed(shard, position) {
        return true;
    }
    let mut tagged = false;
    for batch in &entry.batches {
        if let Some(txid) = batch.schema().metadata().get(HYLEON_MEMWAL_TXID_KEY) {
            tagged = true;
            if visibility.allows(txid) {
                return true;
            }
        }
    }
    if tagged || visibility.ranges_active {
        return false;
    }
    true
}

async fn apply_replay_batches(
    input: ReplayInput,
    batches: Vec<RecordBatch>,
    schema: &ReplaySchema,
) -> lance::Result<(Option<InMemoryMemTables>, u64)> {
    if batches.is_empty() {
        return Ok((input.snapshot, input.next_generation));
    }
    let generation = input.next_generation;
    let next_generation = generation.saturating_add(1);
    let Some(existing) = input.snapshot else {
        let segment = build_memtable_ref(batches, schema, generation).await?;
        return Ok((
            Some(InMemoryMemTables {
                active: segment,
                frozen: Vec::new(),
            }),
            next_generation,
        ));
    };
    if existing.frozen.len() >= MAX_REPLAY_SEGMENTS.saturating_sub(1) {
        let mut combined = snapshot_batches(&existing);
        combined.extend(batches);
        let merged = build_memtable_ref(combined, schema, generation).await?;
        return Ok((
            Some(InMemoryMemTables {
                active: merged,
                frozen: Vec::new(),
            }),
            next_generation,
        ));
    }
    let segment = build_memtable_ref(batches, schema, generation).await?;
    let mut tables = existing;
    tables.frozen.push(tables.active);
    tables.active = segment;
    Ok((Some(tables), next_generation))
}

fn snapshot_batches(snapshot: &InMemoryMemTables) -> Vec<RecordBatch> {
    let mut tables: Vec<&InMemoryMemTableRef> = std::iter::once(&snapshot.active)
        .chain(snapshot.frozen.iter())
        .collect();
    tables.sort_by_key(|table| table.generation);
    let mut batches = Vec::new();
    for table in tables {
        let visible = table
            .index_store
            .visible_count()
            .min(table.batch_store.len());
        for position in 0..visible {
            if let Some(stored) = table.batch_store.get(position) {
                batches.push(stored.data.clone());
            }
        }
    }
    batches
}

async fn build_memtable_ref(
    batches: Vec<RecordBatch>,
    replay_schema: &ReplaySchema,
    generation: u64,
) -> lance::Result<InMemoryMemTableRef> {
    let capacity = batches.len();
    let mut memtable = MemTable::with_capacity(
        Arc::clone(&replay_schema.schema),
        generation,
        replay_schema.pk_field_ids.clone(),
        CacheConfig::default(),
        capacity,
    )?;
    memtable.insert_batches_only(batches).await?;
    let batch_store = memtable.batch_store();
    let mut built_indexes = IndexStore::new();
    if !replay_schema.pk_columns.is_empty() {
        let pk_index_columns = replay_schema
            .pk_columns
            .iter()
            .cloned()
            .zip(replay_schema.pk_field_ids.iter().copied())
            .collect::<Vec<_>>();
        built_indexes.enable_pk_index(&pk_index_columns);
    }
    let index_store = Arc::new(built_indexes);
    let stored: Vec<StoredBatch> = (0..batch_store.len())
        .filter_map(|position| batch_store.get(position).cloned())
        .collect();
    if !stored.is_empty() {
        index_store.insert_batches(&stored)?;
    }
    Ok(InMemoryMemTableRef {
        batch_store,
        index_store,
        schema: memtable.schema().clone(),
        generation: memtable.generation(),
    })
}

fn bind_batch_to_schema(
    batch: RecordBatch,
    schema: &Arc<ArrowSchema>,
) -> lance::Result<RecordBatch> {
    if batch.schema().as_ref() == schema.as_ref() {
        return Ok(batch);
    }
    let mut columns: Vec<ArrayRef> = Vec::with_capacity(schema.fields().len());
    for (column, field) in batch.columns().iter().zip(schema.fields().iter()) {
        if column.data_type() == field.data_type() {
            columns.push(Arc::clone(column));
        } else {
            let column_data = column.to_data();
            let data = restamp_data(&column_data, field.data_type())?;
            columns.push(make_array(data));
        }
    }
    RecordBatch::try_new(Arc::clone(schema), columns)
        .map_err(|err| lance_core::Error::invalid_input(format!("replay batch schema: {err}")))
}

fn restamp_data(data: &ArrayData, data_type: &DataType) -> lance::Result<ArrayData> {
    if data.data_type() == data_type {
        return Ok(data.clone());
    }
    let child_types = match data_type {
        DataType::Struct(fields) => Some(
            fields
                .iter()
                .map(|field| field.data_type())
                .collect::<Vec<_>>(),
        ),
        DataType::List(field)
        | DataType::LargeList(field)
        | DataType::FixedSizeList(field, _)
        | DataType::Map(field, _) => Some(vec![field.data_type()]),
        _ => None,
    };
    let child_data = match child_types {
        Some(types) if types.len() == data.child_data().len() => data
            .child_data()
            .iter()
            .zip(types.iter())
            .map(|(child, data_type)| restamp_data(child, data_type))
            .collect::<lance::Result<Vec<_>>>()?,
        _ => data.child_data().to_vec(),
    };
    data.clone()
        .into_builder()
        .data_type(data_type.clone())
        .child_data(child_data)
        .build()
        .map_err(|err| lance_core::Error::invalid_input(format!("replay batch schema: {err}")))
}

#[allow(deprecated)]
pub async fn open_generation(base: &Dataset, uri: &str) -> lance::Result<Dataset> {
    let mut builder = DatasetBuilder::from_uri(uri).with_session(base.session());
    if let Some(params) = base.store_params() {
        let mut derived = params.clone();
        derived.object_store = None;
        builder = builder.with_store_params(derived);
    }
    builder.load().await
}

pub fn load_if_enabled_with_visibility(
    dataset: &Dataset,
    visibility: Option<Arc<MemWalVisibility>>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Option<MemWalReadSnapshot>> {
    block_on_result(
        async {
            let Some(details) = dataset.mem_wal_index_details().await? else {
                return Ok(None);
            };
            if visibility.is_some() {
                load_state_with_visibility(dataset, &details, visibility)
                    .await
                    .map(Some)
            } else {
                load_state(dataset, &details).await.map(Some)
            }
        },
        code,
        what,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_count_rows(dataset: *mut c_void) -> i64 {
    ffi_guard!({ to_c_i64(mem_wal_count_rows_inner(dataset)) })
}

fn mem_wal_count_rows_inner(dataset: *mut c_void) -> FfiResult<i64> {
    let code = ErrorCode::DatasetCountRows;
    let what = "dataset mem_wal count rows";
    let handle = unsafe { dataset_handle(dataset)? };
    let dataset = handle.dataset_arc();
    let state =
        load_if_enabled_with_visibility(&dataset, handle.mem_wal_visibility.clone(), code, what)?
            .ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: MemWAL is not enabled on this dataset"),
            )
        })?;
    let pk_columns = primary_key_columns(&dataset);
    let count = if pk_columns.is_empty() {
        block_on_result(
            async {
                let mut total = dataset.count_rows(None).await?;
                for snapshot in &state.snapshots {
                    for sstable in &snapshot.sstables {
                        let uri = sstable_uri(
                            dataset.uri(),
                            &state.dir_id,
                            &snapshot.shard_id,
                            &sstable.path,
                        );
                        let generation = open_generation(&dataset, &uri).await?;
                        total += generation.count_rows(None).await?;
                    }
                }
                for memtables in state.in_memory.values() {
                    let memtables =
                        std::iter::once(&memtables.active).chain(memtables.frozen.iter());
                    for memtable in memtables {
                        let visible = memtable.index_store.visible_count();
                        let batches = memtable.batch_store.visible_record_batches(visible);
                        total += batches
                            .iter()
                            .map(arrow_array::RecordBatch::num_rows)
                            .sum::<usize>();
                    }
                }
                Ok::<usize, lance::Error>(total)
            },
            code,
            what,
        )?
    } else {
        let scanner = state.scanner(Arc::clone(&dataset), pk_columns);
        usize::try_from(block_on_result(scanner.count_rows(), code, what)?)
            .map_err(|_| FfiError::new(code, format!("{what}: row count overflow")))?
    };
    i64::try_from(count).map_err(|_| FfiError::new(code, format!("{what}: row count overflow")))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_fragment_count(dataset: *mut c_void) -> i64 {
    ffi_guard!({ to_c_i64(mem_wal_fragment_count_inner(dataset)) })
}

fn mem_wal_fragment_count_inner(dataset: *mut c_void) -> FfiResult<i64> {
    let code = ErrorCode::DatasetScan;
    let what = "dataset mem_wal fragment count";
    let handle = unsafe { dataset_handle(dataset)? };
    let dataset = handle.dataset_arc();
    let state =
        load_if_enabled_with_visibility(&dataset, handle.mem_wal_visibility.clone(), code, what)?
            .ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: MemWAL is not enabled on this dataset"),
            )
        })?;
    let base_fragments = dataset.fragments().len() as u64;
    let sstables: u64 = state
        .snapshots
        .iter()
        .map(|snapshot| snapshot.sstables.len() as u64)
        .sum();
    let has_memory_layer = state.in_memory.values().any(memtable_group_has_rows);
    let total = base_fragments + sstables + u64::from(has_memory_layer);
    i64::try_from(total)
        .map_err(|_| FfiError::new(code, format!("{what}: fragment count overflow")))
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_live_bytes(dataset: *mut c_void) -> i64 {
    ffi_guard!({ to_c_i64(mem_wal_live_bytes_inner(dataset)) })
}

fn mem_wal_live_bytes_inner(dataset: *mut c_void) -> FfiResult<i64> {
    let code = ErrorCode::DatasetScan;
    let what = "dataset mem_wal live bytes";
    let handle = unsafe { dataset_handle(dataset)? };
    let dataset = handle.dataset_arc();
    let bytes = block_on_result(
        async {
            let Some(details) = dataset.mem_wal_index_details().await? else {
                return Ok(None);
            };
            live_bytes_for_details(&dataset, &details).await.map(Some)
        },
        code,
        what,
    )?
    .ok_or_else(|| {
        FfiError::new(
            code,
            format!("{what}: MemWAL is not enabled on this dataset"),
        )
    })?;
    i64::try_from(bytes).map_err(|_| FfiError::new(code, format!("{what}: byte count overflow")))
}

fn usize_bytes(bytes: usize) -> u64 {
    u64::try_from(bytes).unwrap_or(u64::MAX)
}

async fn live_bytes_for_details(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
) -> lance::Result<u64> {
    use futures::StreamExt;

    let shard_ids = dataset.list_mem_wal_latest_shard_ids().await?;
    let store = dataset.object_store(None).await?;
    let location = dataset.branch_location();
    let pk_columns = primary_key_columns(dataset);
    let replay_schema = Arc::new(ReplaySchema::new(dataset, &pk_columns)?);
    let canonical_uri = mem_wal_registry::canonical_dataset_uri(dataset.uri());
    let cache = ReplayCache::global();
    let live = mem_wal_registry::live_in_memory_memtables(dataset, &details.dir_id).await?;
    let mut total = live.values().fold(0_u64, |total, memtables| {
        total.saturating_add(usize_bytes(memtables_resident_bytes(memtables)))
    });
    for shard_id in shard_ids {
        let manifest_store = ShardManifestStore::new(
            Arc::clone(&store),
            &location.path,
            &details.dir_id,
            shard_id,
            2,
        );
        let Some(manifest) = manifest_store.latest().await? else {
            continue;
        };
        if !live.contains_key(&shard_id) {
            let key = ReplayCacheKey::new(canonical_uri.clone(), &details.dir_id, shard_id);
            let fingerprint = ReplayFingerprint::new(
                &manifest,
                &location.path,
                &replay_schema.schema,
                &pk_columns,
            );
            let memory = cache.cached_bytes(&key, &fingerprint).await;
            total = total.saturating_add(usize_bytes(memory));
        }
        let compacted: Option<u64> = details
            .compacted_sstables
            .iter()
            .filter(|compacted| compacted.shard_id == manifest.shard_id)
            .map(|compacted| compacted.generation)
            .max();
        let shard_path = shard_base_path(&location.path, &details.dir_id, &shard_id);
        for sstable in &manifest.sstables {
            if compacted.is_some_and(|generation| sstable.generation <= generation) {
                continue;
            }
            let prefix = shard_path.clone().join(sstable.path.as_str());
            let mut stream = store.list(Some(prefix.clone()));
            while let Some(item) = stream.next().await {
                let meta = item?;
                total = total.saturating_add(meta.size);
            }
        }
        let cursor = manifest.replay_after_wal_entry_position;
        let wal_dir = shard_wal_path(&location.path, &details.dir_id, &shard_id);
        let listed = match store.list_with_delimiter(Some(&wal_dir)).await {
            Ok(listed) => listed,
            Err(err) if err.is_not_found() => continue,
            Err(err) => {
                return Err(lance_core::Error::io(format!(
                    "list WAL directory {wal_dir}: {err}"
                )));
            }
        };
        let mut has_newer_wal = false;
        let mut anchor_bytes = 0_u64;
        for object in listed.objects {
            let Some(name) = object.location.filename() else {
                continue;
            };
            let Some(position) = parse_wal_entry_position(name) else {
                continue;
            };
            if position > cursor {
                has_newer_wal = true;
                total = total.saturating_add(object.size);
            } else if position == cursor {
                anchor_bytes = anchor_bytes.saturating_add(object.size);
            }
        }
        if !has_newer_wal {
            total = total.saturating_add(anchor_bytes);
        }
    }
    Ok(total)
}

#[cfg(test)]
#[path = "mem_wal_replay_tests.rs"]
mod tests;

#[cfg(test)]
#[path = "mem_wal_cross_process_tests.rs"]
mod cross_process_tests;
