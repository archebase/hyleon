use std::collections::HashMap;
use std::future::Future;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError};

use arrow_schema::Schema as ArrowSchema;
use lance::dataset::mem_wal::scanner::InMemoryMemTables;
use lance_index::mem_wal::{ShardId, ShardManifest};
use object_store::path::Path;
use tokio::sync::Mutex as AsyncMutex;

const DEFAULT_MAX_ENTRIES: usize = 128;
const DEFAULT_MAX_BYTES: usize = 64 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct ReplayCacheKey {
    uri: String,
    dir_id: String,
    shard_id: ShardId,
}

impl ReplayCacheKey {
    pub fn new(uri: String, dir_id: &str, shard_id: ShardId) -> Self {
        Self {
            uri,
            dir_id: dir_id.to_string(),
            shard_id,
        }
    }
}

#[derive(Clone, PartialEq, Eq)]
pub struct ReplayFingerprint {
    location: Path,
    shard_spec_id: u32,
    current_generation: u64,
    replay_after_wal_entry_position: u64,
    sstables: Vec<(u64, String)>,
    schema: Arc<ArrowSchema>,
    pk_columns: Vec<String>,
}

impl ReplayFingerprint {
    pub fn new(
        manifest: &ShardManifest,
        location: &Path,
        schema: &Arc<ArrowSchema>,
        pk_columns: &[String],
    ) -> Self {
        Self {
            location: location.clone(),
            shard_spec_id: manifest.shard_spec_id,
            current_generation: manifest.current_generation,
            replay_after_wal_entry_position: manifest.replay_after_wal_entry_position,
            sstables: manifest
                .sstables
                .iter()
                .map(|sstable| (sstable.generation, sstable.path.clone()))
                .collect(),
            schema: Arc::clone(schema),
            pk_columns: pk_columns.to_vec(),
        }
    }
}

#[derive(Clone, Copy)]
pub struct ReplayCacheLimits {
    pub max_entries: usize,
    pub max_bytes: usize,
}

impl Default for ReplayCacheLimits {
    fn default() -> Self {
        Self {
            max_entries: DEFAULT_MAX_ENTRIES,
            max_bytes: DEFAULT_MAX_BYTES,
        }
    }
}

#[cfg(test)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ReplayCacheStats {
    pub hits: u64,
    pub resets: u64,
    pub evictions: u64,
    pub decoded_entries: u64,
}

#[derive(Default)]
struct CacheCounters {
    hits: AtomicU64,
    resets: AtomicU64,
    evictions: AtomicU64,
    decoded_entries: AtomicU64,
}

pub struct ReplayInput {
    pub start_position: u64,
    pub snapshot: Option<InMemoryMemTables>,
    pub next_generation: u64,
}

pub struct ReplayOutput {
    pub snapshot: Option<InMemoryMemTables>,
    pub next_position: u64,
    pub next_generation: u64,
    pub decoded_entries: usize,
}

struct CachedReplay {
    fingerprint: ReplayFingerprint,
    manifest_version: u64,
    next_position: u64,
    next_generation: u64,
    snapshot: Option<InMemoryMemTables>,
    resident_bytes: usize,
}

#[derive(Default)]
struct SlotState {
    cached: Option<CachedReplay>,
}

struct ReplaySlot {
    state: AsyncMutex<SlotState>,
    bytes: AtomicUsize,
    last_used: AtomicU64,
}

impl ReplaySlot {
    fn new(tick: u64) -> Self {
        Self {
            state: AsyncMutex::new(SlotState::default()),
            bytes: AtomicUsize::new(0),
            last_used: AtomicU64::new(tick),
        }
    }
}

struct CacheInner {
    entries: HashMap<ReplayCacheKey, Arc<ReplaySlot>>,
    clock: u64,
}

impl CacheInner {
    const fn next_tick(&mut self) -> u64 {
        self.clock = self.clock.wrapping_add(1);
        self.clock
    }

    fn total_bytes(&self) -> usize {
        self.entries.values().fold(0_usize, |total, slot| {
            total.saturating_add(slot.bytes.load(Ordering::Relaxed))
        })
    }

    fn least_recently_used(&self) -> Option<ReplayCacheKey> {
        self.entries
            .iter()
            .min_by_key(|(_, slot)| slot.last_used.load(Ordering::Relaxed))
            .map(|(key, _)| key.clone())
    }
}

pub struct ReplayCache {
    inner: Mutex<CacheInner>,
    limits: ReplayCacheLimits,
    counters: CacheCounters,
}

impl ReplayCache {
    pub(crate) fn global() -> &'static Self {
        static GLOBAL: OnceLock<ReplayCache> = OnceLock::new();
        GLOBAL.get_or_init(|| {
            Self::new(ReplayCacheLimits {
                max_entries: super::cache_config::replay_cache_max_entries(),
                max_bytes: super::cache_config::replay_cache_max_bytes(),
            })
        })
    }

    pub(crate) fn new(limits: ReplayCacheLimits) -> Self {
        Self {
            inner: Mutex::new(CacheInner {
                entries: HashMap::new(),
                clock: 0,
            }),
            limits,
            counters: CacheCounters::default(),
        }
    }

    fn lock(&self) -> MutexGuard<'_, CacheInner> {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn acquire_slot(&self, key: ReplayCacheKey) -> Arc<ReplaySlot> {
        let mut inner = self.lock();
        let tick = inner.next_tick();
        if let Some(slot) = inner.entries.get(&key).map(Arc::clone) {
            slot.last_used.store(tick, Ordering::Relaxed);
            drop(inner);
            return slot;
        }
        let slot = Arc::new(ReplaySlot::new(tick));
        inner.entries.insert(key, Arc::clone(&slot));
        self.enforce_limits(&mut inner);
        drop(inner);
        slot
    }

    fn enforce_limits(&self, inner: &mut CacheInner) {
        while inner.entries.len() > self.limits.max_entries
            || inner.total_bytes() > self.limits.max_bytes
        {
            let Some(victim) = inner.least_recently_used() else {
                break;
            };
            inner.entries.remove(&victim);
            self.counters.evictions.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn publish(&self, key: &ReplayCacheKey, slot: &Arc<ReplaySlot>) {
        let mut inner = self.lock();
        let current = inner.entries.get(key);
        if !current.is_some_and(|current| Arc::ptr_eq(current, slot)) {
            return;
        }
        let tick = inner.next_tick();
        self.enforce_limits(&mut inner);
        drop(inner);
        slot.last_used.store(tick, Ordering::Relaxed);
    }

    pub fn invalidate(&self, key: &ReplayCacheKey) {
        self.lock().entries.remove(key);
    }

    pub async fn resolve<F, Fut>(
        &self,
        key: ReplayCacheKey,
        fingerprint: ReplayFingerprint,
        manifest_version: u64,
        start_position: u64,
        base_generation: u64,
        load: F,
    ) -> lance::Result<Option<InMemoryMemTables>>
    where
        F: FnOnce(ReplayInput) -> Fut,
        Fut: Future<Output = lance::Result<ReplayOutput>>,
    {
        let slot = self.acquire_slot(key.clone());
        let mut state = slot.state.lock().await;
        let mut detached = false;
        let mut matched_version = manifest_version;
        let input = match &state.cached {
            Some(cached) if cached.fingerprint == fingerprint => {
                self.counters.hits.fetch_add(1, Ordering::Relaxed);
                matched_version = cached.manifest_version.max(manifest_version);
                ReplayInput {
                    start_position: cached.next_position,
                    snapshot: cached.snapshot.clone(),
                    next_generation: cached.next_generation,
                }
            }
            Some(cached) if cached.manifest_version > manifest_version => {
                detached = true;
                ReplayInput {
                    start_position,
                    snapshot: None,
                    next_generation: base_generation,
                }
            }
            _ => {
                self.counters.resets.fetch_add(1, Ordering::Relaxed);
                ReplayInput {
                    start_position,
                    snapshot: None,
                    next_generation: base_generation,
                }
            }
        };
        let output = load(input).await?;
        self.counters.decoded_entries.fetch_add(
            u64::try_from(output.decoded_entries).unwrap_or(u64::MAX),
            Ordering::Relaxed,
        );
        if detached {
            return Ok(output.snapshot);
        }
        let resident_bytes = output.snapshot.as_ref().map_or(0, memtables_resident_bytes);
        state.cached = Some(CachedReplay {
            fingerprint,
            manifest_version: matched_version,
            next_position: output.next_position,
            next_generation: output.next_generation,
            snapshot: output.snapshot.clone(),
            resident_bytes,
        });
        slot.bytes.store(resident_bytes, Ordering::Relaxed);
        drop(state);
        self.publish(&key, &slot);
        Ok(output.snapshot)
    }

    pub(crate) async fn cached_bytes(
        &self,
        key: &ReplayCacheKey,
        fingerprint: &ReplayFingerprint,
    ) -> usize {
        let slot = {
            let inner = self.lock();
            inner.entries.get(key).cloned()
        };
        let Some(slot) = slot else {
            return 0;
        };
        let state = slot.state.lock().await;
        state
            .cached
            .as_ref()
            .filter(|cached| &cached.fingerprint == fingerprint)
            .map_or(0, |cached| cached.resident_bytes)
    }

    #[cfg(test)]
    pub(crate) fn stats(&self) -> ReplayCacheStats {
        ReplayCacheStats {
            hits: self.counters.hits.load(Ordering::Relaxed),
            resets: self.counters.resets.load(Ordering::Relaxed),
            evictions: self.counters.evictions.load(Ordering::Relaxed),
            decoded_entries: self.counters.decoded_entries.load(Ordering::Relaxed),
        }
    }
}

pub fn memtables_resident_bytes(memtables: &InMemoryMemTables) -> usize {
    let frozen = memtables.frozen.iter().fold(0_usize, |total, memtable| {
        total.saturating_add(memtable.resident_bytes())
    });
    memtables.active.resident_bytes().saturating_add(frozen)
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow_array::{Int64Array, RecordBatch};
    use arrow_schema::{DataType, Field};
    use lance::dataset::mem_wal::index::IndexStore;
    use lance::dataset::mem_wal::memtable::batch_store::BatchStore;
    use lance::dataset::mem_wal::scanner::InMemoryMemTableRef;

    fn test_snapshot() -> InMemoryMemTables {
        let schema = Arc::new(ArrowSchema::new(vec![Field::new(
            "id",
            DataType::Int64,
            false,
        )]));
        let batch = RecordBatch::try_new(
            Arc::clone(&schema),
            vec![Arc::new(Int64Array::from(vec![1, 2, 3]))],
        )
        .unwrap();
        let store = BatchStore::with_capacity(1);
        store.append(batch).unwrap();
        InMemoryMemTables {
            active: InMemoryMemTableRef {
                batch_store: Arc::new(store),
                index_store: Arc::new(IndexStore::new()),
                schema,
                generation: 1,
            },
            frozen: Vec::new(),
        }
    }

    fn fingerprint(tag: u64) -> ReplayFingerprint {
        ReplayFingerprint {
            location: Path::from("/test"),
            shard_spec_id: 0,
            current_generation: 1,
            replay_after_wal_entry_position: 0,
            sstables: vec![(tag, String::new())],
            schema: Arc::new(ArrowSchema::empty()),
            pk_columns: Vec::new(),
        }
    }

    fn key(tag: u128) -> ReplayCacheKey {
        ReplayCacheKey::new("file:///test".to_string(), "dir", ShardId::from_u128(tag))
    }

    fn output(decoded_entries: usize) -> ReplayOutput {
        ReplayOutput {
            snapshot: Some(test_snapshot()),
            next_position: 1,
            next_generation: 2,
            decoded_entries,
        }
    }

    fn resolve_once(cache: &ReplayCache, key: ReplayCacheKey, fp: ReplayFingerprint) -> bool {
        crate::runtime::block_on(cache.resolve(key, fp, 1, 1, 1, |_| async { Ok(output(0)) }))
            .unwrap()
            .unwrap()
            .is_some()
    }

    #[test]
    fn evicts_least_recently_used_entries_at_capacity() {
        let cache = ReplayCache::new(ReplayCacheLimits {
            max_entries: 2,
            max_bytes: usize::MAX,
        });
        assert!(resolve_once(&cache, key(1), fingerprint(1)));
        assert!(resolve_once(&cache, key(2), fingerprint(2)));
        assert!(resolve_once(&cache, key(1), fingerprint(1)));
        assert!(resolve_once(&cache, key(3), fingerprint(3)));
        let stats = cache.stats();
        assert_eq!(stats.evictions, 1);
        assert_eq!(stats.hits, 1);
        assert_eq!(stats.resets, 3);
        assert!(resolve_once(&cache, key(2), fingerprint(2)));
        let stats = cache.stats();
        assert_eq!(stats.resets, 4);
    }

    #[test]
    fn evicts_entries_over_byte_budget() {
        let snapshot = test_snapshot();
        let bytes = memtables_resident_bytes(&snapshot);
        assert!(bytes > 0);
        let cache = ReplayCache::new(ReplayCacheLimits {
            max_entries: 8,
            max_bytes: bytes.saturating_mul(2).saturating_sub(1),
        });
        assert!(resolve_once(&cache, key(1), fingerprint(1)));
        assert!(resolve_once(&cache, key(2), fingerprint(2)));
        let stats = cache.stats();
        assert_eq!(stats.evictions, 1);
        assert!(resolve_once(&cache, key(1), fingerprint(1)));
        assert_eq!(cache.stats().resets, 3);
    }

    #[test]
    fn counts_decoded_entries_and_repeated_hits() {
        let cache = ReplayCache::new(ReplayCacheLimits::default());
        crate::runtime::block_on(
            cache.resolve(key(1), fingerprint(1), 1, 1, 1, |_| async { Ok(output(2)) }),
        )
        .unwrap()
        .unwrap();
        crate::runtime::block_on(cache.resolve(key(1), fingerprint(1), 1, 3, 2, |_| async {
            Ok(ReplayOutput {
                snapshot: None,
                next_position: 3,
                next_generation: 2,
                decoded_entries: 0,
            })
        }))
        .unwrap()
        .unwrap();
        let stats = cache.stats();
        assert_eq!(stats.resets, 1);
        assert_eq!(stats.hits, 1);
        assert_eq!(stats.decoded_entries, 2);
    }
}
