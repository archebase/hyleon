use std::collections::HashMap;
use std::ffi::{c_char, c_void};

use lance::dataset::ProjectionRequest;
use lance_core::utils::address::RowAddress;

use crate::error::ErrorCode;

use super::output::to_c_handle;
use super::types::StreamHandle;
use super::util::{
    block_on_result, canonicalize_lance_field_paths, narrow_fragment_id, optional_cstr_array,
    slice_from_ptr, FfiError, FfiResult,
};

#[no_mangle]
pub unsafe extern "C" fn lance_create_dataset_take_stream(
    dataset: *mut c_void,
    row_ids: *const u64,
    row_ids_len: usize,
    columns: *const *const c_char,
    columns_len: usize,
    ignore_unaddressable_row_ids: bool,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_dataset_take_stream_inner(
            dataset,
            row_ids,
            row_ids_len,
            columns,
            columns_len,
            ignore_unaddressable_row_ids,
        ))
    })
}

#[allow(
    clippy::too_many_lines,
    reason = "one FFI entry point that validates the row-id buffer, resolves every address against \
              the open dataset and reports the per-row failures; the steps share the same \
              partially-built state, so extracting them would mean threading it through"
)]
fn create_dataset_take_stream_inner(
    dataset: *mut c_void,
    row_ids: *const u64,
    row_ids_len: usize,
    columns: *const *const c_char,
    columns_len: usize,
    ignore_unaddressable_row_ids: bool,
) -> FfiResult<StreamHandle> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };

    let row_ids = if row_ids_len == 0 {
        &[][..]
    } else {
        unsafe { slice_from_ptr(row_ids, row_ids_len, "row_ids")? }
    };
    let row_ids_filtered;
    let row_ids = if row_ids.is_empty() {
        row_ids
    } else if handle.dataset.manifest.uses_stable_row_ids() {
        let next_row_id = handle.dataset.manifest.next_row_id;
        if row_ids.iter().all(|id| *id < next_row_id) {
            row_ids
        } else if ignore_unaddressable_row_ids {
            row_ids_filtered = row_ids
                .iter()
                .copied()
                .filter(|id| *id < next_row_id)
                .collect::<Vec<_>>();
            row_ids_filtered.as_slice()
        } else {
            let row_id = row_ids
                .iter()
                .copied()
                .find(|id| *id >= next_row_id)
                .unwrap_or(row_ids[0]);
            return Err(FfiError::new(
                ErrorCode::DatasetTake,
                format!(
                    "dataset take: stable row id {row_id} is not below next_row_id {next_row_id}"
                ),
            ));
        }
    } else {
        let mut fragment_rows = HashMap::with_capacity(handle.dataset.manifest.fragments.len());
        for fragment in handle.dataset.manifest.fragments.iter() {
            let Some(fragment_id) = narrow_fragment_id(fragment.id) else {
                continue;
            };
            let rows = fragment
                .physical_rows
                .or_else(|| fragment.num_rows())
                .map(|rows| rows as u64);
            fragment_rows.insert(fragment_id, rows);
        }
        let addresses_a_row = |row_id: u64| -> bool {
            let address = RowAddress::new_from_u64(row_id);
            match fragment_rows.get(&address.fragment_id()) {
                Some(Some(rows)) => u64::from(address.row_offset()) < *rows,
                Some(None) => true,
                None => false,
            }
        };
        if row_ids.iter().all(|id| addresses_a_row(*id)) {
            row_ids
        } else if ignore_unaddressable_row_ids {
            row_ids_filtered = row_ids
                .iter()
                .copied()
                .filter(|id| addresses_a_row(*id))
                .collect::<Vec<_>>();
            row_ids_filtered.as_slice()
        } else {
            let row_id = row_ids
                .iter()
                .copied()
                .find(|id| !addresses_a_row(*id))
                .unwrap_or(row_ids[0]);
            let address = RowAddress::new_from_u64(row_id);
            let fragment_id = address.fragment_id();
            let row_offset = u64::from(address.row_offset());
            return Err(match fragment_rows.get(&fragment_id) {
                Some(Some(physical_rows)) => FfiError::new(
                    ErrorCode::DatasetTake,
                    format!(
                        "dataset take: row id {row_id} row offset {row_offset} is not below fragment {fragment_id} physical row count {physical_rows}"
                    ),
                ),
                _ => FfiError::new(
                    ErrorCode::DatasetTake,
                    format!(
                        "dataset take: row id {row_id} addresses fragment {fragment_id}, which is not in the dataset manifest"
                    ),
                ),
            });
        }
    };

    let projection_cols = unsafe { optional_cstr_array(columns, columns_len, "columns")? };
    let projection = if projection_cols.is_empty() {
        ProjectionRequest::from_schema(handle.dataset.schema().clone())
    } else {
        let projection_cols =
            canonicalize_lance_field_paths(handle.dataset.schema(), &projection_cols, "column")?;
        ProjectionRequest::from_columns(projection_cols, handle.dataset.schema())
    };

    let batch = block_on_result(
        handle.dataset.take_rows(row_ids, projection),
        ErrorCode::DatasetTake,
        "dataset take_rows",
    )?;

    if !ignore_unaddressable_row_ids && batch.num_rows() != row_ids.len() {
        return Err(FfiError::new(
            ErrorCode::DatasetTake,
            format!(
                "dataset take: requested {} row ids but take_rows returned {} rows; the missing row ids were deleted or are no longer addressable",
                row_ids.len(),
                batch.num_rows()
            ),
        ));
    }

    Ok(StreamHandle::Batches(vec![batch].into_iter()))
}

#[cfg(test)]
mod tests {
    use std::ffi::CString;
    use std::ptr;
    use std::sync::Arc;

    use arrow_array::Array;
    use arrow_array::{Int64Array, RecordBatch, StringArray};

    use crate::constants::ROW_ID_COLUMN;
    use crate::error::{lance_free_string, lance_last_error_code, lance_last_error_message};

    use super::super::arrow_export::lance_free_batch;
    use super::super::stream::{lance_close_stream, lance_stream_next};
    use super::super::test_support::{
        close_dataset, write_deleted_row_dataset, write_id_tag_dataset,
    };
    use super::super::types::DatasetHandle;
    use super::*;

    fn write_dataset(prefix: &str, stable_row_ids: bool) -> (std::path::PathBuf, *mut c_void) {
        write_id_tag_dataset(
            prefix,
            &[10, 11, 12, 13],
            &["a", "b", "c", "d"],
            stable_row_ids,
        )
    }

    fn write_dataset_with_deleted_row(
        prefix: &str,
        stable_row_ids: bool,
        predicate: &str,
    ) -> (std::path::PathBuf, *mut c_void) {
        write_deleted_row_dataset(
            prefix,
            &[10, 11, 12, 13],
            &["a", "b", "c", "d"],
            stable_row_ids,
            predicate,
        )
    }

    fn set_first_fragment_id_beyond_u32(dataset: *mut c_void) {
        let handle = unsafe { &mut *dataset.cast::<DatasetHandle>() };
        let mut manifest = (*handle.dataset.manifest).clone();
        let mut fragments = (*manifest.fragments).clone();
        fragments[0].id = u64::from(u32::MAX) + 1;
        manifest.fragments = Arc::new(fragments);
        let mut changed = (*handle.dataset).clone();
        changed.manifest = Arc::new(manifest);
        handle.refresh(changed);
    }

    fn take_stream(
        dataset: *mut c_void,
        row_ids: &[u64],
        columns: &[&str],
        ignore_unaddressable_row_ids: bool,
    ) -> *mut c_void {
        let columns = columns
            .iter()
            .map(|name| CString::new(*name).unwrap())
            .collect::<Vec<_>>();
        let column_ptrs = columns
            .iter()
            .map(|name| name.as_ptr())
            .collect::<Vec<*const c_char>>();
        let columns_ptr = if column_ptrs.is_empty() {
            ptr::null()
        } else {
            column_ptrs.as_ptr()
        };
        unsafe {
            lance_create_dataset_take_stream(
                dataset,
                row_ids.as_ptr(),
                row_ids.len(),
                columns_ptr,
                column_ptrs.len(),
                ignore_unaddressable_row_ids,
            )
        }
    }

    fn drain_stream(stream: *mut c_void) -> Vec<RecordBatch> {
        let mut batches = Vec::new();
        loop {
            let mut batch: *mut c_void = ptr::null_mut();
            let rc = unsafe { lance_stream_next(stream, &raw mut batch) };
            assert!(rc >= 0, "stream next failed with {rc}");
            if rc == 1 {
                break;
            }
            assert!(!batch.is_null());
            batches.push(unsafe { (*(batch as *const RecordBatch)).clone() });
            unsafe { lance_free_batch(batch) };
        }
        batches
    }

    fn take_error(dataset: *mut c_void, row_ids: &[u64]) -> String {
        let stream = take_stream(dataset, row_ids, &[], false);
        assert!(stream.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::DatasetTake as i32);
        let message = lance_last_error_message();
        assert!(!message.is_null());
        let text = unsafe { std::ffi::CStr::from_ptr(message) }
            .to_string_lossy()
            .into_owned();
        unsafe { lance_free_string(message) };
        text
    }

    #[test]
    fn valid_row_ids_return_the_requested_rows_in_the_requested_order() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-valid", false);
        let requested = [2u64, 0, 3, 1];

        let stream = take_stream(dataset, &requested, &["id"], false);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        let batch = &batches[0];
        assert_eq!(batch.num_rows(), requested.len());
        assert_eq!(batch.num_columns(), 1);
        let ids = batch
            .column(0)
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        assert_eq!(
            ids.values().iter().copied().collect::<Vec<_>>(),
            vec![12, 10, 13, 11]
        );
    }

    #[test]
    fn take_stream_projects_the_row_id_beside_a_dataset_column() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-row-id", false);
        let requested = [2u64, 0, 3, 1];

        let stream = take_stream(dataset, &requested, &["id", ROW_ID_COLUMN], false);
        assert!(
            !stream.is_null(),
            "take stream was not created: {}",
            unsafe { std::ffi::CStr::from_ptr(lance_last_error_message()) }.to_string_lossy()
        );
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        let batch = &batches[0];
        assert_eq!(batch.num_rows(), requested.len());
        assert_eq!(batch.num_columns(), 2);
        assert_eq!(batch.schema().field(0).name().as_str(), "id");
        assert_eq!(batch.schema().field(1).name().as_str(), ROW_ID_COLUMN);
        assert_eq!(batch.column(1).null_count(), 0);
    }

    #[test]
    fn non_stable_dataset_rejects_unaddressable_row_ids() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-address", false);
        let (fragment_id, physical_rows) = {
            let handle = unsafe { &*(dataset as *const DatasetHandle) };
            let fragment = &handle.dataset.manifest.fragments[0];
            let physical_rows = fragment
                .physical_rows
                .or_else(|| fragment.num_rows())
                .unwrap() as u64;
            (
                narrow_fragment_id(fragment.id).expect("fragment id fits in u32"),
                physical_rows,
            )
        };

        let missing_fragment_id = fragment_id + 4242;
        let missing_fragment_id_raw = u64::from(RowAddress::new_from_parts(missing_fragment_id, 0));
        let message = take_error(dataset, &[missing_fragment_id_raw]);
        assert!(message.contains(&format!("row id {missing_fragment_id_raw}")));
        assert!(message.contains(&format!("fragment {missing_fragment_id}")));

        let physical_rows_u32 = u32::try_from(physical_rows).expect("fragment rows fit in u32");
        let beyond_rows = u64::from(RowAddress::new_from_parts(
            fragment_id,
            physical_rows_u32 + 1,
        ));
        let message = take_error(dataset, &[beyond_rows]);
        assert!(message.contains(&format!("row id {beyond_rows}")));
        assert!(message.contains(&format!("row offset {}", physical_rows + 1)));
        assert!(message.contains(&format!("physical row count {physical_rows}")));

        let first_row = u64::from(RowAddress::new_from_parts(fragment_id, 0));
        let stream = take_stream(dataset, &[first_row], &[], false);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 1);
    }

    #[test]
    fn stable_dataset_rejects_row_ids_at_or_beyond_next_row_id() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-stable", true);
        let next_row_id = {
            let handle = unsafe { &*(dataset as *const DatasetHandle) };
            assert!(handle.dataset.manifest.uses_stable_row_ids());
            handle.dataset.manifest.next_row_id
        };

        let stream = take_stream(dataset, &[1u64, 0], &["tag"], false);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);
        unsafe { lance_close_stream(stream) };
        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 2);
        let tags = batches[0]
            .column(0)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        assert_eq!(tags.value(0), "b");
        assert_eq!(tags.value(1), "a");

        let message = take_error(dataset, &[next_row_id]);
        assert!(message.contains(&format!("stable row id {next_row_id}")));
        assert!(message.contains(&format!("next_row_id {next_row_id}")));

        close_dataset(dataset, &dir);
    }

    #[test]
    fn empty_row_ids_return_a_stream_with_one_empty_batch() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-empty", false);

        let stream = take_stream(dataset, &[], &[], false);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 0);
        assert_eq!(batches[0].num_columns(), 2);
    }

    #[test]
    fn non_stable_filter_take_drops_unaddressable_row_ids() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-filter-address", false);
        let (fragment_id, physical_rows) = {
            let handle = unsafe { &*(dataset as *const DatasetHandle) };
            let fragment = &handle.dataset.manifest.fragments[0];
            let physical_rows = fragment
                .physical_rows
                .or_else(|| fragment.num_rows())
                .unwrap() as u64;
            (
                narrow_fragment_id(fragment.id).expect("fragment id fits in u32"),
                physical_rows,
            )
        };

        let physical_rows_u32 = u32::try_from(physical_rows).expect("fragment rows fit in u32");
        let first_row = u64::from(RowAddress::new_from_parts(fragment_id, 0));
        let last_row = u64::from(RowAddress::new_from_parts(
            fragment_id,
            physical_rows_u32 - 1,
        ));
        let beyond_rows = u64::from(RowAddress::new_from_parts(
            fragment_id,
            physical_rows_u32 + 1,
        ));
        let missing_fragment = u64::from(RowAddress::new_from_parts(fragment_id + 4242, 0));

        let stream = take_stream(
            dataset,
            &[first_row, beyond_rows, missing_fragment, last_row],
            &["id"],
            true,
        );
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        let ids = batches[0]
            .column(0)
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        assert_eq!(
            ids.values().iter().copied().collect::<Vec<_>>(),
            vec![10, 13]
        );
    }

    #[test]
    fn stable_filter_take_drops_row_ids_at_or_beyond_next_row_id() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-filter-stable", true);
        let next_row_id = {
            let handle = unsafe { &*(dataset as *const DatasetHandle) };
            assert!(handle.dataset.manifest.uses_stable_row_ids());
            handle.dataset.manifest.next_row_id
        };

        let stream = take_stream(dataset, &[1u64, next_row_id, 0], &["tag"], true);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 2);
        let tags = batches[0]
            .column(0)
            .as_any()
            .downcast_ref::<StringArray>()
            .unwrap();
        assert_eq!(tags.value(0), "b");
        assert_eq!(tags.value(1), "a");
    }

    #[test]
    fn stable_take_reports_deleted_row_ids_that_resolve_to_a_short_batch() {
        let (dir, dataset) =
            write_dataset_with_deleted_row("hyleon-ffi-take-deleted-stable", true, "id = 11");

        let message = take_error(dataset, &[0u64, 1, 2]);
        assert!(message.contains("requested 3"), "{message}");
        assert!(message.contains("returned 2"), "{message}");

        let stream = take_stream(dataset, &[0u64, 1, 2], &["id"], true);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 2);
        let ids = batches[0]
            .column(0)
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        assert_eq!(
            ids.values().iter().copied().collect::<Vec<_>>(),
            vec![10, 12]
        );
    }

    #[test]
    fn address_take_reports_deleted_rows_that_resolve_to_a_short_batch() {
        let (dir, dataset) =
            write_dataset_with_deleted_row("hyleon-ffi-take-deleted-address", false, "id = 11");
        let fragment_id = {
            let handle = unsafe { &*(dataset as *const DatasetHandle) };
            narrow_fragment_id(handle.dataset.manifest.fragments[0].id)
                .expect("fragment id fits in u32")
        };
        let addresses = [
            u64::from(RowAddress::new_from_parts(fragment_id, 0)),
            u64::from(RowAddress::new_from_parts(fragment_id, 1)),
            u64::from(RowAddress::new_from_parts(fragment_id, 2)),
        ];

        let message = take_error(dataset, &addresses);
        assert!(message.contains("requested 3"), "{message}");
        assert!(message.contains("returned 2"), "{message}");

        let stream = take_stream(dataset, &addresses, &["id"], true);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);

        unsafe {
            lance_close_stream(stream);
            close_dataset(dataset, &dir);
        }

        assert_eq!(batches.len(), 1);
        assert_eq!(batches[0].num_rows(), 2);
        let ids = batches[0]
            .column(0)
            .as_any()
            .downcast_ref::<Int64Array>()
            .unwrap();
        assert_eq!(
            ids.values().iter().copied().collect::<Vec<_>>(),
            vec![10, 12]
        );
    }

    #[test]
    fn stable_take_reports_rows_deleted_in_the_middle_of_the_request() {
        let (dir, dataset) =
            write_dataset_with_deleted_row("hyleon-ffi-take-deleted-count", true, "id = 10");

        let message = take_error(dataset, &[0u64]);
        assert!(message.contains("requested 1"), "{message}");
        assert!(message.contains("returned 0"), "{message}");

        close_dataset(dataset, &dir);
    }

    #[test]
    fn non_stable_take_treats_a_fragment_id_beyond_u32_as_unaddressable() {
        let (dir, dataset) = write_dataset("hyleon-ffi-take-oversized-fragment-id", false);
        set_first_fragment_id_beyond_u32(dataset);

        let first_row = u64::from(RowAddress::new_from_parts(0, 0));
        let message = take_error(dataset, &[first_row]);
        assert!(
            message.contains("which is not in the dataset manifest"),
            "{message}"
        );

        let stream = take_stream(dataset, &[first_row], &[], true);
        assert!(!stream.is_null());
        let batches = drain_stream(stream);
        unsafe { lance_close_stream(stream) };

        assert!(batches.iter().all(|batch| batch.num_rows() == 0));
        close_dataset(dataset, &dir);
    }
}
