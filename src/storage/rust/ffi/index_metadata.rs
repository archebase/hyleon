use std::collections::{BTreeMap, BTreeSet};
use std::ffi::{c_char, c_void, CString};
use std::ptr;

use lance::index::DatasetIndexExt;
use lance::Dataset;
use lance_table::format::IndexMetadata;
use roaring::RoaringBitmap;
use serde_json::{json, Value};

use crate::error::ErrorCode;
use crate::runtime;

use super::outcome;
use super::output::to_c_status;
use super::util::{
    dataset_error, dataset_handle, runtime_error, to_c_string_checked, write_out, FfiError,
    FfiResult, NullOut,
};

#[repr(C)]
pub struct LanceIndexMetadataRow {
    pub name: *const c_char,
    pub metadata_json: *const c_char,
    pub covered_fragments_json: *const c_char,
    pub uncovered_fragments_json: *const c_char,
    pub rows_indexed: i64,
    pub size_bytes: i64,
}

#[repr(C)]
pub struct LanceTableMetadataSnapshot {
    pub dataset_version: i64,
    pub fragments_json: *const c_char,
    pub indices: *mut LanceIndexMetadataRow,
    pub indices_len: usize,
}

#[derive(Clone, Debug)]
pub(super) struct FragmentInfo {
    pub id: u64,
    pub num_rows: Option<i64>,
    pub bytes: u64,
}

#[derive(Debug)]
struct OwnedIndexRow {
    name: String,
    metadata_json: String,
    covered_fragments_json: String,
    uncovered_fragments_json: String,
    rows_indexed: i64,
    size_bytes: i64,
}

struct OwnedSnapshot {
    dataset_version: i64,
    fragments_json: String,
    indices: Vec<OwnedIndexRow>,
}

struct CIndexRow {
    name: CString,
    metadata_json: CString,
    covered_fragments_json: CString,
    uncovered_fragments_json: CString,
    rows_indexed: i64,
    size_bytes: i64,
}

pub(super) fn current_fragments(dataset: &Dataset) -> Vec<FragmentInfo> {
    let mut fragments: Vec<FragmentInfo> = dataset
        .get_fragments()
        .iter()
        .map(|fragment| {
            let metadata = fragment.metadata();
            let mut bytes = 0u64;
            for file in &metadata.files {
                if let Some(size) = file.file_size_bytes.get() {
                    bytes = bytes.saturating_add(size.get());
                }
            }
            let num_rows = metadata
                .num_rows()
                .and_then(|rows| i64::try_from(rows).ok());
            FragmentInfo {
                id: metadata.id,
                num_rows,
                bytes,
            }
        })
        .collect();
    fragments.sort_by_key(|fragment| fragment.id);
    fragments
}

fn current_fragment_bitmap(fragments: &[FragmentInfo]) -> RoaringBitmap {
    let mut bitmap = RoaringBitmap::new();
    for fragment in fragments {
        if let Ok(id) = u32::try_from(fragment.id) {
            bitmap.insert(id);
        }
    }
    bitmap
}

pub(super) struct IndexCoverage {
    pub covered: Vec<u64>,
    pub uncovered: Vec<u64>,
    pub rows_indexed: u64,
    pub size_bytes: u64,
}

pub(super) fn index_coverage(
    segments: &[IndexMetadata],
    fragments: &[FragmentInfo],
) -> IndexCoverage {
    let current_bitmap = current_fragment_bitmap(fragments);
    let mut covered_bitmap = RoaringBitmap::new();
    let mut size_bytes = 0u64;
    for segment in segments {
        if let Some(effective) = segment.effective_fragment_bitmap(&current_bitmap) {
            covered_bitmap |= effective;
        }
        size_bytes = size_bytes.saturating_add(segment.total_size_bytes().unwrap_or(0));
    }
    let covered: Vec<u64> = covered_bitmap.iter().map(u64::from).collect();
    let covered_set: BTreeSet<u64> = covered.iter().copied().collect();
    let uncovered: Vec<u64> = fragments
        .iter()
        .map(|fragment| fragment.id)
        .filter(|id| !covered_set.contains(id))
        .collect();
    let rows_indexed = fragments
        .iter()
        .filter(|fragment| covered_set.contains(&fragment.id))
        .map(|fragment| {
            fragment
                .num_rows
                .and_then(|rows| u64::try_from(rows).ok())
                .unwrap_or(0)
        })
        .fold(0u64, u64::saturating_add);
    IndexCoverage {
        covered,
        uncovered,
        rows_indexed,
        size_bytes,
    }
}

fn saturating_i64(value: u64) -> i64 {
    i64::try_from(value).unwrap_or(i64::MAX)
}

fn base64_encode(bytes: &[u8]) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let first = chunk[0];
        let second = chunk.get(1).copied();
        let third = chunk.get(2).copied();
        out.push(char::from(ALPHABET[usize::from(first >> 2)]));
        out.push(char::from(
            ALPHABET[usize::from(((first & 0x03) << 4) | (second.unwrap_or(0) >> 4))],
        ));
        if let Some(second) = second {
            out.push(char::from(
                ALPHABET[usize::from(((second & 0x0f) << 2) | (third.unwrap_or(0) >> 6))],
            ));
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

fn segment_metadata_json(segment: &IndexMetadata, current_bitmap: &RoaringBitmap) -> Value {
    let fragment_ids: Vec<u64> = segment
        .effective_fragment_bitmap(current_bitmap)
        .map(|bitmap| bitmap.iter().map(u64::from).collect())
        .unwrap_or_default();
    let files = segment.files.as_ref().map_or(Value::Null, |files| {
        Value::Array(
            files
                .iter()
                .map(|file| {
                    json!({
                        "path": file.path,
                        "size_bytes": file.size_bytes,
                        "file_metadata_size_bytes": file.file_metadata_size_bytes.map(std::num::NonZero::get),
                    })
                })
                .collect(),
        )
    });
    let index_details = segment
        .index_details
        .as_ref()
        .map_or(Value::Null, |details| {
            json!({
                "type_url": details.type_url,
                "value": base64_encode(&details.value),
            })
        });
    json!({
        "uuid": segment.uuid.to_string(),
        "fields": segment.fields,
        "covering_fields": segment.covering_fields,
        "fragment_ids": fragment_ids,
        "index_details": index_details,
        "index_version": segment.index_version,
        "files": files,
        "dataset_version": segment.dataset_version,
        "clustering_id": segment.clustering_id,
        "metadata": segment.metadata,
    })
}

fn serialize<T: serde::Serialize>(value: &T, what: &str) -> FfiResult<String> {
    serde_json::to_string(value).map_err(|err| {
        FfiError::new(
            ErrorCode::DatasetDescribeIndices,
            format!("{what} serialize: {err}"),
        )
    })
}

async fn build_metadata_snapshot(dataset: &Dataset) -> FfiResult<OwnedSnapshot> {
    let fragments = current_fragments(dataset);
    let current_bitmap = current_fragment_bitmap(&fragments);
    let fragment_values: Vec<Value> = fragments
        .iter()
        .map(|fragment| {
            json!({
                "fragment_id": fragment.id,
                "num_rows": fragment.num_rows,
                "bytes": fragment.bytes,
            })
        })
        .collect();
    let fragments_json = serialize(&fragment_values, "fragments_json")?;

    let all_indices = dataset.load_indices().await.map_err(|err| {
        dataset_error(
            &err,
            ErrorCode::DatasetDescribeIndices,
            "dataset load_indices",
        )
    })?;
    let mut groups: BTreeMap<String, Vec<IndexMetadata>> = BTreeMap::new();
    for metadata in all_indices.iter() {
        groups
            .entry(metadata.name.clone())
            .or_default()
            .push(metadata.clone());
    }

    let mut indices = Vec::with_capacity(groups.len());
    for (name, segments) in groups {
        let coverage = index_coverage(&segments, &fragments);
        let segment_values: Vec<Value> = segments
            .iter()
            .map(|segment| segment_metadata_json(segment, &current_bitmap))
            .collect();
        let metadata_json = serialize(&json!({ "segments": segment_values }), "metadata_json")?;
        let covered_fragments_json = serialize(&coverage.covered, "covered_fragments_json")?;
        let uncovered_fragments_json = serialize(&coverage.uncovered, "uncovered_fragments_json")?;
        indices.push(OwnedIndexRow {
            name,
            metadata_json,
            covered_fragments_json,
            uncovered_fragments_json,
            rows_indexed: saturating_i64(coverage.rows_indexed),
            size_bytes: saturating_i64(coverage.size_bytes),
        });
    }

    Ok(OwnedSnapshot {
        dataset_version: saturating_i64(dataset.manifest.version),
        fragments_json,
        indices,
    })
}

fn into_c_snapshot(owned: OwnedSnapshot) -> FfiResult<LanceTableMetadataSnapshot> {
    let fragments_json = to_c_string_checked(&owned.fragments_json, "fragments_json")?;
    let mut c_rows = Vec::with_capacity(owned.indices.len());
    for row in owned.indices {
        c_rows.push(CIndexRow {
            name: to_c_string_checked(&row.name, "index name")?,
            metadata_json: to_c_string_checked(&row.metadata_json, "index metadata_json")?,
            covered_fragments_json: to_c_string_checked(
                &row.covered_fragments_json,
                "covered_fragments_json",
            )?,
            uncovered_fragments_json: to_c_string_checked(
                &row.uncovered_fragments_json,
                "uncovered_fragments_json",
            )?,
            rows_indexed: row.rows_indexed,
            size_bytes: row.size_bytes,
        });
    }
    let raw_rows: Vec<LanceIndexMetadataRow> = c_rows
        .into_iter()
        .map(|row| LanceIndexMetadataRow {
            name: row.name.into_raw(),
            metadata_json: row.metadata_json.into_raw(),
            covered_fragments_json: row.covered_fragments_json.into_raw(),
            uncovered_fragments_json: row.uncovered_fragments_json.into_raw(),
            rows_indexed: row.rows_indexed,
            size_bytes: row.size_bytes,
        })
        .collect();
    let (indices, indices_len) = if raw_rows.is_empty() {
        (ptr::null_mut(), 0)
    } else {
        let mut boxed = raw_rows.into_boxed_slice();
        let len = boxed.len();
        let pointer = boxed.as_mut_ptr();
        std::mem::forget(boxed);
        (pointer, len)
    };
    Ok(LanceTableMetadataSnapshot {
        dataset_version: owned.dataset_version,
        fragments_json: fragments_json.into_raw(),
        indices,
        indices_len,
    })
}

fn export_index_metadata_inner(dataset: *mut c_void) -> FfiResult<LanceTableMetadataSnapshot> {
    let handle = unsafe { dataset_handle(dataset)? };
    let dataset = handle.dataset_arc();
    let owned =
        runtime::block_on(build_metadata_snapshot(dataset.as_ref())).map_err(runtime_error)??;
    into_c_snapshot(owned)
}

unsafe fn drop_metadata_snapshot(snapshot: *mut LanceTableMetadataSnapshot) {
    if snapshot.is_null() {
        return;
    }
    let snapshot = unsafe { Box::from_raw(snapshot) };
    unsafe {
        if !snapshot.fragments_json.is_null() {
            let _ = CString::from_raw(snapshot.fragments_json.cast_mut());
        }
        if !snapshot.indices.is_null() && snapshot.indices_len > 0 {
            let slice = Box::from_raw(ptr::slice_from_raw_parts_mut(
                snapshot.indices,
                snapshot.indices_len,
            ));
            for row in &slice {
                if !row.name.is_null() {
                    let _ = CString::from_raw(row.name.cast_mut());
                }
                if !row.metadata_json.is_null() {
                    let _ = CString::from_raw(row.metadata_json.cast_mut());
                }
                if !row.covered_fragments_json.is_null() {
                    let _ = CString::from_raw(row.covered_fragments_json.cast_mut());
                }
                if !row.uncovered_fragments_json.is_null() {
                    let _ = CString::from_raw(row.uncovered_fragments_json.cast_mut());
                }
            }
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_export_index_metadata(
    dataset: *mut c_void,
    out_snapshot: *mut *mut LanceTableMetadataSnapshot,
) -> i32 {
    ffi_guard!({
        to_c_status(
            outcome::require_out(out_snapshot, "out_snapshot")
                .and_then(|()| export_index_metadata_inner(dataset))
                .and_then(|snapshot| {
                    let raw = Box::into_raw(Box::new(snapshot));
                    match write_out(out_snapshot, raw, "out_snapshot", NullOut::Accepts) {
                        Ok(()) => Ok(()),
                        Err(err) => {
                            unsafe { drop_metadata_snapshot(raw) };
                            Err(err)
                        }
                    }
                }),
        )
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_index_metadata_snapshot(
    snapshot: *mut LanceTableMetadataSnapshot,
) {
    ffi_guard!({
        unsafe {
            drop_metadata_snapshot(snapshot);
        }
    });
}

#[cfg(test)]
mod tests {
    use std::ffi::{CStr, CString};

    use serde_json::{json, Value};

    use super::super::index_lifecycle::lance_dataset_apply_index_change;
    use super::super::test_support::{
        close_dataset, take_string, write_numbered_rows_dataset,
        write_numbered_rows_dataset_with_files,
    };
    use super::*;
    use crate::error::{
        clear_last_error, lance_last_error_code, lance_last_error_message, ErrorCode,
    };

    fn apply_change(
        handle: *mut c_void,
        index_name: &str,
        column: Option<&str>,
        index_type: Option<&str>,
        params_json: Option<&str>,
        options_json: &str,
        fragments: Option<&[u64]>,
    ) -> Result<Value, (i32, String)> {
        let name = CString::new(index_name).unwrap();
        let column = column.map(|text| CString::new(text).unwrap());
        let index_type = index_type.map(|text| CString::new(text).unwrap());
        let params_json = params_json.map(|text| CString::new(text).unwrap());
        let options_json = CString::new(options_json).unwrap();
        let (fragment_ptr, fragment_len) = fragments.map_or((ptr::null(), 0), |ids| {
            (
                if ids.is_empty() {
                    std::ptr::NonNull::<u64>::dangling().as_ptr().cast_const()
                } else {
                    ids.as_ptr()
                },
                ids.len(),
            )
        });
        let column_ptr = column.as_ref().map_or(ptr::null(), |text| text.as_ptr());
        let type_ptr = index_type
            .as_ref()
            .map_or(ptr::null(), |text| text.as_ptr());
        let params_ptr = params_json
            .as_ref()
            .map_or(ptr::null(), |text| text.as_ptr());
        clear_last_error();
        let mut metrics: *mut c_char = ptr::null_mut();
        let rc = unsafe {
            lance_dataset_apply_index_change(
                handle,
                name.as_ptr(),
                column_ptr,
                type_ptr,
                params_ptr,
                options_json.as_ptr(),
                fragment_ptr,
                fragment_len,
                &raw mut metrics,
            )
        };
        if rc != 0 {
            assert!(metrics.is_null());
            let code = lance_last_error_code();
            let message = lance_last_error_message();
            let message = if message.is_null() {
                String::new()
            } else {
                take_string(message)
            };
            return Err((code, message));
        }
        let text = if metrics.is_null() {
            String::from("{}")
        } else {
            take_string(metrics)
        };
        Ok(serde_json::from_str(&text).unwrap())
    }

    fn read_c_string(ptr: *const c_char) -> String {
        assert!(!ptr.is_null());
        unsafe { CStr::from_ptr(ptr) }.to_str().unwrap().to_string()
    }

    #[allow(clippy::cognitive_complexity)]
    #[test]
    fn exports_fragment_and_index_metadata_for_partial_coverage() {
        let (dir, handle) =
            write_numbered_rows_dataset_with_files("hyleon-ffi-index-metadata-export", 6, 2, false);
        let metrics = apply_change(
            handle,
            "id_idx",
            Some("id"),
            Some("BTREE"),
            None,
            r#"{"mode":"append"}"#,
            Some(&[0, 1]),
        )
        .unwrap();
        assert_eq!(metrics["created"].as_bool(), Some(true));

        let mut snapshot: *mut LanceTableMetadataSnapshot = ptr::null_mut();
        let rc = unsafe { lance_dataset_export_index_metadata(handle, &raw mut snapshot) };
        assert_eq!(rc, 0);
        assert!(!snapshot.is_null());
        let snapshot_ref = unsafe { &*snapshot };
        assert_eq!(
            snapshot_ref.dataset_version,
            i64::try_from(metrics["dataset_version_after"].as_u64().unwrap()).unwrap()
        );

        let fragments: Value =
            serde_json::from_str(&read_c_string(snapshot_ref.fragments_json)).unwrap();
        let fragments = fragments.as_array().unwrap();
        assert_eq!(fragments.len(), 3);
        for (index, fragment) in fragments.iter().enumerate() {
            assert_eq!(fragment["fragment_id"].as_u64(), Some(index as u64));
            assert_eq!(fragment["num_rows"].as_u64(), Some(2));
            assert!(fragment["bytes"].as_u64().unwrap() > 0);
        }

        assert_eq!(snapshot_ref.indices_len, 1);
        let row = unsafe { &*snapshot_ref.indices };
        assert_eq!(read_c_string(row.name), "id_idx");
        let metadata: Value = serde_json::from_str(&read_c_string(row.metadata_json)).unwrap();
        let segments = metadata["segments"].as_array().unwrap();
        assert_eq!(segments.len(), 1);
        let segment = &segments[0];
        assert_eq!(segment["uuid"].as_str().unwrap().len(), 36);
        assert_eq!(segment["fields"].as_array().unwrap().len(), 1);
        assert!(segment["index_details"]["type_url"]
            .as_str()
            .unwrap()
            .contains("BTree"));
        assert!(segment["index_details"]["value"].is_string());
        assert!(segment["index_version"].is_number());
        assert_eq!(segment["fragment_ids"], json!([0, 1]));
        assert!(segment["files"]
            .as_array()
            .unwrap()
            .iter()
            .all(|file| file["size_bytes"].as_u64().is_some()));
        assert!(segment["metadata"].is_object());
        assert!(segment.get("clustering_id").is_some());
        assert!(
            segment["dataset_version"].as_u64().unwrap()
                <= metrics["dataset_version_after"].as_u64().unwrap()
        );
        let covered: Value =
            serde_json::from_str(&read_c_string(row.covered_fragments_json)).unwrap();
        assert_eq!(covered, json!([0, 1]));
        let uncovered: Value =
            serde_json::from_str(&read_c_string(row.uncovered_fragments_json)).unwrap();
        assert_eq!(uncovered, json!([2]));
        assert_eq!(row.rows_indexed, 4);
        let total_size: u64 = segment["files"]
            .as_array()
            .unwrap()
            .iter()
            .map(|file| file["size_bytes"].as_u64().unwrap())
            .sum();
        assert!(total_size > 0);
        assert_eq!(row.size_bytes, i64::try_from(total_size).unwrap());

        unsafe { lance_free_index_metadata_snapshot(snapshot) };
        unsafe { lance_free_index_metadata_snapshot(ptr::null_mut()) };
        close_dataset(handle, &dir);
    }

    #[test]
    fn exports_empty_index_list_and_rejects_null_arguments() {
        let (dir, handle) =
            write_numbered_rows_dataset("hyleon-ffi-index-metadata-empty", 2, false);
        let mut snapshot: *mut LanceTableMetadataSnapshot = ptr::null_mut();
        let rc = unsafe { lance_dataset_export_index_metadata(handle, &raw mut snapshot) };
        assert_eq!(rc, 0);
        assert!(!snapshot.is_null());
        let snapshot_ref = unsafe { &*snapshot };
        assert_eq!(snapshot_ref.indices_len, 0);
        assert!(snapshot_ref.indices.is_null());
        let fragments: Value =
            serde_json::from_str(&read_c_string(snapshot_ref.fragments_json)).unwrap();
        assert_eq!(fragments.as_array().unwrap().len(), 1);
        unsafe { lance_free_index_metadata_snapshot(snapshot) };

        clear_last_error();
        let rc = unsafe { lance_dataset_export_index_metadata(handle, ptr::null_mut()) };
        assert_eq!(rc, -1);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);

        clear_last_error();
        let mut snapshot: *mut LanceTableMetadataSnapshot = ptr::null_mut();
        let rc = unsafe { lance_dataset_export_index_metadata(ptr::null_mut(), &raw mut snapshot) };
        assert_eq!(rc, -1);
        assert!(snapshot.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        close_dataset(handle, &dir);
    }
}
