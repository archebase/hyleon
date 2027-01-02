use std::ffi::{c_char, c_void};
use std::ptr;

use crate::constants::ROW_ID_COLUMN;
use crate::error::ErrorCode;
use crate::scanner::{LanceStream, LanceTakeStream};

use super::mem_wal_read::try_create_stream;
use super::output::{to_c_handle, to_c_owned_string};
use super::types::StreamHandle;
use super::util::{
    block_on_result, canonicalize_lance_field_paths, optional_cstr_array, optional_struct_in,
    parse_optional_filter_ir, scan_window, to_c_string_checked, u64_to_usize, FfiError, FfiResult,
};

use lance::dataset::scanner::Scanner;
use lance::dataset::ProjectionRequest;
use rand::rngs::StdRng;
use rand::seq::index::sample;
use rand::SeedableRng;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ScanReadahead {
    pub fragment: i64,
    pub batch: i64,
}

impl ScanReadahead {
    const unsafe fn read(ptr: *const Self) -> Self {
        Self {
            fragment: unsafe { ptr::addr_of!((*ptr).fragment).read() },
            batch: unsafe { ptr::addr_of!((*ptr).batch).read() },
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DatasetScanOptions {
    pub limit: i64,
    pub offset: i64,
    pub readahead: ScanReadahead,
}

impl DatasetScanOptions {
    const unsafe fn read(ptr: *const Self) -> Self {
        Self {
            limit: unsafe { ptr::addr_of!((*ptr).limit).read() },
            offset: unsafe { ptr::addr_of!((*ptr).offset).read() },
            readahead: unsafe { ScanReadahead::read(ptr::addr_of!((*ptr).readahead)) },
        }
    }
}

const NO_READAHEAD: ScanReadahead = ScanReadahead {
    fragment: -1,
    batch: -1,
};

fn validate_readahead(value: i64, field: &str, entry: &str, code: ErrorCode) -> FfiResult<()> {
    if value < -1 {
        return Err(FfiError::new(
            code,
            format!("{entry}: {field} must be >= -1, got {value}"),
        ));
    }
    Ok(())
}

unsafe fn readahead_options(
    options: *const ScanReadahead,
    entry: &str,
    code: ErrorCode,
) -> FfiResult<ScanReadahead> {
    let readahead = unsafe {
        optional_struct_in(options, "readahead options", |ptr| ScanReadahead::read(ptr))
    }?
    .unwrap_or(NO_READAHEAD);
    validate_readahead(readahead.fragment, "readahead.fragment", entry, code)?;
    validate_readahead(readahead.batch, "readahead.batch", entry, code)?;
    Ok(readahead)
}

unsafe fn dataset_scan_options(
    options: *const DatasetScanOptions,
) -> FfiResult<DatasetScanOptions> {
    let Some(options) = (unsafe {
        optional_struct_in(options, "dataset scan options", |ptr| {
            DatasetScanOptions::read(ptr)
        })
    })?
    else {
        return Ok(DatasetScanOptions {
            limit: -1,
            offset: 0,
            readahead: NO_READAHEAD,
        });
    };
    let readahead = unsafe {
        readahead_options(
            &raw const options.readahead,
            "lance_create_dataset_stream_ir",
            ErrorCode::DatasetScan,
        )?
    };
    Ok(DatasetScanOptions {
        limit: options.limit,
        offset: options.offset,
        readahead,
    })
}

#[allow(
    clippy::cast_sign_loss,
    clippy::cast_possible_truncation,
    reason = "readahead_options already rejects anything below -1, so both casts only ever see \
              non-negative values; the documented contract is `>= -1` and widening it would reject \
              inputs the FFI accepts today"
)]
fn apply_readahead(scan: &mut Scanner, readahead: ScanReadahead) {
    if readahead.fragment >= 0 {
        scan.fragment_readahead(readahead.fragment as usize);
    }
    if readahead.batch >= 0 {
        scan.batch_readahead(readahead.batch as usize);
    }
}

fn assemble_scan(
    scan: &mut Scanner,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    code: ErrorCode,
    entry: &str,
) -> FfiResult<()> {
    let projection = unsafe { optional_cstr_array(columns, columns_len, "columns")? };
    if !projection.is_empty() {
        if projection.iter().any(|c| c == ROW_ID_COLUMN) {
            scan.with_row_id();
        }
        scan.project(&projection)
            .map_err(|err| FfiError::new(code, format!("{entry}: project: {err}")))?;
    }

    let filter = unsafe { parse_optional_filter_ir(filter_ir, filter_ir_len, code, "filter_ir") }
        .map_err(|err| err.into_outer(code, entry))?;
    if let Some(filter) = filter {
        scan.filter_expr(filter);
    }

    scan.scan_in_order(false);
    Ok(())
}

fn apply_scan_limit(scan: &mut Scanner, limit: i64, offset: i64, code: ErrorCode) -> FfiResult<()> {
    let (limit_opt, offset) = scan_window(limit, offset, code)?;
    if limit_opt.is_some() || offset != 0 {
        let offset_opt = if offset == 0 { None } else { Some(offset) };
        scan.limit(limit_opt, offset_opt)
            .map_err(|err| FfiError::new(code, format!("dataset scan limit: {err}")))?;
    }
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_fragment_stream_ir(
    dataset: *mut c_void,
    fragment_id: u64,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    readahead: *const ScanReadahead,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(
            unsafe {
                readahead_options(
                    readahead,
                    "lance_create_fragment_stream_ir",
                    ErrorCode::FragmentScan,
                )
            }
            .and_then(|readahead| {
                create_fragment_stream_ir_inner(
                    dataset,
                    fragment_id,
                    columns,
                    columns_len,
                    filter_ir,
                    filter_ir_len,
                    readahead,
                )
            }),
        )
    })
}

fn create_fragment_stream_ir_inner(
    dataset: *mut c_void,
    fragment_id: u64,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    readahead: ScanReadahead,
) -> FfiResult<StreamHandle> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let fragment_id_usize = u64_to_usize(fragment_id, "fragment_id")?;

    let fragment = handle
        .dataset
        .get_fragment(fragment_id_usize)
        .ok_or_else(|| {
            FfiError::new(
                ErrorCode::FragmentScan,
                format!("fragment not found: {fragment_id}"),
            )
        })?;

    let mut scan = fragment.scan();
    assemble_scan(
        &mut scan,
        columns,
        columns_len,
        filter_ir,
        filter_ir_len,
        ErrorCode::FragmentScan,
        "lance_create_fragment_stream_ir",
    )?;
    apply_readahead(&mut scan, readahead);

    let stream = LanceStream::from_scanner(scan)
        .map_err(|err| FfiError::new(ErrorCode::StreamCreate, format!("stream create: {err}")))?;
    Ok(StreamHandle::Lance(stream))
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_dataset_stream_ir(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    options: *const DatasetScanOptions,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(
            unsafe { dataset_scan_options(options) }.and_then(|options| {
                create_dataset_stream_ir_inner(
                    dataset,
                    columns,
                    columns_len,
                    filter_ir,
                    filter_ir_len,
                    options,
                )
            }),
        )
    })
}

fn create_dataset_stream_ir_inner(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    options: DatasetScanOptions,
) -> FfiResult<StreamHandle> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let input = ((columns, columns_len), (filter_ir, filter_ir_len));
    if let Some(stream) = try_create_stream(handle, input, &options)? {
        return Ok(stream);
    }
    let mut scan = handle.dataset().scan();
    assemble_scan(
        &mut scan,
        columns,
        columns_len,
        filter_ir,
        filter_ir_len,
        ErrorCode::DatasetScan,
        "lance_create_dataset_stream_ir",
    )?;
    let code = ErrorCode::DatasetScan;
    apply_scan_limit(&mut scan, options.limit, options.offset, code)?;
    apply_readahead(&mut scan, options.readahead);

    let stream = LanceStream::from_scanner(scan)
        .map_err(|err| FfiError::new(ErrorCode::StreamCreate, format!("stream create: {err}")))?;
    Ok(StreamHandle::Lance(stream))
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_dataset_sample_stream_ir(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    sample_percentage: f64,
    seed: i64,
    repeatable: u8,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_dataset_sample_stream_ir_inner(
            dataset,
            columns,
            columns_len,
            sample_percentage,
            seed,
            repeatable,
        ))
    })
}

#[allow(
    clippy::cast_precision_loss,
    clippy::cast_possible_truncation,
    clippy::cast_sign_loss,
    reason = "pct is clamped to 0.0..=1.0 so the product is a non-negative value no larger than \
              total_rows, which never saturates f64; rounding exactly as the shipped sampler does \
              keeps the selected row set bit-identical to it"
)]
fn create_dataset_sample_stream_ir_inner(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    sample_percentage: f64,
    seed: i64,
    _repeatable: u8,
) -> FfiResult<StreamHandle> {
    const DEFAULT_TAKE_BATCH_SIZE: usize = 8192;

    if !sample_percentage.is_finite() {
        return Err(FfiError::new(
            ErrorCode::DatasetScan,
            "sample_percentage must be finite".to_string(),
        ));
    }

    let handle = unsafe { super::util::dataset_handle(dataset)? };

    let total_rows = block_on_result(
        handle.dataset().count_rows(None),
        ErrorCode::DatasetScan,
        "dataset count_rows",
    )?;

    let pct = (sample_percentage / 100.0).clamp(0.0, 1.0);
    let target = ((total_rows as f64) * pct).floor() as usize;

    if target == 0 {
        return Ok(StreamHandle::Batches(Vec::new().into_iter()));
    }

    if target == total_rows {
        let mut scan = handle.dataset().scan();
        assemble_scan(
            &mut scan,
            columns,
            columns_len,
            ptr::null(),
            0,
            ErrorCode::DatasetScan,
            "lance_create_dataset_sample_stream_ir",
        )?;
        let stream = LanceStream::from_scanner(scan).map_err(|err| {
            FfiError::new(ErrorCode::StreamCreate, format!("stream create: {err}"))
        })?;
        return Ok(StreamHandle::Lance(stream));
    }

    let dataset_schema = handle.dataset().schema();
    let projection = unsafe { optional_cstr_array(columns, columns_len, "columns")? };
    let projection = if projection.is_empty() {
        ProjectionRequest::from_schema(dataset_schema.clone())
    } else {
        let projection = canonicalize_lance_field_paths(dataset_schema, &projection, "column")?;
        ProjectionRequest::from_columns(projection, dataset_schema)
    };

    let mut rng = if seed >= 0 {
        StdRng::seed_from_u64(u64::from_ne_bytes(seed.to_ne_bytes()))
    } else {
        StdRng::from_entropy()
    };
    let row_indices: Vec<u64> = sample(&mut rng, total_rows, target)
        .into_vec()
        .into_iter()
        .map(|v| v as u64)
        .collect();

    let stream = LanceTakeStream::try_new(
        handle.dataset_arc(),
        projection,
        row_indices,
        DEFAULT_TAKE_BATCH_SIZE,
    )
    .map_err(|err| FfiError::new(ErrorCode::StreamCreate, format!("stream create: {err}")))?;
    Ok(StreamHandle::Take(stream))
}

#[no_mangle]
pub unsafe extern "C" fn lance_explain_dataset_scan_ir(
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    limit: i64,
    offset: i64,
    verbose: u8,
) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            explain_dataset_scan_ir_inner(ExplainDatasetScanIrArgs {
                dataset,
                columns,
                columns_len,
                filter_ir,
                filter_ir_len,
                limit,
                offset,
                verbose,
            })
            .and_then(|text| to_c_string_checked(&text, "lance_explain_dataset_scan_ir plan")),
        )
    })
}

struct ExplainDatasetScanIrArgs {
    dataset: *mut c_void,
    columns: *const *const c_char,
    columns_len: usize,
    filter_ir: *const u8,
    filter_ir_len: usize,
    limit: i64,
    offset: i64,
    verbose: u8,
}

#[allow(
    clippy::needless_pass_by_value,
    reason = "the args struct is a by-value FFI argument bundle assembled at the extern\"C\" \
              boundary and copied out field by field; passing a pointer adds nothing"
)]
fn explain_dataset_scan_ir_inner(args: ExplainDatasetScanIrArgs) -> FfiResult<String> {
    let ExplainDatasetScanIrArgs {
        dataset,
        columns,
        columns_len,
        filter_ir,
        filter_ir_len,
        limit,
        offset,
        verbose,
    } = args;
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let mut scan = handle.dataset().scan();
    assemble_scan(
        &mut scan,
        columns,
        columns_len,
        filter_ir,
        filter_ir_len,
        ErrorCode::ExplainPlan,
        "lance_explain_dataset_scan_ir",
    )?;
    apply_scan_limit(&mut scan, limit, offset, ErrorCode::ExplainPlan)?;
    block_on_result(
        scan.explain_plan(verbose != 0),
        ErrorCode::ExplainPlan,
        "dataset scan explain_plan",
    )
}

#[cfg(test)]
mod tests {
    use std::ffi::{CStr, CString};
    use std::path::PathBuf;
    use std::ptr;

    use arrow_array::{Int64Array, RecordBatch};

    use crate::error::{clear_last_error, lance_free_string, lance_last_error_code};

    use super::super::stream::lance_close_stream;
    use super::super::test_support::{
        close_dataset, last_error_message, write_numbered_rows_dataset,
    };
    use super::super::util::take_handle;
    use super::*;

    fn write_dataset(prefix: &str, rows: i64) -> (PathBuf, *mut c_void) {
        write_numbered_rows_dataset(prefix, rows, false)
    }

    fn column_ptrs(columns: &[&str]) -> (Vec<CString>, Vec<*const c_char>) {
        let owned = columns
            .iter()
            .map(|name| CString::new(*name).unwrap())
            .collect::<Vec<_>>();
        let ptrs = owned.iter().map(|name| name.as_ptr()).collect::<Vec<_>>();
        (owned, ptrs)
    }

    fn sample_stream(dataset: *mut c_void, columns: &[&str], percentage: f64) -> StreamHandle {
        let (_owned, ptrs) = column_ptrs(columns);
        let columns_ptr = if ptrs.is_empty() {
            ptr::null()
        } else {
            ptrs.as_ptr()
        };
        create_dataset_sample_stream_ir_inner(dataset, columns_ptr, ptrs.len(), percentage, -1, 0)
            .unwrap()
    }

    fn sequential_stream(dataset: *mut c_void, columns: &[&str]) -> StreamHandle {
        let (_owned, ptrs) = column_ptrs(columns);
        let columns_ptr = if ptrs.is_empty() {
            ptr::null()
        } else {
            ptrs.as_ptr()
        };
        create_dataset_stream_ir_inner(
            dataset,
            columns_ptr,
            ptrs.len(),
            ptr::null(),
            0,
            DatasetScanOptions {
                limit: -1,
                offset: 0,
                readahead: NO_READAHEAD,
            },
        )
        .unwrap()
    }

    fn drain_batches(stream: &mut StreamHandle) -> Vec<RecordBatch> {
        let mut batches = Vec::new();
        while let Some(batch) = stream.next_batch().unwrap() {
            batches.push(batch);
        }
        batches
    }

    fn ids_from_batches(batches: &[RecordBatch]) -> Vec<i64> {
        let mut ids = Vec::new();
        for batch in batches {
            let column = batch
                .column(0)
                .as_any()
                .downcast_ref::<Int64Array>()
                .unwrap();
            ids.extend(column.values().iter().copied());
        }
        ids
    }

    #[test]
    fn full_percentage_streams_every_row_in_scan_order() {
        let (dir, dataset) = write_dataset("hyleon-ffi-sample-full", 8);

        let mut sampled = sample_stream(dataset, &["id"], 100.0);
        assert!(matches!(sampled, StreamHandle::Lance(_)));
        let mut sequential = sequential_stream(dataset, &["id"]);
        let mut sequential_ids = ids_from_batches(&drain_batches(&mut sequential));
        sequential_ids.sort_unstable();

        let batches = drain_batches(&mut sampled);
        let mut sampled_ids = ids_from_batches(&batches);

        assert_eq!(batches.iter().map(RecordBatch::num_rows).sum::<usize>(), 8);
        sampled_ids.sort_unstable();
        assert_eq!(sampled_ids, sequential_ids);
        assert_eq!(sampled_ids, (0..8).collect::<Vec<i64>>());

        close_dataset(dataset, dir);
    }

    #[test]
    fn full_percentage_without_projection_returns_all_columns() {
        let (dir, dataset) = write_dataset("hyleon-ffi-sample-full-all-columns", 5);

        let mut stream = sample_stream(dataset, &[], 100.0);
        assert!(matches!(stream, StreamHandle::Lance(_)));
        let batches = drain_batches(&mut stream);

        assert_eq!(batches.iter().map(RecordBatch::num_rows).sum::<usize>(), 5);
        assert_eq!(batches[0].num_columns(), 2);
        assert_eq!(batches[0].schema().field(0).name().as_str(), "id");
        assert_eq!(batches[0].schema().field(1).name().as_str(), "tag");

        close_dataset(dataset, dir);
    }

    #[test]
    fn zero_and_negligible_percentages_return_an_empty_stream() {
        let (dir, dataset) = write_dataset("hyleon-ffi-sample-empty", 200);

        for percentage in [0.0, 0.4, -10.0] {
            let mut stream = sample_stream(dataset, &["id"], percentage);
            assert!(matches!(stream, StreamHandle::Batches(_)));
            assert!(drain_batches(&mut stream).is_empty());
        }

        close_dataset(dataset, dir);
    }

    #[test]
    fn partial_percentage_returns_the_expected_number_of_distinct_rows() {
        let (dir, dataset) = write_dataset("hyleon-ffi-sample-partial", 200);

        for (percentage, expected) in [(10.0, 20usize), (1.0, 2), (25.0, 50)] {
            let mut stream = sample_stream(dataset, &["id"], percentage);
            assert!(matches!(stream, StreamHandle::Take(_)));
            let mut ids = ids_from_batches(&drain_batches(&mut stream));
            assert_eq!(ids.len(), expected);
            ids.sort_unstable();
            ids.dedup();
            assert_eq!(ids.len(), expected);
            assert!(ids.iter().all(|id| (0..200).contains(id)));
        }

        close_dataset(dataset, dir);
    }

    fn scan_readahead(fragment: i64, batch: i64) -> ScanReadahead {
        ScanReadahead { fragment, batch }
    }

    fn fragment_stream_with_readahead(
        dataset: *mut c_void,
        readahead: ScanReadahead,
    ) -> *mut c_void {
        unsafe {
            lance_create_fragment_stream_ir(
                dataset,
                0,
                ptr::null(),
                0,
                ptr::null(),
                0,
                &raw const readahead,
            )
        }
    }

    fn dataset_stream_with_readahead(
        dataset: *mut c_void,
        readahead: ScanReadahead,
    ) -> *mut c_void {
        let options = DatasetScanOptions {
            limit: -1,
            offset: 0,
            readahead,
        };
        unsafe {
            lance_create_dataset_stream_ir(
                dataset,
                ptr::null(),
                0,
                ptr::null(),
                0,
                &raw const options,
            )
        }
    }

    fn assert_readahead_rejected(stream: *mut c_void, code: ErrorCode, field: &str, value: i64) {
        assert!(stream.is_null(), "stream was created for {field} = {value}");
        assert_eq!(lance_last_error_code(), code as i32);
        let message = last_error_message();
        assert!(message.contains(field), "unexpected message: {message}");
        assert!(message.contains("-1"), "unexpected message: {message}");
        assert!(
            message.contains(&value.to_string()),
            "unexpected message: {message}"
        );
    }

    #[test]
    fn fragment_stream_rejects_fragment_readahead_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-fragment", 4);

        clear_last_error();
        let stream = fragment_stream_with_readahead(dataset, scan_readahead(-2, -1));

        assert_readahead_rejected(stream, ErrorCode::FragmentScan, "readahead.fragment", -2);
        close_dataset(dataset, dir);
    }

    #[test]
    fn fragment_stream_rejects_batch_readahead_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-fragment-batch", 4);

        clear_last_error();
        let stream = fragment_stream_with_readahead(dataset, scan_readahead(-1, -2));

        assert_readahead_rejected(stream, ErrorCode::FragmentScan, "readahead.batch", -2);
        close_dataset(dataset, dir);
    }

    #[test]
    fn dataset_stream_rejects_fragment_readahead_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-dataset", 4);

        clear_last_error();
        let stream = dataset_stream_with_readahead(dataset, scan_readahead(-2, -1));

        assert_readahead_rejected(stream, ErrorCode::DatasetScan, "readahead.fragment", -2);
        close_dataset(dataset, dir);
    }

    #[test]
    fn dataset_stream_rejects_batch_readahead_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-dataset-batch", 4);

        clear_last_error();
        let stream = dataset_stream_with_readahead(dataset, scan_readahead(-1, -2));

        assert_readahead_rejected(stream, ErrorCode::DatasetScan, "readahead.batch", -2);
        close_dataset(dataset, dir);
    }

    #[test]
    fn both_entries_accept_readahead_at_the_documented_bounds() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-bounds", 4);

        for (fragment, batch) in [(-1i64, -1i64), (0, -1)] {
            clear_last_error();
            let fragment_stream =
                fragment_stream_with_readahead(dataset, scan_readahead(fragment, batch));
            assert!(
                !fragment_stream.is_null(),
                "fragment stream rejected readahead ({fragment}, {batch}): {}",
                last_error_message()
            );

            let dataset_stream =
                dataset_stream_with_readahead(dataset, scan_readahead(fragment, batch));
            assert!(
                !dataset_stream.is_null(),
                "dataset stream rejected readahead ({fragment}, {batch}): {}",
                last_error_message()
            );

            unsafe {
                lance_close_stream(fragment_stream);
                lance_close_stream(dataset_stream);
            }
        }

        close_dataset(dataset, dir);
    }

    #[test]
    fn zero_batch_readahead_keeps_the_lance_validation() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-readahead-zero-batch", 4);

        clear_last_error();
        let fragment_stream = fragment_stream_with_readahead(dataset, scan_readahead(-1, 0));
        assert!(
            fragment_stream.is_null(),
            "a zero batch readahead created a stream"
        );
        assert_eq!(lance_last_error_code(), ErrorCode::StreamCreate as i32);
        let message = last_error_message();
        assert!(
            message.contains("batch_readahead must be greater than 0"),
            "unexpected message: {message}"
        );

        clear_last_error();
        let dataset_stream = dataset_stream_with_readahead(dataset, scan_readahead(-1, 0));
        assert!(
            dataset_stream.is_null(),
            "a zero batch readahead created a stream"
        );
        assert_eq!(lance_last_error_code(), ErrorCode::StreamCreate as i32);
        let message = last_error_message();
        assert!(
            message.contains("batch_readahead must be greater than 0"),
            "unexpected message: {message}"
        );

        close_dataset(dataset, dir);
    }

    fn stream_from_handle(handle: *mut c_void) -> StreamHandle {
        assert!(
            !handle.is_null(),
            "stream was not created: {}",
            last_error_message()
        );
        match unsafe { take_handle::<StreamHandle>(handle, "stream handle") } {
            Ok(handle) => *handle,
            Err(err) => panic!("stream handle: {}", err.message),
        }
    }

    fn assert_row_id_projection(stream: &mut StreamHandle) {
        let batches = drain_batches(stream);
        assert!(!batches.is_empty(), "stream returned no batches");
        for batch in &batches {
            assert_eq!(batch.num_columns(), 1, "unexpected projection width");
            assert_eq!(batch.schema().field(0).name().as_str(), ROW_ID_COLUMN);
        }
    }

    #[test]
    fn every_scan_entry_projects_row_id() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-rowid", 4);
        let (_owned, ptrs) = column_ptrs(&[ROW_ID_COLUMN]);

        let mut fragment = stream_from_handle(unsafe {
            lance_create_fragment_stream_ir(
                dataset,
                0,
                ptrs.as_ptr(),
                ptrs.len(),
                ptr::null(),
                0,
                ptr::null(),
            )
        });
        assert_row_id_projection(&mut fragment);

        let mut sequential = sequential_stream(dataset, &[ROW_ID_COLUMN]);
        assert_row_id_projection(&mut sequential);

        let mut sampled = sample_stream(dataset, &[ROW_ID_COLUMN], 100.0);
        assert_row_id_projection(&mut sampled);

        let mut partial_sample = sample_stream(dataset, &[ROW_ID_COLUMN], 50.0);
        assert_row_id_projection(&mut partial_sample);

        clear_last_error();
        let plan = unsafe {
            lance_explain_dataset_scan_ir(
                dataset,
                ptrs.as_ptr(),
                ptrs.len(),
                ptr::null(),
                0,
                -1,
                0,
                0,
            )
        };
        assert!(!plan.is_null(), "{}", last_error_message());
        let text = unsafe { CStr::from_ptr(plan) }
            .to_string_lossy()
            .into_owned();
        unsafe { lance_free_string(plan) };
        assert!(text.contains("row_id=true"), "unexpected plan: {text}");

        close_dataset(dataset, dir);
    }

    const INVALID_FILTER_IR: &[u8] = b"LFT1\x02";

    #[test]
    fn fragment_stream_reports_its_own_code_on_an_invalid_filter_ir() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-filter-ir-fragment", 4);

        clear_last_error();
        let stream = unsafe {
            lance_create_fragment_stream_ir(
                dataset,
                0,
                ptr::null(),
                0,
                INVALID_FILTER_IR.as_ptr(),
                INVALID_FILTER_IR.len(),
                ptr::null(),
            )
        };

        assert!(stream.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::FilterIrRejected as i32);
        let message = last_error_message();
        assert!(
            message.starts_with("lance_create_fragment_stream_ir: filter_ir"),
            "unexpected message: {message}"
        );
        close_dataset(dataset, dir);
    }

    #[test]
    fn dataset_stream_reports_its_own_code_on_an_invalid_filter_ir() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-filter-ir-dataset", 4);
        let options = DatasetScanOptions {
            limit: -1,
            offset: 0,
            readahead: NO_READAHEAD,
        };

        clear_last_error();
        let stream = unsafe {
            lance_create_dataset_stream_ir(
                dataset,
                ptr::null(),
                0,
                INVALID_FILTER_IR.as_ptr(),
                INVALID_FILTER_IR.len(),
                &raw const options,
            )
        };

        assert!(stream.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::FilterIrRejected as i32);
        let message = last_error_message();
        assert!(
            message.starts_with("lance_create_dataset_stream_ir: filter_ir"),
            "unexpected message: {message}"
        );
        close_dataset(dataset, dir);
    }

    #[test]
    fn explain_scan_reports_its_own_code_on_an_invalid_filter_ir() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-filter-ir-explain", 4);

        clear_last_error();
        let plan = unsafe {
            lance_explain_dataset_scan_ir(
                dataset,
                ptr::null(),
                0,
                INVALID_FILTER_IR.as_ptr(),
                INVALID_FILTER_IR.len(),
                -1,
                0,
                0,
            )
        };

        assert!(plan.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::FilterIrRejected as i32);
        let message = last_error_message();
        assert!(
            message.starts_with("lance_explain_dataset_scan_ir: filter_ir"),
            "unexpected message: {message}"
        );
        close_dataset(dataset, dir);
    }

    #[test]
    fn dataset_stream_rejects_a_limit_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-limit-dataset", 4);
        let options = DatasetScanOptions {
            limit: -2,
            offset: 0,
            readahead: NO_READAHEAD,
        };

        clear_last_error();
        let stream = unsafe {
            lance_create_dataset_stream_ir(
                dataset,
                ptr::null(),
                0,
                ptr::null(),
                0,
                &raw const options,
            )
        };

        assert!(stream.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::DatasetScan as i32);
        assert!(last_error_message().contains("limit must be >= -1"));
        close_dataset(dataset, dir);
    }

    #[test]
    fn explain_scan_rejects_a_limit_below_minus_one() {
        let (dir, dataset) = write_dataset("hyleon-ffi-scan-limit-explain", 4);

        clear_last_error();
        let plan = unsafe {
            lance_explain_dataset_scan_ir(dataset, ptr::null(), 0, ptr::null(), 0, -2, 0, 0)
        };

        assert!(plan.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::ExplainPlan as i32);
        assert!(last_error_message().contains("limit must be >= -1"));
        close_dataset(dataset, dir);
    }
}
