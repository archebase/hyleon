use std::ffi::{c_char, c_void, CString};
use std::ptr;
use std::sync::Arc;

use lance::dataset::builder::DatasetBuilder;
use lance_core::Error as LanceError;
use lance_namespace::models::{DropTableRequest, ListTablesRequest};
use lance_namespace::LanceNamespace;
use lance_namespace_impls::DirectoryNamespaceBuilder;

use crate::error::ErrorCode;
use crate::runtime;

use super::output::{to_c_handle_with_string_out, to_c_owned_string, to_c_status};
use super::types::DatasetHandle;
use super::util::{
    cstr_to_str, dataset_error_code, join_list_lines, optional_session_handle,
    parse_storage_options, runtime_error, FfiError, FfiResult,
};

fn dir_namespace_list_tables_inner(
    root: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> FfiResult<Vec<String>> {
    let root = unsafe { cstr_to_str(root, "root")? };
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len) }?;

    let tables = runtime::block_on(async move {
        let mut builder = DirectoryNamespaceBuilder::new(root).manifest_enabled(false);
        if !storage_options.is_empty() {
            builder = builder.storage_options(storage_options);
        }
        let namespace = builder.build().await.map_err(|err| {
            FfiError::new(
                ErrorCode::DirNamespaceListTables,
                format!("dir namespace build '{root}': {err}"),
            )
        })?;

        let mut req = ListTablesRequest::new();
        req.id = Some(Vec::new());
        let resp = namespace.list_tables(req).await.map_err(|err| {
            FfiError::new(
                ErrorCode::DirNamespaceListTables,
                format!("dir namespace list_tables '{root}': {err}"),
            )
        })?;
        Ok::<_, FfiError>(resp.tables)
    })
    .map_err(runtime_error)??;

    Ok(tables)
}

fn list_tables_payload(tables: &[String]) -> FfiResult<CString> {
    join_list_lines(tables, "dir namespace list_tables")
}

#[no_mangle]
pub unsafe extern "C" fn lance_dir_namespace_list_tables(
    root: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> *const c_char {
    ffi_guard!({
        let result = dir_namespace_list_tables_inner(root, option_keys, option_values, options_len)
            .and_then(|tables| list_tables_payload(&tables));
        to_c_owned_string(result)
    })
}

fn open_dataset_in_dir_namespace_inner(
    root: *const c_char,
    table_name: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
) -> FfiResult<(DatasetHandle, String)> {
    let root = unsafe { cstr_to_str(root, "root")? }
        .trim_end_matches('/')
        .to_string();
    let table_name = unsafe { cstr_to_str(table_name, "table_name")? };
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
    let session = unsafe { optional_session_handle(session)? };

    let dataset = runtime::block_on(async {
        let mut ns_builder = DirectoryNamespaceBuilder::new(&root).manifest_enabled(false);
        if !storage_options.is_empty() {
            ns_builder = ns_builder.storage_options(storage_options.clone());
        }
        let namespace = ns_builder.build().await.map_err(|err| {
            FfiError::new(
                ErrorCode::DatasetOpen,
                format!("dir namespace build '{root}': {err}"),
            )
        })?;
        let mut builder =
            DatasetBuilder::from_namespace(Arc::new(namespace), vec![table_name.to_string()])
                .await
                .map_err(|err| {
                    FfiError::new(
                        dataset_error_code(&err, ErrorCode::DatasetOpen),
                        format!("dir namespace describe '{root}/{table_name}': {err}"),
                    )
                })?;
        if !storage_options.is_empty() {
            builder = builder.with_storage_options(storage_options);
        }
        if let Some(session) = session {
            builder = builder.with_session(session);
        }
        builder.load().await.map_err(|err| {
            FfiError::new(
                dataset_error_code(&err, ErrorCode::DatasetOpen),
                format!("dir namespace dataset open: {err}"),
            )
        })
    })
    .map_err(runtime_error)??;

    let table_uri = dataset.uri().to_string();
    Ok((DatasetHandle::new(Arc::new(dataset)), table_uri))
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_in_dir_namespace(
    root: *const c_char,
    table_name: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    out_table_uri: *mut *mut c_char,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle_with_string_out(out_table_uri, "dir namespace dataset table uri", || {
            open_dataset_in_dir_namespace_inner(
                root,
                table_name,
                option_keys,
                option_values,
                options_len,
                ptr::null_mut(),
            )
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_open_dataset_in_dir_namespace_with_session(
    root: *const c_char,
    table_name: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    session: *mut c_void,
    out_table_uri: *mut *mut c_char,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle_with_string_out(out_table_uri, "dir namespace dataset table uri", || {
            open_dataset_in_dir_namespace_inner(
                root,
                table_name,
                option_keys,
                option_values,
                options_len,
                session,
            )
        })
    })
}

fn dir_namespace_drop_table_inner(
    root: *const c_char,
    table_name: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> FfiResult<()> {
    let root = unsafe { cstr_to_str(root, "root")? };
    let table_name = unsafe { cstr_to_str(table_name, "table_name")? };
    let storage_options =
        unsafe { parse_storage_options(option_keys, option_values, options_len) }?;

    runtime::block_on(async move {
        let mut builder = DirectoryNamespaceBuilder::new(root).manifest_enabled(false);
        if !storage_options.is_empty() {
            builder = builder.storage_options(storage_options);
        }
        let namespace = builder.build().await.map_err(|err| {
            FfiError::new(
                ErrorCode::DirNamespaceDropTable,
                format!("dir namespace build '{root}': {err}"),
            )
        })?;

        let mut req = DropTableRequest::new();
        req.id = Some(vec![table_name.to_string()]);

        match namespace.drop_table(req).await {
            Ok(_) | Err(LanceError::NotFound { .. }) => Ok(()),
            Err(err) => Err(FfiError::new(
                ErrorCode::DirNamespaceDropTable,
                format!("dir namespace drop_table '{root}/{table_name}': {err}"),
            )),
        }
    })
    .map_err(runtime_error)?
}

#[no_mangle]
pub unsafe extern "C" fn lance_dir_namespace_drop_table(
    root: *const c_char,
    table_name: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        to_c_status(dir_namespace_drop_table_inner(
            root,
            table_name,
            option_keys,
            option_values,
            options_len,
        ))
    })
}

#[cfg(test)]
mod tests {
    use super::super::test_support::temp_dir;
    use super::*;

    fn open_code(root: &std::path::Path, table_name: &str) -> Result<i32, std::ffi::NulError> {
        let root = CString::new(root.to_string_lossy().into_owned())?;
        let table_name = CString::new(table_name)?;
        let mut uri: *mut c_char = std::ptr::null_mut();
        let dataset = unsafe {
            lance_open_dataset_in_dir_namespace(
                root.as_ptr(),
                table_name.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                std::ptr::addr_of_mut!(uri),
            )
        };
        assert!(dataset.is_null(), "opening '{table_name:?}' succeeded");
        assert!(uri.is_null());
        Ok(crate::error::lance_last_error_code())
    }

    #[test]
    fn test_open_in_dir_namespace_reports_a_leftover_as_not_found(
    ) -> Result<(), Box<dyn std::error::Error>> {
        let root = temp_dir("ffi-dir-ns");
        std::fs::create_dir_all(root.join("empty.lance"))?;
        let junk = root.join("junk.lance");
        std::fs::create_dir_all(&junk)?;
        std::fs::write(junk.join("notes.txt"), "not a dataset")?;
        let not_found = ErrorCode::DatasetNotFound as i32;

        assert_eq!(open_code(&root, "absent")?, not_found);
        assert_eq!(open_code(&root, "empty")?, not_found);
        assert_eq!(open_code(&root, "junk")?, not_found);

        let _ = std::fs::remove_dir_all(root);
        Ok(())
    }

    #[test]
    fn list_payload_rejects_names_the_line_protocol_cannot_carry() {
        let tables = vec!["first.lance".to_string(), "a\nb.lance".to_string()];
        let err = list_tables_payload(&tables).expect_err("the payload must be rejected");
        assert_eq!(err.code as i32, ErrorCode::InvalidArgument as i32);
        assert!(
            err.message.contains("dir namespace list_tables"),
            "{}",
            err.message
        );
        assert!(err.message.contains("item 2"), "{}", err.message);
    }

    fn list_dir(root: &CString) -> Result<Vec<u8>, i32> {
        let ptr = unsafe {
            lance_dir_namespace_list_tables(root.as_ptr(), std::ptr::null(), std::ptr::null(), 0)
        };
        if ptr.is_null() {
            return Err(crate::error::lance_last_error_code());
        }
        let bytes = unsafe { std::ffi::CStr::from_ptr(ptr) }.to_bytes().to_vec();
        unsafe { crate::error::lance_free_string(ptr) };
        Ok(bytes)
    }

    #[test]
    fn list_export_rejects_an_empty_table_name() {
        let root = temp_dir("ffi-dir-ns-list");
        std::fs::create_dir_all(root.join("plain.lance")).unwrap();
        let root_c = CString::new(root.to_str().unwrap().to_string()).unwrap();
        assert_eq!(
            list_dir(&root_c).expect("a clean listing converts"),
            b"plain"
        );

        std::fs::create_dir_all(root.join(".lance")).unwrap();
        let code = list_dir(&root_c).expect_err("an empty table name must fail the listing");
        assert_eq!(code, ErrorCode::InvalidArgument as i32);

        let _ = std::fs::remove_dir_all(root);
    }
}
