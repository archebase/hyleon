use std::collections::{HashMap, HashSet};
use std::ffi::{c_char, c_void};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError};

use arrow_array::RecordBatch;
use arrow_schema::{Schema as ArrowSchema, SchemaRef};
use lance::dataset::mem_wal::util::shard_base_path;
use lance::dataset::mem_wal::{DatasetMemWalExt, ShardManifestStore};
use lance::session::Session;

use crate::error::ErrorCode;

use super::mem_wal::mem_wal_writer::{
    cached_writer_dataset, write_batches_to_mem_wal_deferred, write_batches_to_mem_wal_uncached,
    write_deletes_to_mem_wal, MemWalWriteArtifacts,
};
use super::mem_wal_visibility::parse_visible_sstables_by_shard;
use super::util::{
    cstr_to_str, open_dataset, optional_session_handle, parse_storage_options, FfiError, FfiResult,
};

pub(super) const HYLEON_MEMWAL_TXID_KEY: &str = "hyleon_txid";

pub(super) enum MemWalWriteOp {
    Put(RecordBatch),
    Delete(RecordBatch),
}

pub(super) struct MemWalPendingTxn {
    pub(super) path: String,
    pub(super) storage_options: HashMap<String, String>,
    pub(super) schema: SchemaRef,
    pub(super) ops: Vec<MemWalWriteOp>,
}

static PENDING_REGISTRY: OnceLock<Mutex<HashSet<usize>>> = OnceLock::new();

fn pending_registry() -> MutexGuard<'static, HashSet<usize>> {
    PENDING_REGISTRY
        .get_or_init(|| Mutex::new(HashSet::new()))
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
}

pub(super) fn register_pending(txn: Box<MemWalPendingTxn>) -> *mut c_void {
    let ptr = Box::into_raw(txn).cast::<c_void>();
    pending_registry().insert(ptr as usize);
    ptr
}

pub(super) fn is_pending(ptr: *mut c_void) -> bool {
    !ptr.is_null() && pending_registry().contains(&(ptr as usize))
}

pub(super) fn take_pending(ptr: *mut c_void) -> Option<Box<MemWalPendingTxn>> {
    if ptr.is_null() || !pending_registry().remove(&(ptr as usize)) {
        return None;
    }
    Some(unsafe { Box::from_raw(ptr.cast::<MemWalPendingTxn>()) })
}

pub(super) fn free_pending(ptr: *mut c_void) -> bool {
    take_pending(ptr).is_some()
}

#[allow(clippy::too_many_arguments)]
pub(super) fn commit_pending(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    transaction: *mut c_void,
    txid: Option<&str>,
    collect_ranges: bool,
) -> FfiResult<String> {
    let pending = take_pending(transaction).ok_or_else(|| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            "transaction is not a pending MemWAL transaction",
        )
    })?;
    let path = unsafe { cstr_to_str(path, "path")? }.to_string();
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len)? };
    let session = unsafe { optional_session_handle(session)? };
    let MemWalPendingTxn {
        path: pending_path,
        storage_options: pending_storage_options,
        schema,
        ops,
    } = *pending;
    if pending_path != path {
        return Err(FfiError::new(
            ErrorCode::DatasetCommitTransaction,
            format!(
                "mem_wal transaction commit path '{path}' does not match pending path '{pending_path}'"
            ),
        ));
    }
    if pending_storage_options != storage_options {
        return Err(FfiError::new(
            ErrorCode::DatasetCommitTransaction,
            "mem_wal transaction commit storage options do not match the pending transaction",
        ));
    }
    write_pending(
        &pending_path,
        pending_storage_options,
        session,
        &schema,
        ops,
        ErrorCode::DatasetCommitTransaction,
        "mem_wal transaction commit",
        txid,
        collect_ranges,
    )
}

#[allow(clippy::too_many_arguments)]
pub(super) fn write_pending(
    path: &str,
    storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
    schema: &SchemaRef,
    ops: Vec<MemWalWriteOp>,
    code: ErrorCode,
    what: &str,
    txid: Option<&str>,
    collect_ranges: bool,
) -> FfiResult<String> {
    for (index, op) in ops.iter().enumerate() {
        let MemWalWriteOp::Put(batch) = op else {
            continue;
        };
        if batch.schema() != *schema {
            return Err(FfiError::new(
                code,
                format!(
                    "{what}: batch {index} schema does not match the pending transaction schema"
                ),
            ));
        }
    }
    let has_delete = ops.iter().any(|op| matches!(op, MemWalWriteOp::Delete(_)));
    let dataset = match if has_delete {
        None
    } else {
        cached_writer_dataset(path, schema.as_ref())
    } {
        Some(dataset) => dataset,
        None => Arc::new(
            open_dataset(path, storage_options, session, code)
                .map_err(|err| FfiError::new(code, err.message))?,
        ),
    };
    let artifacts = super::mem_wal::mem_wal_writer::with_writer_lock(dataset.as_ref(), || {
        let mut artifacts = MemWalWriteArtifacts::default();
        let mut pending_puts = Vec::new();
        if has_delete {
            for op in ops {
                match op {
                    MemWalWriteOp::Put(batch) => {
                        pending_puts.push(match txid {
                            Some(txid) => tag_batch_txid(batch, txid),
                            None => batch,
                        });
                    }
                    MemWalWriteOp::Delete(keys) => {
                        let keys = match txid {
                            Some(txid) => tag_batch_txid(keys, txid),
                            None => keys,
                        };
                        if !pending_puts.is_empty() {
                            let batches = std::mem::take(&mut pending_puts);
                            let written = write_batches_to_mem_wal_uncached(
                                Arc::clone(&dataset),
                                batches,
                                code,
                                what,
                            )?;
                            artifacts.extend(written);
                        }
                        let written =
                            write_deletes_to_mem_wal(Arc::clone(&dataset), keys, code, what)?;
                        artifacts.extend(written);
                    }
                }
            }
            if !pending_puts.is_empty() {
                let written = write_batches_to_mem_wal_uncached(
                    Arc::clone(&dataset),
                    pending_puts,
                    code,
                    what,
                )?;
                artifacts.extend(written);
            }
        } else {
            for op in ops {
                if let MemWalWriteOp::Put(batch) = op {
                    pending_puts.push(match txid {
                        Some(txid) => tag_batch_txid(batch, txid),
                        None => batch,
                    });
                }
            }
            if !pending_puts.is_empty() {
                let written = write_batches_to_mem_wal_deferred(
                    Arc::clone(&dataset),
                    pending_puts,
                    code,
                    what,
                )?;
                artifacts.extend(written);
            }
        }
        Ok::<_, FfiError>(artifacts)
    })?;
    if collect_ranges {
        Ok(artifacts.encode())
    } else {
        Ok(String::new())
    }
}

pub(super) fn tag_batch_txid(batch: RecordBatch, txid: &str) -> RecordBatch {
    let schema = batch.schema();
    let mut metadata = schema.metadata().clone();
    metadata.insert(HYLEON_MEMWAL_TXID_KEY.to_string(), txid.to_string());
    let tagged = Arc::new(ArrowSchema::new_with_metadata(
        schema.fields().to_vec(),
        metadata,
    ));
    RecordBatch::try_new(tagged, batch.columns().to_vec()).unwrap_or(batch)
}

#[allow(clippy::too_many_lines)]
#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_remove_sstables(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    artifacts: *const c_char,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<i32> {
            let path = unsafe { cstr_to_str(path, "path")? }.to_string();
            let artifacts = unsafe { cstr_to_str(artifacts, "artifacts")? }.to_string();
            let by_shard = parse_visible_sstables_by_shard(&artifacts)?;
            if by_shard.is_empty() {
                return Ok(0);
            }
            let storage_options =
                unsafe { parse_storage_options(option_keys, option_values, options_len)? };
            let session = unsafe { optional_session_handle(session)? };
            let dataset = open_dataset(
                &path,
                storage_options,
                session,
                ErrorCode::MemWalWriterClose,
            )?;
            let details = super::util::block_on_result(
                dataset.mem_wal_index_details(),
                ErrorCode::MemWalWriterClose,
                "mem_wal remove: details",
            )?
            .ok_or_else(|| {
                FfiError::new(
                    ErrorCode::MemWalWriterClose,
                    "mem_wal remove: MemWAL is not enabled on this dataset",
                )
            })?;
            let store = super::util::block_on_result(
                dataset.object_store(None),
                ErrorCode::MemWalWriterClose,
                "mem_wal remove: object store",
            )?;
            let location = dataset.branch_location();
            let mut removed = 0_i32;
            for (shard_text, remove_set) in by_shard {
                let Ok(shard_id) = shard_text.parse::<lance_index::mem_wal::ShardId>() else {
                    continue;
                };
                let manifest_store = ShardManifestStore::new(
                    std::sync::Arc::clone(&store),
                    &location.path,
                    &details.dir_id,
                    shard_id,
                    2,
                );
                for _ in 0..3 {
                    let Some(manifest) = super::util::block_on_result(
                        manifest_store.latest(),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove: shard manifest",
                    )?
                    else {
                        break;
                    };
                    let remaining: Vec<_> = manifest
                        .sstables
                        .iter()
                        .filter(|sstable| !remove_set.contains(&sstable.generation))
                        .cloned()
                        .collect();
                    let removed_count = manifest.sstables.len().saturating_sub(remaining.len());
                    if removed_count == 0 {
                        break;
                    }
                    let max_remaining = remaining
                        .iter()
                        .map(|sstable| sstable.generation)
                        .max()
                        .unwrap_or(0);
                    if remove_set
                        .iter()
                        .any(|generation| *generation <= max_remaining)
                    {
                        break;
                    }
                    let (epoch, _) = super::util::block_on_result(
                        manifest_store.claim_epoch(manifest.shard_spec_id),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove: claim epoch",
                    )?;
                    let new_generation = if max_remaining == 0 {
                        1
                    } else {
                        max_remaining + 1
                    };
                    let outcome = super::util::block_on_result(
                        manifest_store.commit_update(epoch, |current| {
                            let sstables = current
                                .sstables
                                .iter()
                                .filter(|sstable| !remove_set.contains(&sstable.generation))
                                .cloned()
                                .collect();
                            lance_index::mem_wal::ShardManifest {
                                version: current.next_version(),
                                sstables,
                                current_generation: new_generation,
                                ..current.clone()
                            }
                        }),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove: commit manifest",
                    );
                    if outcome.is_ok() {
                        removed = removed
                            .saturating_add(i32::try_from(removed_count).unwrap_or(i32::MAX));
                        break;
                    }
                }
            }
            Ok(removed)
        })();
        match result {
            Ok(removed) => removed,
            Err(err) => {
                crate::error::set_last_error(err.code, err.message);
                -1
            }
        }
    })
}

#[allow(clippy::too_many_lines)]
#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_remove_compacted_sstables(
    path: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    artifacts: *const c_char,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<i32> {
            let path = unsafe { cstr_to_str(path, "path")? }.to_string();
            let artifacts = unsafe { cstr_to_str(artifacts, "artifacts")? }.to_string();
            let by_shard = parse_visible_sstables_by_shard(&artifacts)?;
            if by_shard.is_empty() {
                return Ok(0);
            }
            let storage_options =
                unsafe { parse_storage_options(option_keys, option_values, options_len)? };
            let session = unsafe { optional_session_handle(session)? };
            let dataset = open_dataset(
                &path,
                storage_options,
                session,
                ErrorCode::MemWalWriterClose,
            )?;
            let details = super::util::block_on_result(
                dataset.mem_wal_index_details(),
                ErrorCode::MemWalWriterClose,
                "mem_wal remove compacted: details",
            )?
            .ok_or_else(|| {
                FfiError::new(
                    ErrorCode::MemWalWriterClose,
                    "mem_wal remove compacted: MemWAL is not enabled on this dataset",
                )
            })?;
            let store = super::util::block_on_result(
                dataset.object_store(None),
                ErrorCode::MemWalWriterClose,
                "mem_wal remove compacted: object store",
            )?;
            let location = dataset.branch_location();
            let mut removed = 0_i32;
            for (shard_text, remove_set) in by_shard {
                let Ok(shard_id) = shard_text.parse::<lance_index::mem_wal::ShardId>() else {
                    continue;
                };
                let manifest_store = ShardManifestStore::new(
                    std::sync::Arc::clone(&store),
                    &location.path,
                    &details.dir_id,
                    shard_id,
                    2,
                );
                for _ in 0..3 {
                    let Some(manifest) = super::util::block_on_result(
                        manifest_store.latest(),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove compacted: shard manifest",
                    )?
                    else {
                        break;
                    };
                    let removed_count = manifest
                        .sstables
                        .iter()
                        .filter(|sstable| remove_set.contains(&sstable.generation))
                        .count();
                    if removed_count == 0 {
                        break;
                    }
                    let (epoch, _) = super::util::block_on_result(
                        manifest_store.claim_epoch(manifest.shard_spec_id),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove compacted: claim epoch",
                    )?;
                    let outcome = super::util::block_on_result(
                        manifest_store.commit_update(epoch, |current| {
                            let sstables = current
                                .sstables
                                .iter()
                                .filter(|sstable| !remove_set.contains(&sstable.generation))
                                .cloned()
                                .collect();
                            lance_index::mem_wal::ShardManifest {
                                version: current.next_version(),
                                sstables,
                                ..current.clone()
                            }
                        }),
                        ErrorCode::MemWalWriterClose,
                        "mem_wal remove compacted: commit manifest",
                    );
                    if outcome.is_ok() {
                        removed = removed
                            .saturating_add(i32::try_from(removed_count).unwrap_or(i32::MAX));
                        let shard_dir = shard_base_path(&location.path, &details.dir_id, &shard_id);
                        if let Ok(listed) = super::util::block_on_result(
                            store.list_with_delimiter(Some(&shard_dir)),
                            ErrorCode::MemWalWriterClose,
                            "mem_wal remove compacted: list shard",
                        ) {
                            for prefix in listed.common_prefixes {
                                let Some(name) = prefix.filename().map(str::to_string) else {
                                    continue;
                                };
                                let Some((_, generation)) = name.rsplit_once("_gen_") else {
                                    continue;
                                };
                                let Ok(generation) = generation.parse::<u64>() else {
                                    continue;
                                };
                                if remove_set.contains(&generation) {
                                    let _ = super::util::block_on_result(
                                        store.remove_dir_all(prefix),
                                        ErrorCode::MemWalWriterClose,
                                        "mem_wal remove compacted: remove generation",
                                    );
                                }
                            }
                        }
                        break;
                    }
                }
            }
            Ok(removed)
        })();
        match result {
            Ok(removed) => removed,
            Err(err) => {
                crate::error::set_last_error(err.code, err.message);
                -1
            }
        }
    })
}

#[cfg(test)]
#[path = "mem_wal_txn_tests.rs"]
mod tests;
