use std::collections::HashMap;
use std::path::{Component, Path, PathBuf};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError, Weak};

use lance::dataset::mem_wal::scanner::InMemoryMemTables;
use lance::dataset::mem_wal::ShardWriter;
use lance::Dataset;
use lance_index::mem_wal::ShardId;

use super::mem_wal::mem_wal_writer::MemWalWriterEntry;

struct WriterRegistry {
    entries: HashMap<String, Weak<MemWalWriterEntry>>,
}

static WRITER_REGISTRY: OnceLock<Mutex<WriterRegistry>> = OnceLock::new();

pub struct RegistryGuard(MutexGuard<'static, WriterRegistry>);

pub fn lock_registry() -> RegistryGuard {
    let guard = WRITER_REGISTRY
        .get_or_init(|| {
            Mutex::new(WriterRegistry {
                entries: HashMap::new(),
            })
        })
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    RegistryGuard(guard)
}

impl RegistryGuard {
    pub fn insert(&mut self, key: String, entry: &Arc<MemWalWriterEntry>) {
        self.0.entries.insert(key, Arc::downgrade(entry));
    }

    pub fn remove(&mut self, key: &str) {
        self.0.entries.remove(key);
    }

    #[cfg(test)]
    pub fn contains(&self, key: &str) -> bool {
        self.0
            .entries
            .get(key)
            .is_some_and(|entry| entry.strong_count() > 0)
    }

    pub fn live_entry(&mut self, key: &str) -> Option<Arc<MemWalWriterEntry>> {
        let entry = self.0.entries.get(key).and_then(Weak::upgrade);
        if entry.is_none() {
            self.0.entries.remove(key);
        }
        entry
    }
}

#[cfg(test)]
pub fn registry_contains(key: &str) -> bool {
    lock_registry().contains(key)
}

pub fn writer_key(dataset: &Dataset, dir_id: &str) -> String {
    format!("{}\0{}", canonical_dataset_uri(dataset.uri()), dir_id)
}

pub fn canonical_dataset_uri(uri: &str) -> String {
    let trimmed = uri.trim_end_matches('/');
    if trimmed.is_empty() {
        return String::new();
    }
    if let Some(path) = trimmed.strip_prefix("file://") {
        return canonical_local_path(path);
    }
    if trimmed.contains("://") {
        return trimmed.to_string();
    }
    canonical_local_path(trimmed)
}

fn canonical_local_path(raw: &str) -> String {
    let path = Path::new(raw);
    if let Ok(canonical) = std::fs::canonicalize(path) {
        return canonical.to_string_lossy().into_owned();
    }
    let absolute = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir().map_or_else(|_| path.to_path_buf(), |dir| dir.join(path))
    };
    normalize_path(&absolute).to_string_lossy().into_owned()
}

fn normalize_path(path: &Path) -> PathBuf {
    let mut normalized = PathBuf::new();
    for component in path.components() {
        match component {
            Component::CurDir => {}
            Component::ParentDir => {
                normalized.pop();
            }
            other => normalized.push(other.as_os_str()),
        }
    }
    normalized
}

pub async fn live_in_memory_memtables(
    dataset: &Dataset,
    dir_id: &str,
) -> lance::Result<HashMap<ShardId, InMemoryMemTables>> {
    let key = writer_key(dataset, dir_id);
    let Some(entry) = lock_registry().live_entry(&key) else {
        return Ok(HashMap::new());
    };
    let shards: Vec<Arc<ShardWriter>> = entry.shard_writers();
    let mut memtables = HashMap::new();
    for writer in shards {
        if !writer.config().enable_memtable {
            continue;
        }
        let shard_id = writer.shard_id();
        let refs = writer.in_memory_memtable_refs().await?;
        memtables.insert(shard_id, refs);
    }
    Ok(memtables)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::test_support::TempDir;

    #[test]
    fn canonical_dataset_uri_normalizes_local_and_file_forms() {
        let dir = TempDir::new("hyleon-mem-wal-registry");
        let plain = dir.uri();
        let canonical = canonical_dataset_uri(&plain);
        assert_eq!(canonical_dataset_uri(&format!("{plain}/")), canonical);
        assert_eq!(canonical_dataset_uri(&format!("file://{plain}")), canonical);
        assert_eq!(
            canonical_dataset_uri("s3://bucket/table/"),
            "s3://bucket/table"
        );
    }
}
