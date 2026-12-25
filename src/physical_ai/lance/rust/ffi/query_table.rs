use std::collections::HashMap;
use std::ffi::{c_char, c_void};
use std::io::Cursor;

use arrow::array::RecordBatch;
use arrow::ipc::reader::{FileReader, StreamReader};
use bytes::Bytes;
use lance_namespace::models::{
    QueryTableRequest, QueryTableRequestColumns, QueryTableRequestFullTextQuery,
    QueryTableRequestVector, StringFtsQuery,
};
use lance_namespace::LanceNamespace;
use lance_namespace_impls::DirectoryNamespaceBuilder;

use crate::error::ErrorCode;
use crate::runtime;

use super::out::to_c_handle;
use super::types::StreamHandle;
use super::util::{
    cstr_to_str, optional_cstr_array, optional_cstr_to_string, parse_storage_options,
    read_struct_in, runtime_error, slice_from_ptr, FfiError, FfiResult, RestNamespaceParams,
};

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum NamespaceKind {
    Directory = 0,
    Rest = 1,
}

impl NamespaceKind {
    fn from_raw(value: u8) -> FfiResult<Self> {
        if value == Self::Directory as u8 {
            return Ok(Self::Directory);
        }
        if value == Self::Rest as u8 {
            return Ok(Self::Rest);
        }
        Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("unknown namespace kind: {value}"),
        ))
    }
}

#[repr(C)]
pub struct LanceNamespaceSearchConfig {
    namespace_kind: u8,
    root: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    columns: *const *const c_char,
    columns_len: usize,
    filter: *const c_char,
    k: u64,
    prefilter: u8,
}

impl LanceNamespaceSearchConfig {
    const unsafe fn read(ptr: *const Self) -> Self {
        Self {
            namespace_kind: unsafe { std::ptr::addr_of!((*ptr).namespace_kind).read() },
            root: unsafe { std::ptr::addr_of!((*ptr).root).read() },
            option_keys: unsafe { std::ptr::addr_of!((*ptr).option_keys).read() },
            option_values: unsafe { std::ptr::addr_of!((*ptr).option_values).read() },
            options_len: unsafe { std::ptr::addr_of!((*ptr).options_len).read() },
            endpoint: unsafe { std::ptr::addr_of!((*ptr).endpoint).read() },
            table_id: unsafe { std::ptr::addr_of!((*ptr).table_id).read() },
            bearer_token: unsafe { std::ptr::addr_of!((*ptr).bearer_token).read() },
            api_key: unsafe { std::ptr::addr_of!((*ptr).api_key).read() },
            delimiter: unsafe { std::ptr::addr_of!((*ptr).delimiter).read() },
            headers_tsv: unsafe { std::ptr::addr_of!((*ptr).headers_tsv).read() },
            columns: unsafe { std::ptr::addr_of!((*ptr).columns).read() },
            columns_len: unsafe { std::ptr::addr_of!((*ptr).columns_len).read() },
            filter: unsafe { std::ptr::addr_of!((*ptr).filter).read() },
            k: unsafe { std::ptr::addr_of!((*ptr).k).read() },
            prefilter: unsafe { std::ptr::addr_of!((*ptr).prefilter).read() },
        }
    }
}

#[repr(C)]
pub struct LanceNamespaceVectorSearchOptions {
    vector_column: *const c_char,
    query_values: *const f32,
    query_len: usize,
    nprobes: u64,
    refine_factor: u64,
    use_index: u8,
}

impl LanceNamespaceVectorSearchOptions {
    const unsafe fn read(ptr: *const Self) -> Self {
        Self {
            vector_column: unsafe { std::ptr::addr_of!((*ptr).vector_column).read() },
            query_values: unsafe { std::ptr::addr_of!((*ptr).query_values).read() },
            query_len: unsafe { std::ptr::addr_of!((*ptr).query_len).read() },
            nprobes: unsafe { std::ptr::addr_of!((*ptr).nprobes).read() },
            refine_factor: unsafe { std::ptr::addr_of!((*ptr).refine_factor).read() },
            use_index: unsafe { std::ptr::addr_of!((*ptr).use_index).read() },
        }
    }
}

#[repr(C)]
pub struct LanceNamespaceFtsSearchOptions {
    text_column: *const c_char,
    query: *const c_char,
}

impl LanceNamespaceFtsSearchOptions {
    const unsafe fn read(ptr: *const Self) -> Self {
        Self {
            text_column: unsafe { std::ptr::addr_of!((*ptr).text_column).read() },
            query: unsafe { std::ptr::addr_of!((*ptr).query).read() },
        }
    }
}

enum NamespaceBackend {
    Directory {
        root: String,
        storage_options: HashMap<String, String>,
    },
    Rest(RestNamespaceParams),
}

struct ParsedConfig {
    backend: NamespaceBackend,
    table_id: String,
    columns: Vec<String>,
    filter: Option<String>,
    k: i32,
    prefilter: bool,
}

unsafe fn parse_config(config: *const LanceNamespaceSearchConfig) -> FfiResult<ParsedConfig> {
    let config = unsafe {
        read_struct_in(config, "namespace search config", |ptr| {
            LanceNamespaceSearchConfig::read(ptr)
        })?
    };
    let table_id = unsafe { cstr_to_str(config.table_id, "table_id")? }.to_string();
    let columns = unsafe { optional_cstr_array(config.columns, config.columns_len, "columns")? };
    let filter = unsafe { optional_cstr_to_string(config.filter, "filter")? };
    let k = if config.k == 0 || config.k > i32::MAX as u64 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "k must be in the range 1..=i32::MAX",
        ));
    } else {
        #[allow(
            clippy::cast_possible_truncation,
            reason = "the guard above rejects k == 0 and k > i32::MAX, so k is in 1..=i32::MAX and \
                      the narrowing conversion is exact"
        )]
        {
            config.k as i32
        }
    };

    let backend = match NamespaceKind::from_raw(config.namespace_kind)? {
        NamespaceKind::Directory => {
            let root = unsafe { cstr_to_str(config.root, "root")? }.to_string();
            let storage_options = unsafe {
                parse_storage_options(config.option_keys, config.option_values, config.options_len)?
            };
            NamespaceBackend::Directory {
                root,
                storage_options,
            }
        }
        NamespaceKind::Rest => {
            let endpoint = unsafe { cstr_to_str(config.endpoint, "endpoint")? };
            let params = unsafe {
                RestNamespaceParams::from_cstr(
                    endpoint,
                    config.bearer_token,
                    config.api_key,
                    config.delimiter,
                    config.headers_tsv,
                )?
            };
            NamespaceBackend::Rest(params)
        }
    };

    Ok(ParsedConfig {
        backend,
        table_id,
        columns,
        filter,
        k,
        prefilter: config.prefilter != 0,
    })
}

fn apply_base_request(config: &ParsedConfig, request: &mut QueryTableRequest) {
    request.id = Some(vec![config.table_id.clone()]);
    request.prefilter = Some(config.prefilter);
    if !config.columns.is_empty() {
        let mut columns = QueryTableRequestColumns::new();
        columns.column_names = Some(config.columns.clone());
        request.columns = Some(Box::new(columns));
    }
    if let Some(filter) = &config.filter {
        request.filter = Some(filter.clone());
    }
}

async fn execute_query_table(config: ParsedConfig, request: QueryTableRequest) -> FfiResult<Bytes> {
    match config.backend {
        NamespaceBackend::Directory {
            root,
            storage_options,
        } => {
            let mut builder = DirectoryNamespaceBuilder::new(&root).manifest_enabled(false);
            if !storage_options.is_empty() {
                builder = builder.storage_options(storage_options);
            }
            let namespace = builder.build().await.map_err(|err| {
                FfiError::new(
                    ErrorCode::NamespaceQueryTable,
                    format!("dir namespace build '{root}': {err}"),
                )
            })?;
            namespace.query_table(request).await.map_err(|err| {
                FfiError::new(
                    ErrorCode::NamespaceQueryTable,
                    format!("dir namespace query_table: {err}"),
                )
            })
        }
        NamespaceBackend::Rest(params) => {
            let namespace = params.build_namespace();
            namespace.query_table(request).await.map_err(|err| {
                FfiError::new(
                    ErrorCode::NamespaceQueryTable,
                    format!("namespace query_table: {err}"),
                )
            })
        }
    }
}

fn ipc_bytes_to_batches(bytes: &[u8]) -> FfiResult<Vec<RecordBatch>> {
    match FileReader::try_new(Cursor::new(bytes), None) {
        Ok(reader) => reader.collect::<Result<Vec<_>, _>>().map_err(|err| {
            FfiError::new(
                ErrorCode::NamespaceQueryTable,
                format!("read Arrow IPC file: {err}"),
            )
        }),
        Err(file_err) => {
            let reader = StreamReader::try_new(Cursor::new(bytes), None).map_err(|stream_err| {
                FfiError::new(
                    ErrorCode::NamespaceQueryTable,
                    format!(
                        "read Arrow IPC response: file reader failed: {file_err}; stream reader failed: {stream_err}"
                    ),
                )
            })?;
            reader.collect::<Result<Vec<_>, _>>().map_err(|err| {
                FfiError::new(
                    ErrorCode::NamespaceQueryTable,
                    format!("read Arrow IPC stream: {err}"),
                )
            })
        }
    }
}

fn execute_to_stream(config: ParsedConfig, request: QueryTableRequest) -> FfiResult<StreamHandle> {
    let bytes =
        runtime::block_on(execute_query_table(config, request)).map_err(runtime_error)??;
    let batches = ipc_bytes_to_batches(&bytes)?;
    Ok(StreamHandle::Batches(batches.into_iter()))
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_namespace_vector_search_stream(
    config: *const LanceNamespaceSearchConfig,
    options: *const LanceNamespaceVectorSearchOptions,
) -> *mut c_void {
    ffi_guard!({
        unsafe { to_c_handle(create_namespace_vector_search_stream_inner(config, options)) }
    })
}

unsafe fn create_namespace_vector_search_stream_inner(
    config: *const LanceNamespaceSearchConfig,
    options: *const LanceNamespaceVectorSearchOptions,
) -> FfiResult<StreamHandle> {
    if options.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "namespace vector search options is null",
        ));
    }
    let config = unsafe { parse_config(config)? };
    let options = unsafe {
        read_struct_in(options, "namespace vector search options", |ptr| {
            LanceNamespaceVectorSearchOptions::read(ptr)
        })?
    };
    let vector_column = unsafe { cstr_to_str(options.vector_column, "vector_column")? };
    let query_values =
        unsafe { slice_from_ptr(options.query_values, options.query_len, "query_values")? };
    if query_values.is_empty() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "query vector must be non-empty",
        ));
    }

    let mut vector = QueryTableRequestVector::new();
    vector.single_vector = Some(query_values.to_vec());
    let mut request = QueryTableRequest::new(config.k, vector);
    apply_base_request(&config, &mut request);
    request.vector_column = Some(vector_column.to_string());
    if options.nprobes != 0 {
        request.nprobes =
            Some(options.nprobes.try_into().map_err(|_| {
                FfiError::new(ErrorCode::InvalidArgument, "nprobes must fit in i32")
            })?);
    }
    if options.refine_factor != 0 {
        request.refine_factor = Some(options.refine_factor.try_into().map_err(|_| {
            FfiError::new(ErrorCode::InvalidArgument, "refine_factor must fit in i32")
        })?);
    }
    request.bypass_vector_index = Some(options.use_index == 0);

    execute_to_stream(config, request)
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_namespace_fts_search_stream(
    config: *const LanceNamespaceSearchConfig,
    options: *const LanceNamespaceFtsSearchOptions,
) -> *mut c_void {
    ffi_guard!({
        unsafe { to_c_handle(create_namespace_fts_search_stream_inner(config, options)) }
    })
}

unsafe fn create_namespace_fts_search_stream_inner(
    config: *const LanceNamespaceSearchConfig,
    options: *const LanceNamespaceFtsSearchOptions,
) -> FfiResult<StreamHandle> {
    if options.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "namespace FTS search options is null",
        ));
    }
    let config = unsafe { parse_config(config)? };
    let options = unsafe {
        read_struct_in(options, "namespace FTS search options", |ptr| {
            LanceNamespaceFtsSearchOptions::read(ptr)
        })?
    };
    let text_column = unsafe { cstr_to_str(options.text_column, "text_column")? };
    let query = unsafe { cstr_to_str(options.query, "query")? };

    let mut request = QueryTableRequest::new(config.k, QueryTableRequestVector::new());
    apply_base_request(&config, &mut request);

    let mut string_query = StringFtsQuery::new(query.to_string());
    string_query.columns = Some(vec![text_column.to_string()]);
    let mut fts_query = QueryTableRequestFullTextQuery::new();
    fts_query.string_query = Some(Box::new(string_query));
    request.full_text_query = Some(Box::new(fts_query));

    execute_to_stream(config, request)
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow::ipc::writer::FileWriter;
    use arrow_array::Int64Array;
    use arrow_schema::{DataType as ArrowDataType, Field as ArrowField, Schema as ArrowSchema};
    use std::sync::Arc;

    use super::super::test_support::header_integer_constant;
    use std::ffi::CString;

    #[test]
    fn namespace_kind_discriminants_match_the_contract_header() {
        for (name, value) in [
            (
                "LANCE_NAMESPACE_KIND_DIRECTORY",
                NamespaceKind::Directory as u8,
            ),
            ("LANCE_NAMESPACE_KIND_REST", NamespaceKind::Rest as u8),
        ] {
            let header = header_integer_constant(name)
                .unwrap_or_else(|| panic!("include/lance_ffi.hpp does not declare {name}"));
            assert_eq!(header, i64::from(value), "{name} moved");
        }

        assert_eq!(
            NamespaceKind::from_raw(0).unwrap(),
            NamespaceKind::Directory
        );
        assert_eq!(NamespaceKind::from_raw(1).unwrap(), NamespaceKind::Rest);
        assert!(NamespaceKind::from_raw(2).is_err());
    }

    fn ipc_file_bytes(batches: usize, rows_per_batch: usize) -> Vec<u8> {
        let schema = Arc::new(ArrowSchema::new(vec![ArrowField::new(
            "v",
            ArrowDataType::Int64,
            false,
        )]));
        let mut writer = FileWriter::try_new(Vec::<u8>::new(), schema.as_ref()).unwrap();
        for batch in 0..batches {
            let values: Vec<i64> = (0..rows_per_batch)
                .map(|row| i64::from_ne_bytes((batch * rows_per_batch + row).to_ne_bytes()))
                .collect();
            let batch =
                RecordBatch::try_new(schema.clone(), vec![Arc::new(Int64Array::from(values))])
                    .unwrap();
            writer.write(&batch).unwrap();
        }
        writer.finish().unwrap();
        writer.into_inner().unwrap()
    }

    #[test]
    fn a_borrowed_ipc_response_decodes_to_the_same_batches() {
        let ipc = ipc_file_bytes(3, 4);
        let batches = ipc_bytes_to_batches(&ipc).unwrap();

        assert_eq!(batches.len(), 3);
        let rows: usize = batches.iter().map(arrow_array::RecordBatch::num_rows).sum();
        assert_eq!(rows, 12);
    }

    #[cfg(target_os = "linux")]
    fn peak_resident_bytes() -> usize {
        let status = std::fs::read_to_string("/proc/self/status").unwrap();
        let value = status
            .lines()
            .find_map(|line| line.strip_prefix("VmHWM:"))
            .expect("VmHWM is missing from /proc/self/status");
        let kb: usize = value
            .split_whitespace()
            .next()
            .and_then(|kb| kb.parse().ok())
            .expect("VmHWM has no value");
        kb * 1024
    }

    #[cfg(target_os = "linux")]
    fn reset_peak_resident() {
        std::fs::write("/proc/self/clear_refs", "5").expect("resetting VmHWM failed");
    }

    #[cfg(target_os = "linux")]
    #[test]
    #[ignore = "allocates a few hundred MiB and reads the Linux process high-water mark"]
    fn ipc_decode_peak() {
        const ROWS_PER_BATCH: usize = 2 * 1024 * 1024;
        const BATCHES: usize = 8;

        let ipc = Bytes::from(ipc_file_bytes(BATCHES, ROWS_PER_BATCH));
        let payload = ipc.len();
        let expected_rows = BATCHES * ROWS_PER_BATCH;

        reset_peak_resident();
        let (borrowed_before, borrowed_after, borrowed_rows) = {
            let before = peak_resident_bytes();
            let batches = ipc_bytes_to_batches(&ipc).unwrap();
            let rows: usize = batches.iter().map(arrow_array::RecordBatch::num_rows).sum();
            let after = peak_resident_bytes();
            (before, after, rows)
        };
        assert_eq!(borrowed_rows, expected_rows);

        reset_peak_resident();
        let (duplicated_before, duplicated_after, duplicated_rows) = {
            let before = peak_resident_bytes();
            let owned = ipc.to_vec();
            let batches = ipc_bytes_to_batches(&owned).unwrap();
            let rows: usize = batches.iter().map(arrow_array::RecordBatch::num_rows).sum();
            let after = peak_resident_bytes();
            (before, after, rows)
        };
        assert_eq!(duplicated_rows, expected_rows);

        let borrowed_peak = borrowed_after - borrowed_before;
        let duplicated_peak = duplicated_after - duplicated_before;
        println!(
            "ipc response {} MiB -> borrow peak {} MiB, one extra copy of it {} MiB (difference {} MiB)",
            payload / (1024 * 1024),
            borrowed_peak / (1024 * 1024),
            duplicated_peak / (1024 * 1024),
            (duplicated_peak - borrowed_peak) / (1024 * 1024),
        );
        assert!(
            duplicated_peak >= borrowed_peak + payload / 2,
            "the control did not hold an extra copy: borrowed {borrowed_peak} B, \
             with one {payload} B copy {duplicated_peak} B"
        );
    }

    const SEARCH_CONFIG_PADDING: [usize; 14] =
        [1, 2, 3, 4, 5, 6, 7, 121, 122, 123, 124, 125, 126, 127];

    struct SearchConfigFixture {
        _root: CString,
        _table_id: CString,
        config: LanceNamespaceSearchConfig,
    }

    impl SearchConfigFixture {
        fn new(k: u64) -> Self {
            assert_eq!(std::mem::size_of::<LanceNamespaceSearchConfig>(), 128);
            let root = CString::new("/nonexistent").unwrap();
            let table_id = CString::new("events").unwrap();
            Self {
                config: LanceNamespaceSearchConfig {
                    namespace_kind: NamespaceKind::Directory as u8,
                    root: root.as_ptr(),
                    option_keys: std::ptr::null(),
                    option_values: std::ptr::null(),
                    options_len: 0,
                    endpoint: std::ptr::null(),
                    table_id: table_id.as_ptr(),
                    bearer_token: std::ptr::null(),
                    api_key: std::ptr::null(),
                    delimiter: std::ptr::null(),
                    headers_tsv: std::ptr::null(),
                    columns: std::ptr::null(),
                    columns_len: 0,
                    filter: std::ptr::null(),
                    k,
                    prefilter: 0,
                },
                _root: root,
                _table_id: table_id,
            }
        }

        fn stamp_padding(mut self) -> Self {
            let bytes = std::ptr::addr_of_mut!(self.config).cast::<u8>();
            for offset in SEARCH_CONFIG_PADDING {
                unsafe { std::ptr::write(bytes.add(offset), 0xFF) };
            }
            self
        }

        fn with_k(mut self, k: u64) -> Self {
            self.config.k = k;
            self
        }
    }

    fn stamped_padding(value: &LanceNamespaceSearchConfig) -> usize {
        let bytes = std::ptr::from_ref(value).cast::<u8>();
        SEARCH_CONFIG_PADDING
            .into_iter()
            .filter(|offset| unsafe { *bytes.add(*offset) } == 0xFF)
            .count()
    }

    #[test]
    fn a_padded_search_config_reads_only_its_initialised_bytes() {
        let fixture = SearchConfigFixture::new(10).stamp_padding();
        assert_eq!(stamped_padding(&fixture.config), 14);
        let read = unsafe { LanceNamespaceSearchConfig::read(std::ptr::from_ref(&fixture.config)) };
        assert_eq!(fixture.config.namespace_kind, read.namespace_kind);
        assert_eq!(fixture.config.root, read.root);
        assert_eq!(fixture.config.option_keys, read.option_keys);
        assert_eq!(fixture.config.option_values, read.option_values);
        assert_eq!(fixture.config.options_len, read.options_len);
        assert_eq!(fixture.config.endpoint, read.endpoint);
        assert_eq!(fixture.config.table_id, read.table_id);
        assert_eq!(fixture.config.bearer_token, read.bearer_token);
        assert_eq!(fixture.config.api_key, read.api_key);
        assert_eq!(fixture.config.delimiter, read.delimiter);
        assert_eq!(fixture.config.headers_tsv, read.headers_tsv);
        assert_eq!(fixture.config.columns, read.columns);
        assert_eq!(fixture.config.columns_len, read.columns_len);
        assert_eq!(fixture.config.filter, read.filter);
        assert_eq!(fixture.config.k, read.k);
        assert_eq!(fixture.config.prefilter, read.prefilter);
        assert_eq!(
            stamped_padding(&read),
            0,
            "the padding bytes do not reach the returned struct"
        );
    }

    #[test]
    fn parse_config_reports_a_null_namespace_search_config() {
        let Err(err) = (unsafe { parse_config(std::ptr::null()) }) else {
            panic!("a null config must fail");
        };
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "namespace search config is null");
    }

    #[test]
    fn parse_config_reports_a_k_outside_the_i32_range_after_stamped_padding() {
        for k in [0u64, i32::MAX as u64 + 1, u64::MAX] {
            let fixture = SearchConfigFixture::new(10).with_k(k).stamp_padding();
            let Err(err) = (unsafe { parse_config(std::ptr::from_ref(&fixture.config)) }) else {
                panic!("k = {k} must fail");
            };
            assert!(matches!(err.code, ErrorCode::InvalidArgument));
            assert_eq!(err.message, "k must be in the range 1..=i32::MAX");
        }
    }
}
