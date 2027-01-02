use std::collections::{HashMap, HashSet};
use std::ffi::{c_char, c_void};
use std::time::Duration;

use arrow_schema::Schema as ArrowSchema;
use lance::dataset::mem_wal::scanner::exec::validate_pk_types;
use lance::dataset::mem_wal::util::parse_bit_reversed_filename;
use lance::dataset::mem_wal::{DatasetMemWalExt, ShardWriterConfig};
use lance::Dataset;
use lance_core::datatypes::LANCE_UNENFORCED_PRIMARY_KEY_POSITION;
use lance_index::mem_wal::{CompactedSsTable, ShardingSpec};
use serde::de::DeserializeOwned;
use serde::{Deserialize, Serialize};

use crate::error::ErrorCode;

use super::output::{to_c_status, to_c_status_with_string_out};
use super::util::{
    block_on_result, dataset_handle, dataset_handle_mut, parse_options_json, FfiError, FfiResult,
};

#[path = "mem_wal_writer.rs"]
pub(super) mod mem_wal_writer;

#[derive(Serialize)]
struct MemWalStatusOutput<'a> {
    enabled: bool,
    dir_id: &'a str,
    num_shards: u32,
    sharding_specs: &'a [ShardingSpec],
    maintained_indexes: &'a [String],
    maintain_all_indexes: bool,
    primary_key_columns: Vec<String>,
    compacted_sstables: &'a [CompactedSsTable],
    writer_config_defaults: &'a HashMap<String, String>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case", deny_unknown_fields)]
enum ShardingInput {
    #[default]
    Unsharded,
    Bucket {
        column: String,
        num_buckets: u32,
    },
    Identity {
        column: String,
    },
    Manual,
}

#[derive(Debug, Default, Deserialize)]
#[serde(deny_unknown_fields)]
struct MemWalInitializeOptions {
    #[serde(default)]
    sharding: ShardingInput,
    #[serde(default)]
    maintained_indexes: Option<Vec<String>>,
    #[serde(default)]
    writer_config_defaults: Option<serde_json::Map<String, serde_json::Value>>,
    #[serde(default)]
    primary_key_columns: Option<Vec<String>>,
}

fn parse_options_with_code<T: DeserializeOwned + Default>(
    options_json: *const c_char,
    what: &'static str,
    code: ErrorCode,
) -> FfiResult<T> {
    unsafe { parse_options_json::<T>(options_json, what) }
        .map_err(|err| FfiError::new(code, err.message))
}

fn parse_entry<T: std::str::FromStr>(
    value: &str,
    key: &str,
    code: ErrorCode,
    source: &str,
) -> FfiResult<T>
where
    T::Err: std::fmt::Display,
{
    value.parse::<T>().map_err(|err| {
        FfiError::new(
            code,
            format!("{source}: invalid writer config value '{value}' for '{key}': {err}"),
        )
    })
}

fn apply_writer_config_entry(
    config: &mut ShardWriterConfig,
    key: &str,
    value: &str,
    code: ErrorCode,
    source: &str,
    strict: bool,
) -> FfiResult<()> {
    match key {
        "durable_write" => config.durable_write = parse_entry(value, key, code, source)?,
        "max_wal_buffer_size" => {
            config.max_wal_buffer_size = parse_entry(value, key, code, source)?;
        }
        "max_wal_flush_interval_ms" => {
            let ms: u64 = parse_entry(value, key, code, source)?;
            config.max_wal_flush_interval = Some(Duration::from_millis(ms));
        }
        "max_wal_persist_retries" => {
            config.max_wal_persist_retries = parse_entry(value, key, code, source)?;
        }
        "wal_persist_retry_base_delay_ms" => {
            let ms: u64 = parse_entry(value, key, code, source)?;
            config.wal_persist_retry_base_delay = Duration::from_millis(ms);
        }
        "max_memtable_size" => {
            config.max_memtable_size = parse_entry(value, key, code, source)?;
        }
        "max_memtable_rows" => {
            config.max_memtable_rows = parse_entry(value, key, code, source)?;
        }
        "max_memtable_batches" => {
            config.max_memtable_batches = parse_entry(value, key, code, source)?;
        }
        "manifest_scan_batch_size" => {
            config.manifest_scan_batch_size = parse_entry(value, key, code, source)?;
        }
        "max_unflushed_memtable_bytes" => {
            config.max_unflushed_memtable_bytes = parse_entry(value, key, code, source)?;
        }
        "backpressure_log_interval_ms" => {
            let ms: u64 = parse_entry(value, key, code, source)?;
            config.backpressure_log_interval = Duration::from_millis(ms);
        }
        "stats_log_interval_ms" => {
            let ms: u64 = parse_entry(value, key, code, source)?;
            config.stats_log_interval = (ms != 0).then(|| Duration::from_millis(ms));
        }
        "enable_memtable" => config.enable_memtable = parse_entry(value, key, code, source)?,
        _ => {
            if let Some(rest) = key.strip_prefix("hnsw.") {
                let Some((index_name, parameter)) = rest.rsplit_once('.') else {
                    if strict {
                        return Err(FfiError::new(
                            code,
                            format!("{source}: unknown writer config key '{key}'"),
                        ));
                    }
                    return Ok(());
                };
                match parameter {
                    "num_edges" => {
                        let value: usize = parse_entry(value, key, code, source)?;
                        config
                            .hnsw_params
                            .entry(index_name.to_string())
                            .or_default()
                            .m = value;
                    }
                    "ef_construction" => {
                        let value: usize = parse_entry(value, key, code, source)?;
                        config
                            .hnsw_params
                            .entry(index_name.to_string())
                            .or_default()
                            .ef_construction = value;
                    }
                    "max_level" => {
                        let value: u16 = parse_entry(value, key, code, source)?;
                        config
                            .hnsw_params
                            .entry(index_name.to_string())
                            .or_default()
                            .max_level = value;
                    }
                    _ if strict => {
                        return Err(FfiError::new(
                            code,
                            format!("{source}: unknown writer config key '{key}'"),
                        ));
                    }
                    _ => {}
                }
            } else if strict {
                return Err(FfiError::new(
                    code,
                    format!("{source}: unknown writer config key '{key}'"),
                ));
            }
        }
    }
    Ok(())
}

fn apply_writer_config_json(
    config: &mut ShardWriterConfig,
    entries: &serde_json::Map<String, serde_json::Value>,
    code: ErrorCode,
    source: &str,
) -> FfiResult<()> {
    for (key, value) in entries {
        let text = match value {
            serde_json::Value::String(text) => text.clone(),
            serde_json::Value::Bool(flag) => flag.to_string(),
            serde_json::Value::Number(number) => number.to_string(),
            _ => {
                return Err(FfiError::new(
                    code,
                    format!("{source}: writer config '{key}' must be a string, number, or boolean"),
                ));
            }
        };
        apply_writer_config_entry(config, key, &text, code, source, true)?;
    }
    Ok(())
}

fn validate_sharding_input(sharding: &ShardingInput) -> FfiResult<()> {
    let code = ErrorCode::MemWalInit;
    match sharding {
        ShardingInput::Bucket {
            column,
            num_buckets,
        } => {
            if column.trim().is_empty() {
                return Err(FfiError::new(
                    code,
                    "mem_wal initialize: bucket sharding requires a non-empty column",
                ));
            }
            if !(1..=1024).contains(num_buckets) {
                return Err(FfiError::new(
                    code,
                    format!("mem_wal initialize: bucket num_buckets must be in [1, 1024], got {num_buckets}"),
                ));
            }
        }
        ShardingInput::Identity { column } => {
            if column.trim().is_empty() {
                return Err(FfiError::new(
                    code,
                    "mem_wal initialize: identity sharding requires a non-empty column",
                ));
            }
        }
        ShardingInput::Unsharded | ShardingInput::Manual => {}
    }
    Ok(())
}

fn apply_primary_key_columns(ds: &mut Dataset, pk_columns: &[String]) -> FfiResult<()> {
    let code = ErrorCode::MemWalInit;
    if pk_columns.is_empty() {
        return Err(FfiError::new(
            code,
            "mem_wal initialize: primary_key_columns must not be empty",
        ));
    }
    let mut seen = HashSet::new();
    for column in pk_columns {
        if !seen.insert(column.as_str()) {
            return Err(FfiError::new(
                code,
                format!("mem_wal initialize: duplicate primary key column '{column}'"),
            ));
        }
    }
    let existing: Vec<String> = ds
        .schema()
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect();
    if !existing.is_empty() {
        if existing == pk_columns {
            return Ok(());
        }
        return Err(FfiError::new(
            code,
            format!(
                "mem_wal initialize: primary_key_columns {pk_columns:?} does not match the existing unenforced primary key {existing:?}"
            ),
        ));
    }
    for column in pk_columns {
        let Some(field) = ds
            .schema()
            .fields
            .iter()
            .find(|field| field.name == *column)
        else {
            return Err(FfiError::new(
                code,
                format!("mem_wal initialize: primary key column '{column}' not found in the dataset schema"),
            ));
        };
        if field.nullable {
            return Err(FfiError::new(
                code,
                format!("mem_wal initialize: primary key column '{column}' must be non-nullable"),
            ));
        }
        if !field.is_leaf() {
            return Err(FfiError::new(
                code,
                format!("mem_wal initialize: primary key column '{column}' must be a leaf field"),
            ));
        }
    }
    let arrow_schema: ArrowSchema = ds.schema().into();
    validate_pk_types(&arrow_schema, pk_columns).map_err(|err| {
        FfiError::new(
            code,
            format!("mem_wal initialize: primary key type validation: {err}"),
        )
    })?;
    let positions: Vec<(String, String)> = pk_columns
        .iter()
        .enumerate()
        .map(|(index, column)| (column.clone(), (index + 1).to_string()))
        .collect();
    let mut builder = ds.update_field_metadata();
    for (column, position) in &positions {
        builder = builder
            .update(
                column.as_str(),
                [(
                    LANCE_UNENFORCED_PRIMARY_KEY_POSITION,
                    Some(position.as_str()),
                )],
            )
            .map_err(|err| {
                FfiError::new(
                    code,
                    format!("mem_wal initialize: update field '{column}' metadata: {err}"),
                )
            })?;
    }
    block_on_result(
        async move { builder.await },
        code,
        "mem_wal initialize primary key metadata",
    )?;
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_status(
    dataset: *mut c_void,
    out_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_json, "out_json", || {
            let handle = unsafe { dataset_handle(dataset)? };
            let details = block_on_result(
                handle.dataset().mem_wal_index_details(),
                ErrorCode::MemWalInit,
                "mem_wal status",
            )?;
            let Some(details) = details else {
                return Ok(serde_json::json!({ "enabled": false }).to_string());
            };
            let primary_key_columns = handle
                .dataset()
                .schema()
                .unenforced_primary_key()
                .iter()
                .map(|field| field.name.clone())
                .collect();
            let output = MemWalStatusOutput {
                enabled: true,
                dir_id: &details.dir_id,
                num_shards: details.num_shards,
                sharding_specs: &details.sharding_specs,
                maintained_indexes: &details.maintained_indexes,
                maintain_all_indexes: details.maintain_all_indexes,
                primary_key_columns,
                compacted_sstables: &details.compacted_sstables,
                writer_config_defaults: &details.writer_config_defaults,
            };
            serde_json::to_string(&output).map_err(|err| {
                FfiError::new(
                    ErrorCode::MemWalInit,
                    format!("mem_wal status serialize: {err}"),
                )
            })
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_mem_wal_initialize(
    dataset: *mut c_void,
    options_json: *const c_char,
) -> i32 {
    ffi_guard!({ to_c_status(mem_wal_initialize_inner(dataset, options_json)) })
}

fn mem_wal_initialize_inner(dataset: *mut c_void, options_json: *const c_char) -> FfiResult<()> {
    let code = ErrorCode::MemWalInit;
    let handle = unsafe { dataset_handle_mut(dataset)? };
    let options: MemWalInitializeOptions =
        parse_options_with_code(options_json, "mem_wal initialize", code)?;
    validate_sharding_input(&options.sharding)?;
    let writer_config = if let Some(defaults) = &options.writer_config_defaults {
        let mut config = ShardWriterConfig::default();
        apply_writer_config_json(
            &mut config,
            defaults,
            code,
            "mem_wal initialize: writer_config_defaults",
        )?;
        Some(config)
    } else {
        None
    };
    let mut ds = (*handle.dataset).clone();
    if let Some(pk_columns) = &options.primary_key_columns {
        apply_primary_key_columns(&mut ds, pk_columns)?;
    }
    let sharding = options.sharding;
    let maintained_indexes = options.maintained_indexes;
    let mut writer_config = writer_config;
    let outcome = block_on_result(
        async {
            let mut builder = ds.initialize_mem_wal();
            builder = match sharding {
                ShardingInput::Unsharded => builder.unsharded(),
                ShardingInput::Bucket {
                    column,
                    num_buckets,
                } => builder.bucket_sharding(column, num_buckets),
                ShardingInput::Identity { column } => builder.identity_sharding(column),
                ShardingInput::Manual => builder,
            };
            if let Some(indexes) = maintained_indexes {
                builder = builder.maintained_indexes(indexes);
            }
            if let Some(config) = writer_config.take() {
                builder = builder.writer_config_defaults(config);
            }
            builder.execute().await
        },
        code,
        "mem_wal initialize",
    );
    handle.refresh(ds);
    outcome
}

pub(super) fn parse_wal_entry_position(name: &str) -> Option<u64> {
    let _ = name.strip_suffix(".arrow")?;
    let position = parse_bit_reversed_filename(name)?;
    (position > 0).then_some(position)
}

#[cfg(test)]
#[path = "mem_wal_tests.rs"]
mod tests;
