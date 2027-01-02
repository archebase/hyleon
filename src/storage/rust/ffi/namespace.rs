use std::ffi::{c_char, c_void, CString};
use std::sync::Arc;

use arrow::ffi::FFI_ArrowSchema;
use lance::dataset::builder::DatasetBuilder;
use lance_core::Error as LanceError;

use lance_namespace::models::{
    DeclareTableRequest, DescribeTableRequest, DropTableRequest, ListTablesRequest,
};
use lance_namespace::schema::convert_json_arrow_schema;
use lance_namespace::LanceNamespace;
use lance_namespace_impls::RestNamespace;

use crate::error::ErrorCode;
use crate::runtime;

use super::outcome;
use super::output::{
    to_c_handle_with_string_out, to_c_owned_string, to_c_status, to_c_status_with_string_out,
    to_c_status_with_two_string_outs,
};
use super::types::DatasetHandle;
use super::util::{
    cstr_to_str, dataset_error_code, join_list_lines, optional_session_handle, runtime_error,
    schema_to_ffi_arrow_schema, write_out, EmptyField, FfiError, FfiResult, FieldRows, NullOut,
    RestNamespaceParams, RowEnding, TSV_FIELD_RULE,
};

fn storage_options_to_tsv(
    storage_options: std::collections::HashMap<String, String>,
    export: &str,
) -> FfiResult<String> {
    let mut items: Vec<(String, String)> = storage_options.into_iter().collect();
    items.sort_by(|(a, _), (b, _)| a.cmp(b));
    let mut rows = FieldRows::new(
        export,
        TSV_FIELD_RULE,
        EmptyField::Allowed,
        RowEnding::Separated,
    );
    for (key, value) in items {
        rows.push_key_value(&key, &value)?;
    }
    Ok(rows.finish())
}

const MAX_LIST_TABLES_PAGES: usize = 1024;

struct ListTablesPager {
    seen_tokens: std::collections::HashSet<String>,
    pages: usize,
    max_pages: usize,
}

impl ListTablesPager {
    fn new(max_pages: usize) -> Self {
        Self {
            seen_tokens: std::collections::HashSet::new(),
            pages: 0,
            max_pages,
        }
    }

    fn begin_page(&mut self) -> FfiResult<()> {
        if self.pages >= self.max_pages {
            return Err(FfiError::new(
                ErrorCode::NamespaceListTables,
                format!(
                    "namespace list_tables: the server exceeded the {} page limit",
                    self.max_pages
                ),
            ));
        }
        self.pages += 1;
        Ok(())
    }

    fn next_page_token(&mut self, token: Option<String>) -> FfiResult<Option<String>> {
        let token = match token {
            Some(token) if !token.is_empty() => token,
            _ => return Ok(None),
        };
        if !self.seen_tokens.insert(token.clone()) {
            return Err(FfiError::new(
                ErrorCode::NamespaceListTables,
                "namespace list_tables: the server repeated a page token".to_string(),
            ));
        }
        Ok(Some(token))
    }
}

fn list_tables_inner(
    endpoint: *const c_char,
    namespace_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<Vec<String>> {
    let endpoint = unsafe { cstr_to_str(endpoint, "endpoint")? };
    let namespace_id = unsafe { cstr_to_str(namespace_id, "namespace_id")? };
    let namespace = unsafe {
        RestNamespaceParams::from_cstr(endpoint, bearer_token, api_key, delimiter, headers_tsv)?
    }
    .build_namespace();

    let tables = runtime::block_on(async move {
        let mut out = Vec::new();
        let mut page_token: Option<String> = None;
        let mut pager = ListTablesPager::new(MAX_LIST_TABLES_PAGES);
        loop {
            pager.begin_page()?;
            let mut req = ListTablesRequest::new();
            req.id = Some(if namespace_id.is_empty() {
                Vec::new()
            } else {
                vec![namespace_id.to_string()]
            });
            req.page_token = page_token.clone();
            req.limit = Some(1000);
            let resp = namespace.list_tables(req).await.map_err(|err| {
                FfiError::new(
                    ErrorCode::NamespaceListTables,
                    format!("namespace list_tables: {err}"),
                )
            })?;
            out.extend(resp.tables);
            match pager.next_page_token(resp.page_token)? {
                Some(token) => page_token = Some(token),
                None => break,
            }
        }
        Ok::<_, FfiError>(out)
    })
    .map_err(runtime_error)??;

    Ok(tables)
}

fn list_tables_payload(tables: &[String]) -> FfiResult<CString> {
    join_list_lines(tables, "namespace list_tables")
}

#[no_mangle]
pub unsafe extern "C" fn lance_namespace_list_tables(
    endpoint: *const c_char,
    namespace_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> *const c_char {
    ffi_guard!({
        let result = list_tables_inner(
            endpoint,
            namespace_id,
            bearer_token,
            api_key,
            delimiter,
            headers_tsv,
        )
        .and_then(|tables| list_tables_payload(&tables));
        to_c_owned_string(result)
    })
}

fn describe_table_info_inner(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<(String, String)> {
    let (table_id, namespace) = unsafe {
        table_namespace(
            endpoint,
            table_id,
            bearer_token,
            api_key,
            delimiter,
            headers_tsv,
        )?
    };

    let (location, storage_options_tsv) = runtime::block_on(async move {
        let mut req = DescribeTableRequest::new();
        req.id = Some(vec![table_id.clone()]);
        req.with_table_uri = Some(true);
        let resp = namespace.describe_table(req).await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, ErrorCode::NamespaceDescribeTableInfo),
                format!("namespace describe_table: {err}"),
            )
        })?;
        let location = resp.table_uri.or(resp.location).ok_or_else(|| {
            FfiError::new(
                ErrorCode::NamespaceDescribeTableInfo,
                "namespace describe_table: missing location and table_uri",
            )
        })?;
        let storage_options_tsv = storage_options_to_tsv(
            resp.storage_options.unwrap_or_default(),
            "namespace describe_table storage options",
        )?;
        Ok::<_, FfiError>((location, storage_options_tsv))
    })
    .map_err(runtime_error)??;

    Ok((location, storage_options_tsv))
}

unsafe fn table_namespace(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<(String, RestNamespace)> {
    let endpoint = unsafe { cstr_to_str(endpoint, "endpoint")? };
    let table_id = unsafe { cstr_to_str(table_id, "table_id")? };
    let namespace = unsafe {
        RestNamespaceParams::from_cstr(endpoint, bearer_token, api_key, delimiter, headers_tsv)?
    }
    .build_namespace();
    Ok((table_id.to_string(), namespace))
}

#[no_mangle]
pub unsafe extern "C" fn lance_namespace_describe_table(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    out_location: *mut *mut c_char,
    out_storage_options_tsv: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_two_string_outs(
            out_location,
            out_storage_options_tsv,
            "namespace describe_table location",
            "namespace describe_table storage options",
            || {
                describe_table_info_inner(
                    endpoint,
                    table_id,
                    bearer_token,
                    api_key,
                    delimiter,
                    headers_tsv,
                )
            },
        )
    })
}

fn create_empty_table_inner(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<(String, String)> {
    let (table_id, namespace) = unsafe {
        table_namespace(
            endpoint,
            table_id,
            bearer_token,
            api_key,
            delimiter,
            headers_tsv,
        )?
    };

    let (location, storage_options_tsv) = runtime::block_on(async move {
        let mut req = DeclareTableRequest::new();
        req.id = Some(vec![table_id.clone()]);
        let resp = namespace.declare_table(req).await.map_err(|err| {
            FfiError::new(
                ErrorCode::NamespaceCreateEmptyTable,
                format!("namespace declare_table: {err}"),
            )
        })?;
        let location = resp.location.ok_or_else(|| {
            FfiError::new(
                ErrorCode::NamespaceCreateEmptyTable,
                "namespace declare_table: missing location",
            )
        })?;
        let storage_options_tsv = storage_options_to_tsv(
            resp.storage_options.unwrap_or_default(),
            "namespace declare_table storage options",
        )?;
        Ok::<_, FfiError>((location, storage_options_tsv))
    })
    .map_err(runtime_error)??;

    Ok((location, storage_options_tsv))
}

#[no_mangle]
pub unsafe extern "C" fn lance_namespace_create_empty_table(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    out_location: *mut *mut c_char,
    out_storage_options_tsv: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_two_string_outs(
            out_location,
            out_storage_options_tsv,
            "namespace create_empty_table location",
            "namespace create_empty_table storage options",
            || {
                create_empty_table_inner(
                    endpoint,
                    table_id,
                    bearer_token,
                    api_key,
                    delimiter,
                    headers_tsv,
                )
            },
        )
    })
}

fn drop_table_inner(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<()> {
    let endpoint = unsafe { cstr_to_str(endpoint, "endpoint")? };
    let table_id = unsafe { cstr_to_str(table_id, "table_id")? };
    let namespace = unsafe {
        RestNamespaceParams::from_cstr(endpoint, bearer_token, api_key, delimiter, headers_tsv)?
    }
    .build_namespace();

    runtime::block_on(async move {
        let mut req = DropTableRequest::new();
        req.id = Some(vec![table_id.to_string()]);
        match namespace.drop_table(req).await {
            Ok(_) | Err(LanceError::NotFound { .. }) => Ok(()),
            Err(err) => Err(FfiError::new(
                ErrorCode::NamespaceDropTable,
                format!("namespace drop_table '{table_id}': {err}"),
            )),
        }
    })
    .map_err(runtime_error)?
}

#[no_mangle]
pub unsafe extern "C" fn lance_namespace_drop_table(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> i32 {
    ffi_guard!({
        to_c_status(drop_table_inner(
            endpoint,
            table_id,
            bearer_token,
            api_key,
            delimiter,
            headers_tsv,
        ))
    })
}

fn describe_table_with_schema_inner(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
) -> FfiResult<String> {
    let endpoint = unsafe { cstr_to_str(endpoint, "endpoint")? };
    let table_id = unsafe { cstr_to_str(table_id, "table_id")? };
    let namespace = unsafe {
        RestNamespaceParams::from_cstr(endpoint, bearer_token, api_key, delimiter, headers_tsv)?
    }
    .build_namespace();

    let schema_json = runtime::block_on(async move {
        let mut req = DescribeTableRequest::new();
        req.id = Some(vec![table_id.to_string()]);
        req.with_table_uri = Some(true);
        req.load_detailed_metadata = Some(true);
        let resp = namespace.describe_table(req).await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, ErrorCode::NamespaceDescribeTable),
                format!("namespace describe_table: {err}"),
            )
        })?;

        let schema = resp.schema.ok_or_else(|| {
            FfiError::new(
                ErrorCode::NamespaceDescribeTable,
                "namespace describe_table: missing schema in response",
            )
        })?;

        serde_json::to_string(&schema).map_err(|err| {
            FfiError::new(
                ErrorCode::SchemaExport,
                format!("failed to serialize schema: {err}"),
            )
        })
    })
    .map_err(runtime_error)??;

    Ok(schema_json)
}

#[no_mangle]
pub unsafe extern "C" fn lance_namespace_describe_table_with_schema(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    out_schema_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(
            out_schema_json,
            "namespace describe_table schema json",
            || {
                describe_table_with_schema_inner(
                    endpoint,
                    table_id,
                    bearer_token,
                    api_key,
                    delimiter,
                    headers_tsv,
                )
            },
        )
    })
}

fn open_dataset_in_namespace_inner(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    session: *mut c_void,
) -> FfiResult<(DatasetHandle, String)> {
    let endpoint = unsafe { cstr_to_str(endpoint, "endpoint")? };
    let table_id = unsafe { cstr_to_str(table_id, "table_id")? };
    let namespace = unsafe {
        RestNamespaceParams::from_cstr(endpoint, bearer_token, api_key, delimiter, headers_tsv)?
    }
    .build_namespace();
    let session = unsafe { optional_session_handle(session)? };

    let (dataset, table_uri) = runtime::block_on(async move {
        let mut builder =
            DatasetBuilder::from_namespace(Arc::new(namespace), vec![table_id.to_string()])
                .await
                .map_err(|err| {
                    FfiError::new(
                        dataset_error_code(&err, ErrorCode::NamespaceDescribeTable),
                        format!("namespace describe_table: {err}"),
                    )
                })?;
        if let Some(session) = session {
            builder = builder.with_session(session);
        }
        let dataset = builder.load().await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, ErrorCode::DatasetOpen),
                format!("namespace dataset open: {err}"),
            )
        })?;
        let table_uri = dataset.uri().to_string();
        Ok::<_, FfiError>((Arc::new(dataset), table_uri))
    })
    .map_err(runtime_error)??;

    Ok((DatasetHandle::new(dataset), table_uri))
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_in_namespace_with_session(
    endpoint: *const c_char,
    table_id: *const c_char,
    bearer_token: *const c_char,
    api_key: *const c_char,
    delimiter: *const c_char,
    headers_tsv: *const c_char,
    session: *mut c_void,
    out_table_uri: *mut *mut c_char,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle_with_string_out(out_table_uri, "namespace dataset table uri", || {
            open_dataset_in_namespace_inner(
                endpoint,
                table_id,
                bearer_token,
                api_key,
                delimiter,
                headers_tsv,
                session,
            )
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_json_arrow_schema_to_c(
    json_schema: *const c_char,
    out_schema: *mut FFI_ArrowSchema,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<()> {
            outcome::require_out::<FFI_ArrowSchema>(out_schema, "out_schema")?;
            let json_str = unsafe { cstr_to_str(json_schema, "json_schema")? };
            let json_arrow: lance_namespace::models::JsonArrowSchema =
                serde_json::from_str(json_str).map_err(|err| {
                    FfiError::new(
                        ErrorCode::SchemaExport,
                        format!("failed to parse JSON arrow schema: {err}"),
                    )
                })?;
            let arrow_schema = convert_json_arrow_schema(&json_arrow).map_err(|err| {
                FfiError::new(
                    ErrorCode::SchemaExport,
                    format!("failed to convert JSON arrow schema: {err}"),
                )
            })?;
            let ffi_schema = schema_to_ffi_arrow_schema(&arrow_schema)?;
            write_out(out_schema, ffi_schema, "out_schema", NullOut::Rejects)
        })();

        to_c_status(result)
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_null_out_schema() {
        let json_schema = CString::new("{}").unwrap();
        let out_schema = std::ptr::null_mut();
        let rc = unsafe { lance_json_arrow_schema_to_c(json_schema.as_ptr(), out_schema) };

        assert_eq!(rc, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
    }

    #[test]
    fn list_payload_rejects_names_the_line_protocol_cannot_carry() {
        let tables = vec!["first.lance".to_string(), "a\nb.lance".to_string()];
        let err = list_tables_payload(&tables).expect_err("the payload must be rejected");
        assert_eq!(err.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            err.message.contains("namespace list_tables"),
            "{}",
            err.message
        );
        assert!(err.message.contains("item 2"), "{}", err.message);
    }

    fn options(pairs: &[(&str, &str)]) -> std::collections::HashMap<String, String> {
        pairs
            .iter()
            .map(|(key, value)| (key.to_string(), value.to_string()))
            .collect()
    }

    #[test]
    fn storage_options_tsv_keeps_separator_free_options() {
        let tsv = storage_options_to_tsv(
            options(&[
                ("aws_endpoint", "https://s3.example.com/bucket/path==x"),
                ("aws_region", "us-east-1"),
                ("aws_session_token", ""),
            ]),
            "namespace describe_table storage options",
        )
        .expect("separator-free options convert");

        assert_eq!(
            tsv,
            "aws_endpoint\thttps://s3.example.com/bucket/path==x\naws_region\tus-east-1\naws_session_token\t"
        );
        assert_eq!(
            storage_options_to_tsv(
                std::collections::HashMap::new(),
                "namespace describe_table storage options"
            )
            .expect("an empty map converts"),
            ""
        );
    }

    #[test]
    fn storage_options_tsv_rejects_a_newline_in_the_key() {
        let err = storage_options_to_tsv(
            options(&[("line1\nline2", "value")]),
            "namespace declare_table storage options",
        )
        .expect_err("a newline in the key must fail");

        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(
            err.message
                .contains("namespace declare_table storage options"),
            "{}",
            err.message
        );
        assert!(err.message.contains("offset 5"), "{}", err.message);
    }

    #[test]
    fn storage_options_tsv_rejects_an_embedded_nul() {
        for pairs in [[("a\0b", "value")], [("key", "a\0b")]] {
            let err =
                storage_options_to_tsv(options(&pairs), "namespace describe_table storage options")
                    .expect_err("an embedded NUL must fail");

            assert!(matches!(err.code, ErrorCode::Utf8));
            assert!(
                err.message
                    .contains("namespace describe_table storage options"),
                "{}",
                err.message
            );
            assert!(err.message.contains("offset 1"), "{}", err.message);
        }
    }

    fn paginate(max_pages: usize, responses: &[Option<&str>]) -> FfiResult<usize> {
        let mut pager = ListTablesPager::new(max_pages);
        let mut fetched = 0;
        for response in responses {
            pager.begin_page()?;
            fetched += 1;
            if pager
                .next_page_token(response.map(str::to_string))?
                .is_none()
            {
                return Ok(fetched);
            }
        }
        Ok(fetched)
    }

    #[test]
    fn list_pages_follow_the_tokens_to_the_last_page() {
        assert_eq!(
            paginate(8, &[Some("page-1"), None]).expect("two pages fit the limit"),
            2
        );
        assert_eq!(
            paginate(8, &[Some("page-1"), Some("page-2"), Some("")])
                .expect("an empty token ends the listing"),
            3
        );
        assert_eq!(
            paginate(8, &[None]).expect("a single page fits the limit"),
            1
        );
    }

    #[test]
    fn list_pages_reject_a_repeated_token() {
        let err =
            paginate(8, &[Some("page-1"), Some("page-1")]).expect_err("a repeated token must fail");

        assert!(matches!(err.code, ErrorCode::NamespaceListTables));
        assert!(
            err.message.contains("repeated a page token"),
            "{}",
            err.message
        );
    }

    #[test]
    fn list_pages_reject_a_runaway_server() {
        let err = paginate(2, &[Some("page-1"), Some("page-2"), Some("page-3")])
            .expect_err("a server that never stops must fail");

        assert!(matches!(err.code, ErrorCode::NamespaceListTables));
        assert!(err.message.contains("page limit"), "{}", err.message);
        assert!(err.message.contains('2'), "{}", err.message);
    }
}
