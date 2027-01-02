use std::ffi::{c_char, c_void};

use crate::error::ErrorCode;

use super::output::to_c_owned_string;
use super::util::{
    canonicalize_lance_field_path, cstr_to_str, to_c_string_checked, EmptyField, FfiError,
    FfiResult, FieldRows, RowEnding, TSV_FIELD_RULE,
};

const fn metadata_rows(export: &str) -> FieldRows<'_> {
    FieldRows::new(
        export,
        TSV_FIELD_RULE,
        EmptyField::Allowed,
        RowEnding::Terminated,
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_table_metadata(dataset: *mut c_void) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            dataset_list_kv_inner(dataset, "metadata")
                .and_then(|rows| to_c_string_checked(&rows, "lance_dataset_list_table_metadata")),
        )
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_schema_metadata(dataset: *mut c_void) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            dataset_list_kv_inner(dataset, "schema_metadata")
                .and_then(|rows| to_c_string_checked(&rows, "lance_dataset_list_schema_metadata")),
        )
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_dataset_list_field_metadata(
    dataset: *mut c_void,
    field_path: *const c_char,
) -> *const c_char {
    ffi_guard!({
        to_c_owned_string(
            dataset_list_field_metadata_inner(dataset, field_path)
                .and_then(|rows| to_c_string_checked(&rows, "lance_dataset_list_field_metadata")),
        )
    })
}

fn dataset_list_field_metadata_inner(
    dataset: *mut c_void,
    field_path: *const c_char,
) -> FfiResult<String> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let ds = (*handle.dataset).clone();
    let field_path = unsafe { cstr_to_str(field_path, "field_path")? };

    let field_path = canonicalize_lance_field_path(ds.schema(), field_path, "field_path")
        .map_err(|err| FfiError::new(ErrorCode::DatasetListKeyValues, err.message))?;
    let field = ds.schema().field(field_path.as_str()).ok_or_else(|| {
        FfiError::new(
            ErrorCode::DatasetListKeyValues,
            format!("field not found: '{field_path}'"),
        )
    })?;
    let mut rows = metadata_rows("lance_dataset_list_field_metadata");
    for (key, value) in &field.metadata {
        rows.push_key_value(key, value)?;
    }
    Ok(rows.finish())
}

fn dataset_list_kv_inner(dataset: *mut c_void, which: &'static str) -> FfiResult<String> {
    let handle = unsafe { super::util::dataset_handle(dataset)? };
    let ds = (*handle.dataset).clone();

    match which {
        "metadata" => {
            let mut rows = metadata_rows("lance_dataset_list_table_metadata");
            for (key, value) in ds.metadata() {
                rows.push_key_value(key, value)?;
            }
            Ok(rows.finish())
        }
        "schema_metadata" => {
            let mut rows = metadata_rows("lance_dataset_list_schema_metadata");
            for (key, value) in &ds.schema().metadata {
                rows.push_key_value(key, value)?;
            }
            Ok(rows.finish())
        }
        _ => Err(FfiError::new(ErrorCode::InvalidArgument, "unknown kv type")),
    }
}

#[cfg(test)]
mod tests {
    use std::ffi::CString;

    use crate::error::{
        clear_last_error, lance_last_error_code, lance_last_error_message, ErrorCode,
    };

    use super::super::dataset::lance_close_dataset;
    use super::super::schema_evolution::lance_dataset_update_table_metadata;
    use super::super::schema_evolution::tests::{take_string, write_dataset};
    use super::{lance_dataset_list_table_metadata, metadata_rows};

    #[test]
    fn tsv_row_keeps_separator_free_key_and_value() {
        let mut rows = metadata_rows("lance_dataset_list_table_metadata");
        rows.push_key_value("owner", "eric").expect("row appends");

        assert_eq!(rows.finish(), "owner\teric\n");
    }

    #[test]
    fn tsv_row_writes_an_empty_value_as_a_row() {
        let mut rows = metadata_rows("lance_dataset_list_table_metadata");
        rows.push_key_value("owner", "")
            .expect("an empty value still writes a row");

        assert_eq!(rows.finish(), "owner\t\n");
    }

    #[test]
    fn tsv_row_rejects_a_tab_in_the_key() {
        let mut rows = metadata_rows("lance_dataset_list_field_metadata");
        let err = rows
            .push_key_value("owner\tname", "value")
            .expect_err("a tab in the key must fail");

        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(
            err.message.contains("lance_dataset_list_field_metadata"),
            "{}",
            err.message
        );
        assert!(err.message.contains("'owner\tname'"), "{}", err.message);
        assert!(err.message.contains("offset 5"), "{}", err.message);
        assert!(rows.finish().is_empty());
    }

    #[test]
    fn tsv_row_rejects_a_newline_in_the_value() {
        let mut rows = metadata_rows("lance_dataset_list_table_metadata");
        let err = rows
            .push_key_value("comment", "line1\nline2")
            .expect_err("a newline in the value must fail");

        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(
            err.message.contains("lance_dataset_list_table_metadata"),
            "{}",
            err.message
        );
        assert!(err.message.contains("'comment'"), "{}", err.message);
        assert!(err.message.contains("offset 5"), "{}", err.message);
        assert!(rows.finish().is_empty());
    }

    #[test]
    fn tsv_row_rejects_a_tab_in_the_value() {
        let mut rows = metadata_rows("lance_dataset_list_schema_metadata");
        let err = rows
            .push_key_value("constraints", "a\tb")
            .expect_err("a tab in the value must fail");

        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(
            err.message.contains("lance_dataset_list_schema_metadata"),
            "{}",
            err.message
        );
        assert!(err.message.contains("'constraints'"), "{}", err.message);
        assert!(err.message.contains("offset 1"), "{}", err.message);
        assert!(rows.finish().is_empty());
    }

    #[test]
    fn tsv_row_rejects_an_embedded_nul() {
        let mut rows = metadata_rows("lance_dataset_list_field_metadata");
        let err = rows
            .push_key_value("idx_name", "a\0b")
            .expect_err("an embedded NUL must fail");

        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(
            err.message.contains("lance_dataset_list_field_metadata"),
            "{}",
            err.message
        );
        assert!(err.message.contains("'idx_name'"), "{}", err.message);
        assert!(err.message.contains("offset 1"), "{}", err.message);
        assert!(rows.finish().is_empty());
    }

    #[test]
    fn list_table_metadata_rejects_a_newline_in_a_value() {
        let (dir, handle) = write_dataset("hyleon-ffi-table-metadata-tsv");
        let key = CString::new("owner").unwrap();
        let value = CString::new("line1\nline2").unwrap();
        let rc =
            unsafe { lance_dataset_update_table_metadata(handle, key.as_ptr(), value.as_ptr()) };
        assert_eq!(rc, 0);

        clear_last_error();
        let rows = unsafe { lance_dataset_list_table_metadata(handle) };
        assert!(rows.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = take_string(lance_last_error_message());
        assert!(
            message.contains("lance_dataset_list_table_metadata"),
            "{message}"
        );
        assert!(message.contains("'owner'"), "{message}");
        assert!(message.contains("offset 5"), "{message}");

        unsafe { lance_close_dataset(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }
}
