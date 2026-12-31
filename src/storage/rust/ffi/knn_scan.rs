use std::ffi::c_char;
use std::sync::Arc;

use arrow_array::Float32Array;
use arrow_schema::DataType;
use lance::dataset::scanner::Scanner;
use lance::deps::datafusion::logical_expr::Expr;
use lance::Dataset;

use crate::error::ErrorCode;

use super::util::{
    canonicalize_lance_field_path, cstr_to_str, nonzero_u64_to_usize, slice_from_ptr, FfiError,
    FfiResult,
};

pub struct KnnQuery<'a> {
    pub vector_column: &'a str,
    pub query_values: &'a [f32],
}

pub unsafe fn parse_knn_query<'a>(
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
) -> FfiResult<KnnQuery<'a>> {
    if query_len == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "query vector must be non-empty",
        ));
    }
    let vector_column = unsafe { cstr_to_str(vector_column, "vector_column")? };
    let query_values = unsafe { slice_from_ptr(query_values, query_len, "query_values")? };
    Ok(KnnQuery {
        vector_column,
        query_values,
    })
}

fn knn_nprobes(nprobes: u64) -> FfiResult<Option<usize>> {
    if nprobes == 0 {
        return Ok(None);
    }
    nonzero_u64_to_usize(nprobes, "nprobes").map(Some)
}

fn knn_refine_factor(refine_factor: u64) -> FfiResult<Option<u32>> {
    if refine_factor == 0 {
        return Ok(None);
    }
    let refine_factor: u32 = refine_factor
        .try_into()
        .map_err(|_| FfiError::new(ErrorCode::InvalidArgument, "refine_factor must fit in u32"))?;
    Ok(Some(refine_factor))
}

pub fn apply_knn_index_options(
    scan: &mut Scanner,
    nprobes: u64,
    refine_factor: u64,
) -> FfiResult<()> {
    if let Some(nprobes) = knn_nprobes(nprobes)? {
        scan.nprobes(nprobes);
    }
    if let Some(refine_factor) = knn_refine_factor(refine_factor)? {
        scan.refine(refine_factor);
    }
    Ok(())
}

pub struct KnnScanConfig<'a> {
    pub query: KnnQuery<'a>,
    pub k: usize,
    pub nprobes: u64,
    pub refine_factor: u64,
    pub prefilter: bool,
    pub use_index: bool,
    pub filter: Option<Expr>,
    pub projection: Arc<[String]>,
}

fn fixed_size_vector_hint(vector_column: &str) -> String {
    format!(
        "KNN search requires a fixed-size vector column (Arrow FixedSizeList): declare it as \
         FLOAT[N] or DOUBLE[N], for example CREATE TABLE t ({vector_column} FLOAT[512]); a \
         variable-length list column is stored as a plain list and cannot be searched"
    )
}

pub(super) fn validate_knn_vector_column(
    dataset: &Dataset,
    vector_column: &str,
    code: ErrorCode,
) -> FfiResult<()> {
    let Some(field) = dataset.schema().field(vector_column) else {
        return Err(FfiError::new(
            code,
            format!("vector column '{vector_column}' does not exist in the dataset schema"),
        ));
    };
    let data_type = field.data_type();
    match &data_type {
        DataType::FixedSizeList(..) => Ok(()),
        DataType::List(element) | DataType::LargeList(element)
            if matches!(element.data_type(), DataType::FixedSizeList(..)) =>
        {
            Ok(())
        }
        DataType::List(element) | DataType::LargeList(element) => Err(FfiError::new(
            code,
            format!(
                "vector column '{vector_column}' is a variable-length list of {}; {}",
                element.data_type(),
                fixed_size_vector_hint(vector_column)
            ),
        )),
        _ => Err(FfiError::new(
            code,
            format!(
                "vector column '{vector_column}' is a plain {data_type} column; {}",
                fixed_size_vector_hint(vector_column)
            ),
        )),
    }
}

pub fn build_knn_scanner(
    dataset: &Dataset,
    config: KnnScanConfig<'_>,
    code: ErrorCode,
    label: &'static str,
) -> FfiResult<Scanner> {
    let KnnScanConfig {
        query,
        k,
        nprobes,
        refine_factor,
        prefilter,
        use_index,
        filter,
        projection,
    } = config;
    let mut scan = dataset.scan();
    scan.prefilter(prefilter);
    if let Some(filter) = filter {
        scan.filter_expr(filter);
    }
    let vector_column =
        canonicalize_lance_field_path(dataset.schema(), query.vector_column, "vector column")
            .map_err(|err| FfiError::new(code, err.message))?;
    validate_knn_vector_column(dataset, &vector_column, code)?;
    let query_values = Float32Array::from_iter_values(query.query_values.iter().copied());
    scan.nearest(&vector_column, &query_values, k)
        .map_err(|err| FfiError::new(code, format!("{label} nearest: {err}")))?;
    apply_knn_index_options(&mut scan, nprobes, refine_factor)?;
    scan.use_index(use_index);
    scan.disable_scoring_autoprojection();
    scan.project(projection.as_ref())
        .map_err(|err| FfiError::new(code, format!("{label} project: {err}")))?;
    scan.scan_in_order(false);
    Ok(scan)
}

#[cfg(test)]
mod tests {
    use std::ffi::CString;
    use std::ptr;

    use super::*;

    #[test]
    fn parse_knn_query_rejects_an_empty_query_vector() {
        let vector_column = CString::new("vector").unwrap();
        let err = unsafe { parse_knn_query(vector_column.as_ptr(), ptr::null(), 0) }
            .err()
            .expect("an empty query vector must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "query vector must be non-empty");
    }

    #[test]
    fn parse_knn_query_reads_the_column_and_the_query_vector() {
        let vector_column = CString::new("vector").unwrap();
        let values = [0.5f32, 1.5];
        let query =
            unsafe { parse_knn_query(vector_column.as_ptr(), values.as_ptr(), values.len()) }
                .expect("a valid query parses");
        assert_eq!(query.vector_column, "vector");
        assert_eq!(query.query_values, &values);
    }

    #[test]
    fn knn_nprobes_treats_zero_as_unset() {
        assert_eq!(knn_nprobes(0).expect("zero is unset"), None);
        assert_eq!(knn_nprobes(7).expect("seven converts"), Some(7));
    }

    #[test]
    fn knn_refine_factor_treats_zero_as_unset() {
        assert_eq!(knn_refine_factor(0).expect("zero is unset"), None);
        assert_eq!(knn_refine_factor(3).expect("three converts"), Some(3));
    }

    #[test]
    fn knn_refine_factor_rejects_a_value_that_does_not_fit_in_u32() {
        let too_large = u64::from(u32::MAX) + 1;
        let err = knn_refine_factor(too_large).expect_err("a value above u32 must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "refine_factor must fit in u32");
    }
}
