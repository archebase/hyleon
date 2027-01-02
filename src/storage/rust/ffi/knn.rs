use std::ffi::{c_char, c_void};

use lance::dataset::scanner::Scanner;

use crate::error::ErrorCode;
use crate::scanner::LanceStream;

use super::knn_scan::{build_knn_scanner, parse_knn_query, KnnScanConfig};
use super::mem_wal_search::{try_explain_knn, try_knn_schema, try_knn_stream, KnnSearchArgs};
use super::output::{to_c_handle, to_c_owned_string};
use super::projection;
use super::types::{SchemaHandle, StreamHandle};
use super::util::{
    block_on_result, nonzero_u64_to_usize, parse_optional_filter_ir, to_c_string_checked, FfiError,
    FfiResult,
};

#[no_mangle]
pub unsafe extern "C" fn lance_get_knn_schema(
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    prefilter: u8,
    use_index: u8,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(get_knn_schema_inner(GetKnnSchemaArgs {
            dataset,
            vector_column,
            query_values,
            query_len,
            k,
            nprobes,
            refine_factor,
            prefilter,
            use_index,
        }))
    })
}

#[derive(Clone, Copy)]
struct GetKnnSchemaArgs {
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    prefilter: u8,
    use_index: u8,
}

fn get_knn_schema_inner(args: GetKnnSchemaArgs) -> FfiResult<SchemaHandle> {
    let GetKnnSchemaArgs {
        dataset,
        vector_column,
        query_values,
        query_len,
        k,
        nprobes,
        refine_factor,
        prefilter,
        use_index,
    } = args;
    let query = unsafe { parse_knn_query(vector_column, query_values, query_len)? };
    let k_usize = nonzero_u64_to_usize(k, "k")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    if let Some(schema) = try_knn_schema(
        handle,
        KnnSearchArgs {
            vector_column: query.vector_column,
            query_values: query.query_values,
            k: k_usize,
            nprobes,
            refine_factor,
            prefilter: prefilter != 0,
            use_index: use_index != 0,
            filter: None,
            projection: projection::build_knn_projection(&handle.base_projection),
        },
        ErrorCode::KnnSchema,
        "knn schema",
    )? {
        return Ok(schema);
    }
    let scan = build_knn_scanner(
        handle.dataset(),
        KnnScanConfig {
            query,
            k: k_usize,
            nprobes,
            refine_factor,
            prefilter: prefilter != 0,
            use_index: use_index != 0,
            filter: None,
            projection: projection::build_knn_projection(&handle.base_projection),
        },
        ErrorCode::KnnSchema,
        "knn schema",
    )?;

    let schema = LanceStream::from_scanner(scan)
        .map_err(|err| FfiError::new(ErrorCode::KnnSchema, format!("knn schema: {err}")))?
        .schema();
    Ok(schema)
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_knn_stream_ir(
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_knn_stream_ir_inner(CreateKnnStreamIrArgs {
            dataset,
            vector_column,
            query_values,
            query_len,
            k,
            nprobes,
            refine_factor,
            filter_ir,
            filter_ir_len,
            prefilter,
            use_index,
        }))
    })
}

#[derive(Clone, Copy)]
struct CreateKnnStreamIrArgs {
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
}

fn create_knn_stream_ir_inner(args: CreateKnnStreamIrArgs) -> FfiResult<StreamHandle> {
    let CreateKnnStreamIrArgs {
        dataset,
        vector_column,
        query_values,
        query_len,
        k,
        nprobes,
        refine_factor,
        filter_ir,
        filter_ir_len,
        prefilter,
        use_index,
    } = args;
    {
        let query = unsafe { parse_knn_query(vector_column, query_values, query_len)? };
        let filter = unsafe {
            parse_optional_filter_ir(
                filter_ir,
                filter_ir_len,
                ErrorCode::KnnStreamCreate,
                "knn filter_ir",
            )?
        };
        let k_usize = nonzero_u64_to_usize(k, "k")?;
        let handle = unsafe { super::util::dataset_handle(dataset)? };
        if let Some(stream) = try_knn_stream(
            handle,
            KnnSearchArgs {
                vector_column: query.vector_column,
                query_values: query.query_values,
                k: k_usize,
                nprobes,
                refine_factor,
                prefilter: prefilter != 0,
                use_index: use_index != 0,
                filter,
                projection: projection::build_knn_projection(&handle.base_projection),
            },
            ErrorCode::KnnStreamCreate,
            "knn scan",
        )? {
            return Ok(stream);
        }
    }
    let scan = build_filtered_knn_scan(
        FilteredKnnScanArgs {
            dataset,
            vector_column,
            query_values,
            query_len,
            k,
            nprobes,
            refine_factor,
            filter_ir,
            filter_ir_len,
            prefilter,
            use_index,
        },
        ErrorCode::KnnStreamCreate,
    )?;

    let stream = LanceStream::from_scanner(scan).map_err(|err| {
        FfiError::new(
            ErrorCode::KnnStreamCreate,
            format!("knn stream create: {err}"),
        )
    })?;
    Ok(StreamHandle::Lance(stream))
}

#[no_mangle]
pub unsafe extern "C" fn lance_explain_knn_scan_ir(
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
    verbose: u8,
) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            explain_knn_scan_ir_inner(ExplainKnnScanIrArgs {
                dataset,
                vector_column,
                query_values,
                query_len,
                k,
                nprobes,
                refine_factor,
                filter_ir,
                filter_ir_len,
                prefilter,
                use_index,
                verbose,
            })
            .and_then(|text| to_c_string_checked(&text, "lance_explain_knn_scan_ir plan")),
        )
    })
}

#[derive(Clone, Copy)]
struct ExplainKnnScanIrArgs {
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
    verbose: u8,
}

fn explain_knn_scan_ir_inner(args: ExplainKnnScanIrArgs) -> FfiResult<String> {
    let ExplainKnnScanIrArgs {
        dataset,
        vector_column,
        query_values,
        query_len,
        k,
        nprobes,
        refine_factor,
        filter_ir,
        filter_ir_len,
        prefilter,
        use_index,
        verbose,
    } = args;
    {
        let query = unsafe { parse_knn_query(vector_column, query_values, query_len)? };
        let filter = unsafe {
            parse_optional_filter_ir(
                filter_ir,
                filter_ir_len,
                ErrorCode::ExplainPlan,
                "knn filter_ir",
            )?
        };
        let k_usize = nonzero_u64_to_usize(k, "k")?;
        let handle = unsafe { super::util::dataset_handle(dataset)? };
        if let Some(plan) = try_explain_knn(
            handle,
            KnnSearchArgs {
                vector_column: query.vector_column,
                query_values: query.query_values,
                k: k_usize,
                nprobes,
                refine_factor,
                prefilter: prefilter != 0,
                use_index: use_index != 0,
                filter,
                projection: projection::build_knn_projection(&handle.base_projection),
            },
            verbose != 0,
            ErrorCode::ExplainPlan,
            "knn scan",
        )? {
            return Ok(plan);
        }
    }
    let scan = build_filtered_knn_scan(
        FilteredKnnScanArgs {
            dataset,
            vector_column,
            query_values,
            query_len,
            k,
            nprobes,
            refine_factor,
            filter_ir,
            filter_ir_len,
            prefilter,
            use_index,
        },
        ErrorCode::ExplainPlan,
    )?;

    block_on_result(
        scan.explain_plan(verbose != 0),
        ErrorCode::ExplainPlan,
        "knn scan explain_plan",
    )
}

#[derive(Clone, Copy)]
struct FilteredKnnScanArgs {
    dataset: *mut c_void,
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    k: u64,
    nprobes: u64,
    refine_factor: u64,
    filter_ir: *const u8,
    filter_ir_len: usize,
    prefilter: u8,
    use_index: u8,
}

fn build_filtered_knn_scan(args: FilteredKnnScanArgs, code: ErrorCode) -> FfiResult<Scanner> {
    let FilteredKnnScanArgs {
        dataset,
        vector_column,
        query_values,
        query_len,
        k,
        nprobes,
        refine_factor,
        filter_ir,
        filter_ir_len,
        prefilter,
        use_index,
    } = args;
    let query = unsafe { parse_knn_query(vector_column, query_values, query_len)? };
    let filter =
        unsafe { parse_optional_filter_ir(filter_ir, filter_ir_len, code, "knn filter_ir")? };
    let k_usize = nonzero_u64_to_usize(k, "k")?;

    let handle = unsafe { super::util::dataset_handle(dataset)? };
    build_knn_scanner(
        handle.dataset(),
        KnnScanConfig {
            query,
            k: k_usize,
            nprobes,
            refine_factor,
            prefilter: prefilter != 0,
            use_index: use_index != 0,
            filter,
            projection: projection::build_knn_projection(&handle.base_projection),
        },
        code,
        "knn scan",
    )
}
