use std::collections::{HashMap, VecDeque};
use std::ffi::{c_char, c_void};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError};

use arrow::array::{
    make_array, Array, ArrayRef, BooleanArray, RecordBatch, StructArray, UInt32Array,
};
use arrow::compute::cast;
use arrow::ffi::FFI_ArrowArray;
use arrow_array::cast::AsArray;
use arrow_array::types::{
    Int16Type, Int32Type, Int64Type, Int8Type, UInt16Type, UInt32Type, UInt64Type, UInt8Type,
};
use arrow_schema::{DataType, Field, Schema as ArrowSchema};
use lance::dataset::mem_wal::{
    evaluate_sharding_spec, DatasetMemWalExt, ShardManifestStore, ShardWriter, ShardWriterConfig,
};
use lance::Dataset;
use lance_arrow::json::convert_json_columns;
use lance_core::datatypes::Schema as LanceSchema;
use lance_index::mem_wal::{MemWalIndexDetails, ShardId, ShardingSpec};
use serde::Deserialize;

use crate::error::ErrorCode;
use crate::runtime;

use super::super::mem_wal_sharding::{resolve_sharding_columns, resolve_sharding_spec};
use super::super::output::{to_c_handle, to_c_status};
use super::super::util::{
    block_on_result, dataset_error_code, dataset_handle, take_arrow_array, take_handle, FfiError,
    FfiResult,
};
use super::{apply_writer_config_entry, apply_writer_config_json, parse_options_with_code};

const FNV128_OFFSET: u128 = 0x6c62_272e_07bb_0142_62b8_2175_6295_c58d;
const FNV128_PRIME: u128 = 0x0000_0000_0100_0000_0000_0000_0000_013b;

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct MemWalWriterOpenOptions {
    shard_writer: Option<serde_json::Map<String, serde_json::Value>>,
    session_key: Option<String>,
}

struct RoutedGroup {
    shard_id: String,
    field_values: HashMap<String, Vec<u8>>,
    batch: RecordBatch,
}

struct PendingGroup {
    shard_id: String,
    field_values: HashMap<String, Vec<u8>>,
    rows: Vec<u32>,
}

#[derive(Debug, Default)]
pub struct MemWalWriteArtifacts {
    ranges: Vec<(String, u64, u64)>,
    sstables: Vec<(String, u64)>,
}

impl MemWalWriteArtifacts {
    pub(crate) fn extend(&mut self, other: Self) {
        self.ranges.extend(other.ranges);
        self.sstables.extend(other.sstables);
    }

    pub(crate) fn encode(self) -> String {
        let ranges = self
            .ranges
            .into_iter()
            .map(|(shard, start, end)| format!("{shard},{start},{end}"))
            .collect::<Vec<_>>()
            .join(";");
        let sstables = self
            .sstables
            .into_iter()
            .map(|(shard, generation)| format!("{shard},{generation}"))
            .collect::<Vec<_>>()
            .join(";");
        format!("{ranges}|{sstables}")
    }
}

struct MemWalWriterState {
    shards: HashMap<String, Arc<ShardWriter>>,
}

pub struct MemWalWriterEntry {
    pub key: String,
    dataset: Arc<Dataset>,
    lance_schema: LanceSchema,
    arrow_schema: Arc<ArrowSchema>,
    delete_schema: Arc<ArrowSchema>,
    dir_id: String,
    sharding_spec: ShardingSpec,
    pub(super) base_config: ShardWriterConfig,
    pub(super) session_key: Option<String>,
    keep_open: bool,
    state: Mutex<MemWalWriterState>,
}

impl MemWalWriterEntry {
    pub fn shard_writers(&self) -> Vec<Arc<ShardWriter>> {
        let state = lock_state(&self.state);
        state.shards.values().map(Arc::clone).collect()
    }

    fn label(&self) -> String {
        self.session_key.as_ref().map_or_else(
            || format!("{} dir_id {}", self.dataset.uri(), self.dir_id),
            |key| {
                format!(
                    "{} dir_id {} session {}",
                    self.dataset.uri(),
                    self.dir_id,
                    key
                )
            },
        )
    }
}

pub(super) struct MemWalWriterHandle {
    pub(super) entry: Arc<MemWalWriterEntry>,
}

fn lock_state(state: &Mutex<MemWalWriterState>) -> MutexGuard<'_, MemWalWriterState> {
    state.lock().unwrap_or_else(PoisonError::into_inner)
}

struct WriterCache {
    entries: HashMap<String, Arc<MemWalWriterEntry>>,
    order: VecDeque<String>,
}

static WRITER_CACHE: OnceLock<Mutex<WriterCache>> = OnceLock::new();

fn writer_cache() -> MutexGuard<'static, WriterCache> {
    WRITER_CACHE
        .get_or_init(|| {
            Mutex::new(WriterCache {
                entries: HashMap::new(),
                order: VecDeque::new(),
            })
        })
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
}

fn touch_writer_cache_entry(cache: &mut WriterCache, key: &str) {
    if let Some(index) = cache.order.iter().position(|item| item == key) {
        cache.order.remove(index);
    }
    cache.order.push_back(key.to_string());
}

fn remove_writer_cache_entry_if_same(
    entry: &Arc<MemWalWriterEntry>,
) -> Option<Arc<MemWalWriterEntry>> {
    let key = crate::ffi::mem_wal_registry::canonical_dataset_uri(entry.dataset.uri());
    let mut cache = writer_cache();
    let same = cache
        .entries
        .get(&key)
        .is_some_and(|cached| Arc::ptr_eq(cached, entry));
    if !same {
        return None;
    }
    let removed = cache.entries.remove(&key);
    if let Some(index) = cache.order.iter().position(|item| item == &key) {
        cache.order.remove(index);
    }
    removed
}

pub fn schemas_compatible(cached: &ArrowSchema, incoming: &ArrowSchema) -> bool {
    cached.fields().len() == incoming.fields().len()
        && cached
            .fields()
            .iter()
            .zip(incoming.fields().iter())
            .all(|(left, right)| {
                left.name() == right.name() && left.data_type() == right.data_type()
            })
}

pub fn cached_writer_dataset(path: &str, _schema: &ArrowSchema) -> Option<Arc<Dataset>> {
    let key = crate::ffi::mem_wal_registry::canonical_dataset_uri(path);
    let cache = writer_cache();
    let dataset = Arc::clone(&cache.entries.get(&key)?.dataset);
    drop(cache);
    Some(dataset)
}

static WRITER_LOCKS: OnceLock<Mutex<HashMap<String, Arc<Mutex<()>>>>> = OnceLock::new();

pub fn with_writer_lock<F, R>(dataset: &Dataset, f: F) -> R
where
    F: FnOnce() -> R,
{
    if !super::super::cache_config::writer_cache_enabled() {
        return f();
    }
    let key = crate::ffi::mem_wal_registry::canonical_dataset_uri(dataset.uri());
    let lock = {
        let mut locks = WRITER_LOCKS
            .get_or_init(|| Mutex::new(HashMap::new()))
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        Arc::clone(locks.entry(key).or_insert_with(|| Arc::new(Mutex::new(()))))
    };
    let _guard = lock.lock().unwrap_or_else(PoisonError::into_inner);
    f()
}

#[cfg(test)]
pub(super) fn registry_contains(key: &str) -> bool {
    crate::ffi::mem_wal_registry::registry_contains(key)
}

fn build_writer_config(
    details: &MemWalIndexDetails,
    overrides: Option<&serde_json::Map<String, serde_json::Value>>,
    code: ErrorCode,
    source: &str,
) -> FfiResult<ShardWriterConfig> {
    let mut config = ShardWriterConfig::default();
    for (key, value) in &details.writer_config_defaults {
        apply_writer_config_entry(&mut config, key, value, code, source, false)?;
    }
    if let Some(overrides) = overrides {
        let source = format!("{source}: shard_writer");
        apply_writer_config_json(&mut config, overrides, code, &source)?;
    }
    Ok(config)
}

fn build_delete_schema(
    arrow_schema: &ArrowSchema,
    lance_schema: &LanceSchema,
    spec: &ShardingSpec,
    code: ErrorCode,
) -> FfiResult<Arc<ArrowSchema>> {
    let what = "mem_wal writer open";
    let mut columns: Vec<String> = lance_schema
        .unenforced_primary_key()
        .iter()
        .map(|field| field.name.clone())
        .collect();
    for column in resolve_sharding_columns(spec, lance_schema, code, what)? {
        if !columns.contains(&column) {
            columns.push(column);
        }
    }
    if columns.is_empty() {
        return Ok(Arc::new(arrow_schema.clone()));
    }
    let fields = columns
        .iter()
        .map(|name| {
            arrow_schema
                .fields()
                .iter()
                .find(|field| field.name() == name)
                .map(|field| field.as_ref().clone())
                .ok_or_else(|| {
                    FfiError::new(
                        code,
                        format!(
                            "{what}: delete key column '{name}' not found in the dataset schema"
                        ),
                    )
                })
        })
        .collect::<FfiResult<Vec<Field>>>()?;
    Ok(Arc::new(ArrowSchema::new(fields)))
}

#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_writer_open(
    dataset: *mut c_void,
    options_json: *const c_char,
) -> *mut c_void {
    ffi_guard!({ to_c_handle(mem_wal_writer_open_inner(dataset, options_json)) })
}

fn mem_wal_writer_open_inner(
    dataset: *mut c_void,
    options_json: *const c_char,
) -> FfiResult<MemWalWriterHandle> {
    let code = ErrorCode::MemWalWriterOpen;
    let what = "mem_wal writer open";
    let handle = unsafe { dataset_handle(dataset)? };
    let options: MemWalWriterOpenOptions = parse_options_with_code(options_json, what, code)?;
    let ds = handle.dataset_arc();
    let details = block_on_result(ds.mem_wal_index_details(), code, what)?.ok_or_else(|| {
        FfiError::new(
            code,
            format!("{what}: MemWAL is not initialized on this dataset"),
        )
    })?;
    let sharding_spec = resolve_sharding_spec(&details, code, what)?;
    let base_config = build_writer_config(&details, options.shard_writer.as_ref(), code, what)?;
    let key = crate::ffi::mem_wal_registry::writer_key(&ds, &details.dir_id);
    let mut registry = crate::ffi::mem_wal_registry::lock_registry();
    if let Some(entry) = registry.live_entry(&key) {
        return Ok(MemWalWriterHandle { entry });
    }
    let lance_schema = ds.schema().clone();
    let arrow_schema = Arc::new(ArrowSchema::from(&lance_schema));
    let delete_schema = build_delete_schema(&arrow_schema, &lance_schema, &sharding_spec, code)?;
    let entry = Arc::new(MemWalWriterEntry {
        key: key.clone(),
        dataset: ds,
        lance_schema,
        arrow_schema,
        delete_schema,
        dir_id: details.dir_id,
        sharding_spec,
        base_config,
        session_key: options.session_key,
        keep_open: false,
        state: Mutex::new(MemWalWriterState {
            shards: HashMap::new(),
        }),
    });
    registry.insert(key, &entry);
    drop(registry);
    Ok(MemWalWriterHandle { entry })
}

pub(super) unsafe fn mem_wal_writer_handle<'a>(
    writer: *mut c_void,
) -> FfiResult<&'a MemWalWriterHandle> {
    if writer.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "mem_wal writer is null",
        ));
    }
    Ok(unsafe { &*writer.cast::<MemWalWriterHandle>() })
}

fn import_mem_wal_batch(
    ffi_array: FFI_ArrowArray,
    schema: Arc<ArrowSchema>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<RecordBatch> {
    let data_type = DataType::Struct(schema.fields().clone());
    let array_data = unsafe { arrow_array::ffi::from_ffi_and_data_type(ffi_array, data_type) }
        .map_err(|err| FfiError::new(code, format!("{what}: array import: {err}")))?;
    let array = make_array(array_data);
    let struct_array = array
        .as_any()
        .downcast_ref::<StructArray>()
        .ok_or_else(|| FfiError::new(code, format!("{what}: array is not a struct")))?;
    RecordBatch::try_new(schema, struct_array.columns().to_vec())
        .map_err(|err| FfiError::new(code, format!("{what}: record batch: {err}")))
}

fn scalar_bytes(
    column: &dyn Array,
    row: usize,
    field_id: &str,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Option<Vec<u8>>> {
    if column.is_null(row) {
        return Ok(None);
    }
    let bytes = match column.data_type() {
        DataType::Boolean => {
            let array = column
                .as_any()
                .downcast_ref::<BooleanArray>()
                .ok_or_else(|| {
                    FfiError::new(
                        code,
                        format!("{what}: shard field '{field_id}' is not boolean"),
                    )
                })?;
            vec![u8::from(array.value(row))]
        }
        DataType::Int8 => column
            .as_primitive::<Int8Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::Int16 => column
            .as_primitive::<Int16Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::Int32 => column
            .as_primitive::<Int32Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::Int64 => column
            .as_primitive::<Int64Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::UInt8 => column
            .as_primitive::<UInt8Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::UInt16 => column
            .as_primitive::<UInt16Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::UInt32 => column
            .as_primitive::<UInt32Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::UInt64 => column
            .as_primitive::<UInt64Type>()
            .value(row)
            .to_le_bytes()
            .to_vec(),
        DataType::Utf8 => column.as_string::<i32>().value(row).as_bytes().to_vec(),
        DataType::LargeUtf8 => column.as_string::<i64>().value(row).as_bytes().to_vec(),
        other => {
            return Err(FfiError::new(
                code,
                format!("{what}: shard field '{field_id}' has unsupported type {other:?}"),
            ));
        }
    };
    Ok(Some(bytes))
}

pub fn shard_id_for_batch(
    batch: &RecordBatch,
    schema: &LanceSchema,
    spec: &ShardingSpec,
    dir_id: &str,
    code: ErrorCode,
    what: &str,
) -> FfiResult<String> {
    let shard_batch = evaluate_sharding_spec(batch, spec, schema)
        .map_err(|err| FfiError::new(code, format!("{what}: evaluate sharding spec: {err}")))?;
    let mut values = Vec::with_capacity(spec.fields.len());
    for field in &spec.fields {
        let column = shard_batch.column_by_name(&field.field_id).ok_or_else(|| {
            FfiError::new(
                code,
                format!(
                    "{what}: sharding result is missing field '{}'",
                    field.field_id
                ),
            )
        })?;
        let bytes = scalar_bytes(column.as_ref(), 0, &field.field_id, code, what)?.ok_or_else(|| {
            FfiError::new(
                code,
                format!(
                    "{what}: sharding field '{}' is null; MemWAL sharding requires non-null shard values",
                    field.field_id
                ),
            )
        })?;
        values.push((field.field_id.clone(), bytes));
    }
    Ok(deterministic_shard_id(dir_id, spec.spec_id, &values))
}

fn fnv128_feed(hash: &mut u128, bytes: &[u8]) {
    for byte in bytes {
        *hash ^= u128::from(*byte);
        *hash = hash.wrapping_mul(FNV128_PRIME);
    }
}

pub(super) fn deterministic_shard_id(
    dir_id: &str,
    spec_id: u32,
    values: &[(String, Vec<u8>)],
) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut hash = FNV128_OFFSET;
    fnv128_feed(&mut hash, dir_id.as_bytes());
    fnv128_feed(&mut hash, &[0]);
    fnv128_feed(&mut hash, &spec_id.to_le_bytes());
    for (field_id, value) in values {
        fnv128_feed(&mut hash, &[0xff]);
        fnv128_feed(&mut hash, field_id.as_bytes());
        fnv128_feed(&mut hash, &[0]);
        fnv128_feed(&mut hash, &(value.len() as u64).to_le_bytes());
        fnv128_feed(&mut hash, value);
    }
    let mut bytes = hash.to_be_bytes();
    bytes[6] = (bytes[6] & 0x0f) | 0x80;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    let mut out = String::with_capacity(36);
    for (index, byte) in bytes.iter().enumerate() {
        if matches!(index, 4 | 6 | 8 | 10) {
            out.push('-');
        }
        out.push(char::from(HEX[usize::from(byte >> 4)]));
        out.push(char::from(HEX[usize::from(byte & 0x0f)]));
    }
    out
}

fn route_batch(
    entry: &MemWalWriterEntry,
    batch: &RecordBatch,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<RoutedGroup>> {
    let spec = &entry.sharding_spec;
    let shard_batch = evaluate_sharding_spec(batch, spec, &entry.lance_schema)
        .map_err(|err| FfiError::new(code, format!("{what}: evaluate sharding spec: {err}")))?;
    let columns: Vec<ArrayRef> = spec
        .fields
        .iter()
        .map(|field| {
            shard_batch
                .column_by_name(&field.field_id)
                .cloned()
                .ok_or_else(|| {
                    FfiError::new(
                        code,
                        format!(
                            "{what}: sharding result is missing field '{}'",
                            field.field_id
                        ),
                    )
                })
        })
        .collect::<FfiResult<_>>()?;
    let mut groups: Vec<PendingGroup> = Vec::new();
    let mut group_index: HashMap<String, usize> = HashMap::new();
    for row in 0..batch.num_rows() {
        let mut values = Vec::with_capacity(spec.fields.len());
        let mut field_values = HashMap::with_capacity(spec.fields.len());
        for (field, column) in spec.fields.iter().zip(columns.iter()) {
            let bytes = scalar_bytes(column.as_ref(), row, &field.field_id, code, what)?
                .ok_or_else(|| {
                    FfiError::new(
                        code,
                        format!(
                            "{what}: sharding field '{}' is null at row {row}; MemWAL sharding requires non-null shard values",
                            field.field_id
                        ),
                    )
                })?;
            values.push((field.field_id.clone(), bytes.clone()));
            field_values.insert(field.field_id.clone(), bytes);
        }
        let shard_key = deterministic_shard_id(&entry.dir_id, spec.spec_id, &values);
        let row_index = u32::try_from(row).map_err(|_| {
            FfiError::new(code, format!("{what}: batch row count exceeds u32::MAX"))
        })?;
        if let Some(&index) = group_index.get(&shard_key) {
            groups[index].rows.push(row_index);
        } else {
            group_index.insert(shard_key.clone(), groups.len());
            groups.push(PendingGroup {
                shard_id: shard_key,
                field_values,
                rows: vec![row_index],
            });
        }
    }
    groups
        .into_iter()
        .map(|group| {
            let indices = UInt32Array::from(group.rows);
            let batch = arrow_select::take::take_record_batch(batch, &indices).map_err(|err| {
                FfiError::new(
                    code,
                    format!("{what}: split batch for shard {}: {err}", group.shard_id),
                )
            })?;
            Ok(RoutedGroup {
                shard_id: group.shard_id,
                field_values: group.field_values,
                batch,
            })
        })
        .collect()
}

async fn ensure_shard_writer(
    entry: &MemWalWriterEntry,
    shards: &mut HashMap<String, Arc<ShardWriter>>,
    shard_id_key: &str,
    field_values: &HashMap<String, Vec<u8>>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Arc<ShardWriter>> {
    if let Some(writer) = shards.get(shard_id_key) {
        return Ok(Arc::clone(writer));
    }
    let shard_id = shard_id_key.parse().map_err(|err| {
        FfiError::new(
            code,
            format!("{what}: invalid shard id '{shard_id_key}': {err}"),
        )
    })?;
    let location = entry.dataset.branch_location();
    let store = entry.dataset.object_store(None).await.map_err(|err| {
        FfiError::new(
            dataset_error_code(&err, code),
            format!("{what}: open object store for shard {shard_id_key}: {err}"),
        )
    })?;
    let manifest_store = ShardManifestStore::new(
        store,
        &location.path,
        &entry.dir_id,
        shard_id,
        entry.base_config.manifest_scan_batch_size,
    );
    manifest_store
        .initialize_shard(entry.sharding_spec.spec_id, field_values.clone())
        .await
        .map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, code),
                format!("{what}: initialize shard {shard_id_key}: {err}"),
            )
        })?;
    let mut config = entry.base_config.clone();
    config.shard_id = shard_id;
    config.shard_spec_id = entry.sharding_spec.spec_id;
    let writer = entry
        .dataset
        .mem_wal_writer(shard_id, config)
        .await
        .map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, code),
                format!("{what}: open shard writer {shard_id_key}: {err}"),
            )
        })?;
    let writer = Arc::new(writer);
    shards.insert(shard_id_key.to_string(), Arc::clone(&writer));
    Ok(writer)
}

fn run_groups(
    entry: &MemWalWriterEntry,
    state: &mut MemWalWriterState,
    groups: Vec<RoutedGroup>,
    delete: bool,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<(String, u64, u64)>> {
    let outcome = runtime::block_on(async {
        let mut completed = Vec::new();
        let mut ranges = Vec::new();
        for group in groups {
            let RoutedGroup {
                shard_id,
                field_values,
                batch,
            } = group;
            let writer = ensure_shard_writer(
                entry,
                &mut state.shards,
                &shard_id,
                &field_values,
                code,
                what,
            )
            .await?;
            let before = writer.wal_stats().next_wal_entry_position;
            let result = if delete {
                writer.delete(vec![batch]).await
            } else {
                writer.put(vec![batch]).await
            };
            match result {
                Ok(_) => {
                    let after = writer.wal_stats().next_wal_entry_position;
                    if after > before {
                        ranges.push((writer.shard_id().to_string(), before, after - 1));
                    }
                    completed.push(shard_id);
                }
                Err(err) => {
                    return Err(FfiError::new(
                        code,
                        format!(
                            "{what}: shard {shard_id} failed: {err}; completed shards are retained: {completed:?} (writer {})",
                            entry.label()
                        ),
                    ));
                }
            }
        }
        Ok(ranges)
    })
    .map_err(|err| FfiError::new(code, format!("{what}: runtime: {err}")))?;
    outcome
}

#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_writer_put(writer: *mut c_void, array: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(mem_wal_writer_put_inner(writer, array)) })
}

fn mem_wal_writer_put_inner(writer: *mut c_void, array: *mut c_void) -> FfiResult<()> {
    let code = ErrorCode::MemWalWriterPut;
    let what = "mem_wal writer put";
    let ffi_array = unsafe { take_arrow_array(array, "array")? };
    let handle = unsafe { mem_wal_writer_handle(writer)? };
    let entry = Arc::clone(&handle.entry);
    let batch = import_mem_wal_batch(ffi_array, Arc::clone(&entry.arrow_schema), code, what)?;
    if batch.num_rows() == 0 {
        return Err(FfiError::new(code, format!("{what}: batch has no rows")));
    }
    let groups = route_batch(&entry, &batch, code, what)?;
    let mut state = lock_state(&entry.state);
    run_groups(&entry, &mut state, groups, false, code, what).map(|_| ())
}

#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_writer_delete(
    writer: *mut c_void,
    keys: *mut c_void,
) -> i32 {
    ffi_guard!({ to_c_status(mem_wal_writer_delete_inner(writer, keys)) })
}

fn choose_delete_schema(
    entry: &MemWalWriterEntry,
    ffi_array: &FFI_ArrowArray,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Arc<ArrowSchema>> {
    let child_count = usize::try_from(ffi_array.n_children).map_err(|_| {
        FfiError::new(
            code,
            format!(
                "{what}: invalid keys array child count {}",
                ffi_array.n_children
            ),
        )
    })?;
    let delete_count = entry.delete_schema.fields().len();
    let full_count = entry.arrow_schema.fields().len();
    if child_count == delete_count {
        return Ok(Arc::clone(&entry.delete_schema));
    }
    if child_count == full_count {
        return Ok(Arc::clone(&entry.arrow_schema));
    }
    let names = entry
        .delete_schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect::<Vec<_>>()
        .join(", ");
    Err(FfiError::new(
        code,
        format!(
            "{what}: keys batch has {child_count} column(s); expected {delete_count} column(s) [{names}] or the full table schema ({full_count} columns)"
        ),
    ))
}

fn mem_wal_writer_delete_inner(writer: *mut c_void, keys: *mut c_void) -> FfiResult<()> {
    let code = ErrorCode::MemWalWriterDelete;
    let what = "mem_wal writer delete";
    let ffi_array = unsafe { take_arrow_array(keys, "keys")? };
    let handle = unsafe { mem_wal_writer_handle(writer)? };
    let entry = Arc::clone(&handle.entry);
    let schema = choose_delete_schema(&entry, &ffi_array, code, what)?;
    let batch = import_mem_wal_batch(ffi_array, schema, code, what)?;
    if batch.num_rows() == 0 {
        return Err(FfiError::new(code, format!("{what}: batch has no rows")));
    }
    let groups = route_batch(&entry, &batch, code, what)?;
    let mut state = lock_state(&entry.state);
    run_groups(&entry, &mut state, groups, true, code, what).map(|_| ())
}

#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_writer_flush(writer: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(mem_wal_writer_flush_inner(writer)) })
}

fn mem_wal_writer_flush_inner(writer: *mut c_void) -> FfiResult<()> {
    let code = ErrorCode::MemWalWriterFlush;
    let what = "mem_wal writer flush";
    let handle = unsafe { mem_wal_writer_handle(writer)? };
    let entry = Arc::clone(&handle.entry);
    let state = lock_state(&entry.state);
    let shards: Vec<(String, Arc<ShardWriter>)> = state
        .shards
        .iter()
        .map(|(shard_id, writer)| (shard_id.clone(), Arc::clone(writer)))
        .collect();
    drop(state);
    flush_shards(&shards, code, what).map(|_| ())
}

fn flush_shards(
    shards: &[(String, Arc<ShardWriter>)],
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<(String, Option<u64>)>> {
    runtime::block_on(async {
        let mut generations = Vec::with_capacity(shards.len());
        for (shard_id, writer) in shards {
            let fence = writer.force_freeze_active().await.map_err(|err| {
                FfiError::new(
                    code,
                    format!("{what}: shard {shard_id} force_freeze_active: {err}"),
                )
            })?;
            let generation = fence.frozen_generation();
            fence.wait().await.map_err(|err| {
                FfiError::new(
                    code,
                    format!("{what}: shard {shard_id} wait for flush: {err}"),
                )
            })?;
            generations.push((shard_id.clone(), generation));
        }
        Ok::<_, FfiError>(generations)
    })
    .map_err(|err| FfiError::new(code, format!("{what}: runtime: {err}")))?
}

fn latest_sstable_generations(
    entry: &MemWalWriterEntry,
    shard_id_text: &str,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<(String, u64)>> {
    let shard_id = shard_id_text.parse::<ShardId>().map_err(|err| {
        FfiError::new(
            code,
            format!("{what}: invalid shard id '{shard_id_text}': {err}"),
        )
    })?;
    runtime::block_on(async {
        let store = entry.dataset.object_store(None).await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, code),
                format!("{what}: open object store for shard {shard_id_text}: {err}"),
            )
        })?;
        let location = entry.dataset.branch_location();
        let manifest_store = ShardManifestStore::new(
            store,
            &location.path,
            &entry.dir_id,
            shard_id,
            entry.base_config.manifest_scan_batch_size,
        );
        let Some(manifest) = manifest_store.latest().await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, code),
                format!("{what}: read shard {shard_id_text} manifest: {err}"),
            )
        })?
        else {
            return Ok(Vec::new());
        };
        Ok(manifest
            .sstables
            .iter()
            .map(|sstable| (shard_id_text.to_string(), sstable.generation))
            .collect())
    })
    .map_err(|err| FfiError::new(code, format!("{what}: runtime: {err}")))?
}

#[no_mangle]
pub unsafe extern "C" fn lance_mem_wal_writer_close(writer: *mut c_void) -> i32 {
    ffi_guard!({ to_c_status(mem_wal_writer_close_inner(writer)) })
}

fn mem_wal_writer_close_inner(writer: *mut c_void) -> FfiResult<()> {
    let code = ErrorCode::MemWalWriterClose;
    let handle = unsafe { take_handle::<MemWalWriterHandle>(writer, "mem_wal writer")? };
    let entry = Arc::clone(&handle.entry);
    drop(handle);
    let mut registry = crate::ffi::mem_wal_registry::lock_registry();
    if Arc::strong_count(&entry) > 1 {
        return Ok(());
    }
    registry.remove(&entry.key);
    let shards: Vec<(String, Arc<ShardWriter>)> = {
        let mut state = lock_state(&entry.state);
        state.shards.drain().collect()
    };
    let outcome = close_shards(shards, code, "mem_wal writer close");
    drop(registry);
    outcome
}

fn close_shards(
    shards: Vec<(String, Arc<ShardWriter>)>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<()> {
    let mut errors = Vec::new();
    for (shard_id, writer) in shards {
        let outcome = Arc::try_unwrap(writer).map_or_else(
            |_| Err("shard writer still has other references".to_string()),
            |writer| {
                runtime::block_on(writer.close())
                    .map_err(|err| format!("runtime: {err}"))
                    .and_then(|result| result.map_err(|err| format!("{err}")))
            },
        );
        if let Err(message) = outcome {
            errors.push(format!("shard {shard_id}: {message}"));
        }
    }
    if errors.is_empty() {
        Ok(())
    } else {
        Err(FfiError::new(
            code,
            format!("{what}: {}", errors.join("; ")),
        ))
    }
}

fn create_writer_entry(
    dataset: Arc<Dataset>,
    details: MemWalIndexDetails,
    keep_open: bool,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Arc<MemWalWriterEntry>> {
    let sharding_spec =
        resolve_sharding_spec(&details, ErrorCode::MemWalWriterOpen, "mem_wal writer open")?;
    let mut base_config = build_writer_config(&details, None, code, what)?;
    base_config.durable_write = true;
    base_config.enable_memtable = true;
    base_config.max_wal_buffer_size = 1;
    if base_config.max_wal_flush_interval.is_none() {
        base_config.max_wal_flush_interval = Some(std::time::Duration::from_millis(100));
    }
    let lance_schema = dataset.schema().clone();
    let arrow_schema = Arc::new(ArrowSchema::from(&lance_schema));
    let delete_schema = build_delete_schema(&arrow_schema, &lance_schema, &sharding_spec, code)?;
    Ok(Arc::new(MemWalWriterEntry {
        key: crate::ffi::mem_wal_registry::writer_key(&dataset, &details.dir_id),
        dataset,
        lance_schema,
        arrow_schema,
        delete_schema,
        dir_id: details.dir_id,
        sharding_spec,
        base_config,
        session_key: None,
        keep_open,
        state: Mutex::new(MemWalWriterState {
            shards: HashMap::new(),
        }),
    }))
}

fn create_uncached_writer_entry(
    dataset: Arc<Dataset>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Arc<MemWalWriterEntry>> {
    let details =
        block_on_result(dataset.mem_wal_index_details(), code, what)?.ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: MemWAL is not initialized on this dataset"),
            )
        })?;
    create_writer_entry(dataset, details, false, code, what)
}

fn close_writer_entry_shards(entry: &Arc<MemWalWriterEntry>) -> FfiResult<()> {
    let shards: Vec<(String, Arc<ShardWriter>)> = {
        let mut state = lock_state(&entry.state);
        state.shards.drain().collect()
    };
    close_shards(
        shards,
        ErrorCode::MemWalWriterClose,
        "mem_wal writer cache eviction",
    )
}

pub fn invalidate_writer_cache(path: &str) {
    let canonical = crate::ffi::mem_wal_registry::canonical_dataset_uri(path);
    let mut victims = Vec::new();
    {
        let mut cache = writer_cache();
        let keys: Vec<String> = cache
            .entries
            .keys()
            .filter(|key| *key == &canonical)
            .cloned()
            .collect();
        for key in keys {
            if let Some(entry) = cache.entries.remove(&key) {
                if let Some(index) = cache.order.iter().position(|item| item == &key) {
                    cache.order.remove(index);
                }
                victims.push(entry);
            }
        }
        drop(cache);
    }
    for entry in victims {
        let _ = close_writer_entry_shards(&entry);
    }
}

fn get_or_create_writer_entry(
    dataset: Arc<Dataset>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Arc<MemWalWriterEntry>> {
    let key = crate::ffi::mem_wal_registry::canonical_dataset_uri(dataset.uri());
    let arrow_schema = ArrowSchema::from(dataset.schema());
    let stale = {
        let mut cache = writer_cache();
        let entry = cache.entries.get(&key).cloned();
        if let Some(entry) = entry {
            if schemas_compatible(entry.arrow_schema.as_ref(), &arrow_schema) {
                touch_writer_cache_entry(&mut cache, &key);
                drop(cache);
                return Ok(entry);
            }
            cache.entries.remove(&key);
            if let Some(index) = cache.order.iter().position(|item| item == &key) {
                cache.order.remove(index);
            }
            drop(cache);
            Some(entry)
        } else {
            drop(cache);
            None
        }
    };
    if let Some(entry) = stale {
        let _ = close_writer_entry_shards(&entry);
    }
    let details =
        block_on_result(dataset.mem_wal_index_details(), code, what)?.ok_or_else(|| {
            FfiError::new(
                code,
                format!("{what}: MemWAL is not initialized on this dataset"),
            )
        })?;
    let entry = create_writer_entry(dataset, details, true, code, what)?;
    let mut evicted = Vec::new();
    {
        let mut cache = writer_cache();
        if let Some(existing) = cache.entries.get(&key).cloned() {
            touch_writer_cache_entry(&mut cache, &key);
            drop(cache);
            let _ = close_writer_entry_shards(&entry);
            return Ok(existing);
        }
        while cache.entries.len() >= super::super::cache_config::writer_cache_max_entries() {
            let candidate = cache
                .order
                .iter()
                .find(|candidate| {
                    cache
                        .entries
                        .get(*candidate)
                        .is_some_and(|entry| Arc::strong_count(entry) == 1)
                })
                .cloned();
            let Some(candidate) = candidate else {
                break;
            };
            if let Some(old) = cache.entries.remove(&candidate) {
                if let Some(index) = cache.order.iter().position(|item| item == &candidate) {
                    cache.order.remove(index);
                }
                evicted.push(old);
            }
        }
        cache.entries.insert(key.clone(), Arc::clone(&entry));
        cache.order.push_back(key);
    }
    for old in evicted {
        let _ = close_writer_entry_shards(&old);
    }
    Ok(entry)
}

fn validate_delete_keys_batch(
    entry: &MemWalWriterEntry,
    batch: &RecordBatch,
    code: ErrorCode,
    what: &str,
) -> FfiResult<()> {
    let schema = batch.schema();
    let matches = |expected: &ArrowSchema| {
        schema.fields().len() == expected.fields().len()
            && schema
                .fields()
                .iter()
                .zip(expected.fields().iter())
                .all(|(actual, expected)| {
                    actual.name() == expected.name() && actual.data_type() == expected.data_type()
                })
    };
    if matches(&entry.delete_schema) || matches(&entry.arrow_schema) {
        return Ok(());
    }
    let names = entry
        .delete_schema
        .fields()
        .iter()
        .map(|field| field.name().as_str())
        .collect::<Vec<_>>()
        .join(", ");
    Err(FfiError::new(
        code,
        format!(
            "{what}: keys batch schema does not match the delete schema [{names}] or the full table schema"
        ),
    ))
}

fn conform_batch_to_entry_schema(
    batch: &RecordBatch,
    target_schema: &Arc<ArrowSchema>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<RecordBatch> {
    if batch.schema().fields().len() != target_schema.fields().len() {
        return Err(FfiError::new(
            code,
            format!(
                "{what}: batch has {} columns but the base table schema has {}",
                batch.schema().fields().len(),
                target_schema.fields().len()
            ),
        ));
    }
    for (index, (actual, expected)) in batch
        .schema()
        .fields()
        .iter()
        .zip(target_schema.fields().iter())
        .enumerate()
    {
        if actual.name() != expected.name() {
            return Err(FfiError::new(
                code,
                format!(
                    "{what}: batch column {index} is named '{}', expected '{}'",
                    actual.name(),
                    expected.name()
                ),
            ));
        }
    }
    let metadata = batch.schema().metadata().clone();
    let batch = convert_json_columns(batch)
        .map_err(|err| FfiError::new(code, format!("{what}: convert JSON columns: {err}")))?;
    let mut columns = Vec::with_capacity(target_schema.fields().len());
    for (index, field) in target_schema.fields().iter().enumerate() {
        let column = batch.column(index);
        if column.data_type() == field.data_type() {
            columns.push(Arc::clone(column));
            continue;
        }
        let converted = cast(column.as_ref(), field.data_type()).map_err(|err| {
            FfiError::new(
                code,
                format!(
                    "{what}: convert column '{}' from {} to {}: {err}",
                    field.name(),
                    column.data_type(),
                    field.data_type()
                ),
            )
        })?;
        columns.push(converted);
    }
    let schema = if metadata.is_empty() {
        Arc::clone(target_schema)
    } else {
        Arc::new(ArrowSchema::new_with_metadata(
            target_schema.fields().to_vec(),
            metadata,
        ))
    };
    RecordBatch::try_new(schema, columns).map_err(|err| {
        let message = err
            .to_string()
            .replace("declared as non-nullable", "marked non-null");
        FfiError::new(
            code,
            format!("{what}: bind batch to base schema: {message}"),
        )
    })
}

fn collect_flush_sstables(
    entry: &MemWalWriterEntry,
    generations: Vec<(String, Option<u64>)>,
    touched: &[(String, u64, u64)],
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<(String, u64)>> {
    let touched_shards: Vec<&str> = touched.iter().map(|(shard, _, _)| shard.as_str()).collect();
    let mut sstables = Vec::new();
    for (shard_id, generation) in generations {
        if let Some(generation) = generation {
            sstables.push((shard_id, generation));
        } else if touched_shards.contains(&shard_id.as_str()) {
            sstables.extend(latest_sstable_generations(entry, &shard_id, code, what)?);
        }
    }
    Ok(sstables)
}

fn run_mem_wal_ops(
    dataset: Arc<Dataset>,
    ops: Vec<(RecordBatch, bool)>,
    code: ErrorCode,
    what: &str,
    use_writer_cache: bool,
) -> FfiResult<MemWalWriteArtifacts> {
    let cache_enabled = use_writer_cache
        && super::super::cache_config::writer_cache_enabled()
        && !ops.iter().any(|(_, delete)| *delete);
    if !cache_enabled {
        invalidate_writer_cache(dataset.uri());
    }
    let entry = if cache_enabled {
        get_or_create_writer_entry(dataset, code, what)?
    } else {
        create_uncached_writer_entry(dataset, code, what)?
    };
    let mut routed = Vec::with_capacity(ops.len());
    for (batch, delete) in ops {
        if batch.num_rows() == 0 {
            continue;
        }
        let batch = if delete {
            validate_delete_keys_batch(&entry, &batch, code, what)?;
            batch
        } else {
            conform_batch_to_entry_schema(&batch, &entry.arrow_schema, code, what)?
        };
        routed.push((route_batch(&entry, &batch, code, what)?, delete));
    }
    let mut artifacts = MemWalWriteArtifacts::default();
    let mut state = lock_state(&entry.state);
    let mut failed = None;
    for (groups, delete) in routed {
        match run_groups(&entry, &mut state, groups, delete, code, what) {
            Ok(ranges) => artifacts.ranges.extend(ranges),
            Err(err) => {
                failed = Some(err);
                break;
            }
        }
    }
    drop(state);
    if let Some(err) = failed {
        let shards: Vec<(String, Arc<ShardWriter>)> = {
            let mut state = lock_state(&entry.state);
            state.shards.drain().collect()
        };
        if entry.keep_open {
            let _ = remove_writer_cache_entry_if_same(&entry);
        }
        let _ = runtime::block_on(async {
            for (_, writer) in &shards {
                let _ = writer.abort().await;
            }
        });
        return Err(err);
    }
    if entry.keep_open {
        let touched: std::collections::HashSet<String> = artifacts
            .ranges
            .iter()
            .map(|(shard, _, _)| shard.clone())
            .collect();
        let shards: Vec<(String, Arc<ShardWriter>)> = {
            let state = lock_state(&entry.state);
            state
                .shards
                .iter()
                .filter(|(shard_id, _)| touched.contains(shard_id.as_str()))
                .map(|(shard_id, writer)| (shard_id.clone(), Arc::clone(writer)))
                .collect()
        };
        let generations = match flush_shards(&shards, code, what) {
            Ok(generations) => generations,
            Err(err) => {
                let _ = remove_writer_cache_entry_if_same(&entry);
                let _ = close_writer_entry_shards(&entry);
                return Err(err);
            }
        };
        match collect_flush_sstables(&entry, generations, &artifacts.ranges, code, what) {
            Ok(sstables) => artifacts.sstables.extend(sstables),
            Err(err) => {
                let _ = remove_writer_cache_entry_if_same(&entry);
                let _ = close_writer_entry_shards(&entry);
                return Err(err);
            }
        }
        return Ok(artifacts);
    }
    let shards: Vec<(String, Arc<ShardWriter>)> = {
        let mut state = lock_state(&entry.state);
        state.shards.drain().collect()
    };
    let generations = flush_shards(&shards, code, what)?;
    artifacts.sstables.extend(collect_flush_sstables(
        &entry,
        generations,
        &artifacts.ranges,
        code,
        what,
    )?);
    close_shards(shards, code, what)?;
    Ok(artifacts)
}

pub fn write_batches_to_mem_wal_deferred(
    dataset: Arc<Dataset>,
    batches: Vec<RecordBatch>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<MemWalWriteArtifacts> {
    run_mem_wal_ops(
        dataset,
        batches.into_iter().map(|batch| (batch, false)).collect(),
        code,
        what,
        true,
    )
}

#[cfg(test)]
pub fn write_batches_to_mem_wal(
    dataset: Arc<Dataset>,
    batches: Vec<RecordBatch>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<MemWalWriteArtifacts> {
    write_batches_to_mem_wal_deferred(dataset, batches, code, what)
}

pub fn write_batches_to_mem_wal_uncached(
    dataset: Arc<Dataset>,
    batches: Vec<RecordBatch>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<MemWalWriteArtifacts> {
    run_mem_wal_ops(
        dataset,
        batches.into_iter().map(|batch| (batch, false)).collect(),
        code,
        what,
        false,
    )
}

pub fn write_deletes_to_mem_wal(
    dataset: Arc<Dataset>,
    keys_batch: RecordBatch,
    code: ErrorCode,
    what: &str,
) -> FfiResult<MemWalWriteArtifacts> {
    run_mem_wal_ops(dataset, vec![(keys_batch, true)], code, what, false)
}
