use std::collections::HashMap;
use std::ffi::{c_char, c_void};

use arrow_ipc::reader::StreamReader;
use futures::StreamExt;
use lance::dataset::cleanup::CleanupPolicyBuilder;
use lance::dataset::mem_wal::util::{shard_base_path, shard_wal_path};
use lance::dataset::mem_wal::{DatasetMemWalExt, ShardManifestStore};
use lance::dataset::Dataset;
use lance::io::ObjectStore;
use lance_core::Error as LanceError;
use lance_table::system_index::mem_wal::{MemWalIndexDetails, ShardStatus};
use object_store::path::Path as ObjectPath;
use serde::{Deserialize, Serialize};

use crate::error::ErrorCode;

use super::mem_wal::parse_wal_entry_position;
use super::outcome;
use super::output::{to_c_status, write_metrics_json};
use super::util::{
    before_timestamp_from_seconds, block_on_result, dataset_handle, nonzero_u64_to_usize_opt,
    parse_options_json, FfiResult,
};

const MEM_WAL_CLEANUP_STAGE: &str = "vacuum stage cleanup_old_versions";
const MEM_WAL_STAGE: &str = "vacuum stage mem_wal_cleanup";
const SHARD_MANIFEST_SCAN_BATCH_SIZE: usize = 1024;
const FENCE_SENTINEL_KEY: &str = "fence_sentinel";

#[derive(Debug, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct VacuumOptionsInput {
    older_than_seconds: i64,
    delete_unverified: bool,
    error_if_tagged_old_versions: bool,
    retain_n_versions: Option<u64>,
}

impl Default for VacuumOptionsInput {
    fn default() -> Self {
        Self {
            older_than_seconds: 0,
            delete_unverified: false,
            error_if_tagged_old_versions: true,
            retain_n_versions: None,
        }
    }
}

#[derive(Debug, Default, Serialize)]
struct MemWalVacuumMetrics {
    generations: u64,
    bytes: u64,
    wal_entries: u64,
}

#[derive(Debug, Serialize)]
struct VacuumMetricsOutput {
    bytes_removed: u64,
    old_versions: u64,
    #[serde(skip_serializing_if = "Option::is_none")]
    mem_wal_generations_removed: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    mem_wal_bytes_removed: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    mem_wal_wal_entries_removed: Option<u64>,
}

impl VacuumMetricsOutput {
    fn new(bytes_removed: u64, old_versions: u64, mem_wal: Option<MemWalVacuumMetrics>) -> Self {
        let (mem_wal_generations_removed, mem_wal_bytes_removed, mem_wal_wal_entries_removed) =
            mem_wal.map_or((None, None, None), |metrics| {
                (
                    Some(metrics.generations),
                    Some(metrics.bytes),
                    Some(metrics.wal_entries),
                )
            });
        Self {
            bytes_removed,
            old_versions,
            mem_wal_generations_removed,
            mem_wal_bytes_removed,
            mem_wal_wal_entries_removed,
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_vacuum_with_options(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::reset::<*mut c_char>(out_metrics_json, "out_metrics_json").and_then(|()| {
                dataset_vacuum_with_options_inner(dataset, options_json, out_metrics_json)
            }),
        )
    })
}

fn dataset_vacuum_with_options_inner(
    dataset: *mut c_void,
    options_json: *const c_char,
    out_metrics_json: *mut *mut c_char,
) -> FfiResult<()> {
    let options: VacuumOptionsInput =
        unsafe { parse_options_json(options_json, "cleanup_old_versions") }?;
    let before_timestamp =
        before_timestamp_from_seconds(options.older_than_seconds, "older_than_seconds")?;
    let retain_n_versions =
        nonzero_u64_to_usize_opt(options.retain_n_versions, "retain_n_versions")?;
    let handle = unsafe { dataset_handle(dataset)? };
    let ds = (*handle.dataset).clone();
    let mut builder = CleanupPolicyBuilder::default()
        .before_timestamp(before_timestamp)
        .delete_unverified(options.delete_unverified)
        .error_if_tagged_old_versions(options.error_if_tagged_old_versions);
    if let Some(retain_n_versions) = retain_n_versions {
        builder = block_on_result(
            builder.retain_n_versions(&ds, retain_n_versions),
            ErrorCode::DatasetVacuum,
            "vacuum stage cleanup_old_versions retain_n_versions",
        )?;
    }
    let stats = block_on_result(
        ds.cleanup_with_policy(builder.build()),
        ErrorCode::DatasetVacuum,
        MEM_WAL_CLEANUP_STAGE,
    )?;
    let mem_wal = block_on_result(
        cleanup_mem_wal(&ds),
        ErrorCode::DatasetVacuum,
        MEM_WAL_STAGE,
    )?;
    let metrics = VacuumMetricsOutput::new(stats.bytes_removed, stats.old_versions, mem_wal);
    write_metrics_json(
        &metrics,
        out_metrics_json,
        "vacuum metrics_json",
        ErrorCode::DatasetVacuum,
    )
}

fn compacted_progress(details: &MemWalIndexDetails) -> HashMap<String, u64> {
    let mut progress = HashMap::new();
    for compacted in &details.compacted_sstables {
        let shard = compacted.shard_id.to_string();
        progress
            .entry(shard)
            .and_modify(|generation: &mut u64| {
                *generation = (*generation).min(compacted.generation);
            })
            .or_insert(compacted.generation);
    }
    progress
}

fn shard_compaction_limit(caps: &[HashMap<String, u64>], shard: &str) -> Option<u64> {
    let mut limit: Option<u64> = None;
    for cap in caps {
        let generation = *cap.get(shard)?;
        limit = Some(limit.map_or(generation, |current| current.min(generation)));
    }
    limit
}

fn parse_generation_dir(name: &str) -> Option<u64> {
    let (prefix, generation) = name.rsplit_once("_gen_")?;
    if prefix.is_empty()
        || generation.is_empty()
        || !generation.bytes().all(|byte| byte.is_ascii_digit())
    {
        return None;
    }
    generation.parse::<u64>().ok()
}

fn wal_file_is_sentinel_or_unknown(bytes: &[u8]) -> bool {
    let Ok(reader) = StreamReader::try_new(bytes, None) else {
        return true;
    };
    reader.schema().metadata().contains_key(FENCE_SENTINEL_KEY)
}

async fn directory_bytes(store: &ObjectStore, prefix: &ObjectPath) -> Result<u64, LanceError> {
    let mut stream = store.list(Some(prefix.clone()));
    let mut bytes = 0u64;
    while let Some(item) = stream.next().await {
        let meta = item?;
        bytes = bytes.saturating_add(meta.size);
    }
    Ok(bytes)
}

async fn delete_generation_dir(
    store: &ObjectStore,
    prefix: &ObjectPath,
) -> Result<u64, LanceError> {
    let bytes = directory_bytes(store, prefix).await?;
    store.remove_dir_all(prefix.clone()).await?;
    Ok(bytes)
}

async fn cleanup_mem_wal(ds: &Dataset) -> Result<Option<MemWalVacuumMetrics>, LanceError> {
    let Some(details) = ds.mem_wal_index_details().await? else {
        return Ok(None);
    };
    let dir_id = details.dir_id.clone();
    let mut caps = vec![compacted_progress(&details)];
    let mut retained_versions = ds
        .versions()
        .await?
        .into_iter()
        .map(|version| version.version)
        .collect::<Vec<_>>();
    retained_versions.extend(
        ds.list_detached_manifests()
            .await?
            .into_iter()
            .map(|location| location.version),
    );
    for version in retained_versions {
        let snapshot = ds.checkout_version(version).await?;
        if let Some(version_details) = snapshot
            .mem_wal_index_details()
            .await?
            .filter(|details| details.dir_id == dir_id)
        {
            caps.push(compacted_progress(&version_details));
        }
    }
    let store = ds.object_store(None).await?;
    let base_path = ds.branch_location().path;
    let shard_ids = ds.list_mem_wal_latest_shard_ids().await?;
    let mut metrics = MemWalVacuumMetrics::default();
    let mut errors = Vec::new();
    for shard_id in shard_ids {
        let shard = shard_id.to_string();
        let Some(limit) = shard_compaction_limit(&caps, &shard) else {
            cleanup_shard_wal(
                &store,
                &base_path,
                &dir_id,
                shard_id,
                &mut metrics,
                &mut errors,
            )
            .await?;
            continue;
        };
        if let Err(err) = cleanup_shard(
            &store,
            &base_path,
            &dir_id,
            shard_id,
            limit,
            &mut metrics,
            &mut errors,
        )
        .await
        {
            errors.push(format!("shard {shard}: {err}"));
        }
    }
    if !errors.is_empty() {
        return Err(LanceError::io(format!(
            "mem_wal_cleanup failed: {}",
            errors.join("; ")
        )));
    }
    Ok(Some(metrics))
}

async fn shard_manifest(
    store: &std::sync::Arc<ObjectStore>,
    base_path: &ObjectPath,
    dir_id: &str,
    shard_id: lance_table::system_index::mem_wal::ShardId,
) -> Result<Option<lance_table::system_index::mem_wal::ShardManifest>, LanceError> {
    ShardManifestStore::new(
        store.clone(),
        base_path,
        dir_id,
        shard_id,
        SHARD_MANIFEST_SCAN_BATCH_SIZE,
    )
    .latest()
    .await
}

async fn cleanup_shard(
    store: &std::sync::Arc<ObjectStore>,
    base_path: &ObjectPath,
    dir_id: &str,
    shard_id: lance_table::system_index::mem_wal::ShardId,
    limit: u64,
    metrics: &mut MemWalVacuumMetrics,
    errors: &mut Vec<String>,
) -> Result<(), LanceError> {
    let Some(manifest) = shard_manifest(store, base_path, dir_id, shard_id).await? else {
        return Ok(());
    };
    if manifest.status == ShardStatus::Sealed {
        return Ok(());
    }
    let shard_dir = shard_base_path(base_path, dir_id, &shard_id);
    let listed = store.list_with_delimiter(Some(&shard_dir)).await?;
    for prefix in listed.common_prefixes {
        let Some(name) = prefix.filename().map(str::to_string) else {
            continue;
        };
        let Some(generation) = parse_generation_dir(&name) else {
            continue;
        };
        if generation > limit || generation >= manifest.current_generation {
            continue;
        }
        if manifest
            .sstables
            .iter()
            .any(|sstable| sstable.generation == generation || sstable.path == name)
        {
            continue;
        }
        match delete_generation_dir(store, &prefix).await {
            Ok(bytes) => {
                metrics.generations += 1;
                metrics.bytes = metrics.bytes.saturating_add(bytes);
            }
            Err(err) => errors.push(format!("shard {shard_id} generation {generation}: {err}")),
        }
    }
    cleanup_wal_entries(
        store, base_path, dir_id, shard_id, &manifest, metrics, errors,
    )
    .await
}

async fn cleanup_shard_wal(
    store: &std::sync::Arc<ObjectStore>,
    base_path: &ObjectPath,
    dir_id: &str,
    shard_id: lance_table::system_index::mem_wal::ShardId,
    metrics: &mut MemWalVacuumMetrics,
    errors: &mut Vec<String>,
) -> Result<(), LanceError> {
    let Some(manifest) = shard_manifest(store, base_path, dir_id, shard_id).await? else {
        return Ok(());
    };
    if manifest.status == ShardStatus::Sealed {
        return Ok(());
    }
    cleanup_wal_entries(
        store, base_path, dir_id, shard_id, &manifest, metrics, errors,
    )
    .await
}

async fn cleanup_wal_entries(
    store: &std::sync::Arc<ObjectStore>,
    base_path: &ObjectPath,
    dir_id: &str,
    shard_id: lance_table::system_index::mem_wal::ShardId,
    manifest: &lance_table::system_index::mem_wal::ShardManifest,
    metrics: &mut MemWalVacuumMetrics,
    errors: &mut Vec<String>,
) -> Result<(), LanceError> {
    let cursor = manifest.replay_after_wal_entry_position;
    if cursor == 0 {
        return Ok(());
    }
    let wal_dir = shard_wal_path(base_path, dir_id, &shard_id);
    let listed = match store.list_with_delimiter(Some(&wal_dir)).await {
        Ok(listed) => listed,
        Err(err) if err.is_not_found() => return Ok(()),
        Err(err) => return Err(err),
    };
    let highest_position = listed
        .objects
        .iter()
        .filter_map(|object| {
            object
                .location
                .filename()
                .and_then(parse_wal_entry_position)
        })
        .max();
    let preserve_cursor_anchor = highest_position.is_none_or(|position| position <= cursor);
    for object in listed.objects {
        let Some(name) = object.location.filename().map(str::to_string) else {
            continue;
        };
        let Some(position) = parse_wal_entry_position(&name) else {
            continue;
        };
        if position > cursor {
            continue;
        }
        if preserve_cursor_anchor && position == cursor {
            continue;
        }
        let data = match store.read_object(&object.location).await {
            Ok(data) => data,
            Err(object_store::Error::NotFound { .. }) => continue,
            Err(err) => {
                errors.push(format!("shard {shard_id} wal position {position}: {err}"));
                continue;
            }
        };
        let bytes = match data.bytes().await {
            Ok(bytes) => bytes,
            Err(err) => {
                errors.push(format!("shard {shard_id} wal position {position}: {err}"));
                continue;
            }
        };
        if wal_file_is_sentinel_or_unknown(&bytes) {
            continue;
        }
        match store.delete(&object.location).await {
            Ok(()) => {
                metrics.wal_entries += 1;
                metrics.bytes = metrics.bytes.saturating_add(object.size);
            }
            Err(err) if err.is_not_found() => {
                metrics.wal_entries += 1;
                metrics.bytes = metrics.bytes.saturating_add(object.size);
            }
            Err(err) => errors.push(format!("shard {shard_id} wal position {position}: {err}")),
        }
    }
    Ok(())
}

#[cfg(test)]
#[path = "vacuum_tests.rs"]
mod tests;
