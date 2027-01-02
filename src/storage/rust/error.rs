use std::cell::RefCell;
use std::ffi::{c_char, CString};
use std::ptr;

use crate::error_text;
use crate::ffi::guard::ffi_guard;

#[repr(i32)]
#[derive(Clone, Copy, Debug)]
pub enum ErrorCode {
    InvalidArgument = 1,
    Utf8 = 2,
    Runtime = 3,

    DatasetOpen = 4,
    DatasetCountRows = 5,
    FragmentScan = 6,

    StreamCreate = 7,
    StreamNext = 8,
    SchemaExport = 9,
    BatchExport = 10,

    KnnSchema = 11,
    KnnStreamCreate = 12,
    ExplainPlan = 13,
    FtsSchema = 14,
    FtsStreamCreate = 15,
    DatasetScan = 16,
    HybridStreamCreate = 17,

    DatasetWriteOpen = 18,
    DatasetWriteBatch = 19,
    DatasetWriteFinish = 20,

    NamespaceListTables = 21,
    NamespaceDescribeTable = 22,
    DirNamespaceListTables = 23,
    DatasetWriteFinishUncommitted = 24,
    DatasetCommitTransaction = 25,
    DirNamespaceDropTable = 26,

    DatasetDelete = 27,
    DatasetUpdateOverwrite = 28,

    DatasetCreateIndex = 29,
    DatasetDropIndex = 30,
    DatasetDescribeIndices = 31,
    DatasetOptimizeIndices = 32,
    IndexStreamCreate = 34,

    DatasetAddColumns = 35,
    DatasetDropColumns = 36,
    DatasetAlterColumns = 37,
    DatasetUpdateMetadata = 38,
    DatasetUpdateSchemaMetadata = 40,
    DatasetUpdateFieldMetadata = 41,
    DatasetCompactFiles = 42,
    DatasetCleanupOldVersions = 43,
    DatasetListKeyValues = 44,
    DatasetListIndices = 45,
    DatasetCalculateDataStats = 47,
    DatasetTake = 48,

    NamespaceDescribeTableInfo = 49,
    NamespaceCreateEmptyTable = 50,
    NamespaceDropTable = 51,
    Exec = 52,
    DatasetMerge = 53,
    NamespaceQueryTable = 54,

    DatasetNotFound = 55,
    DatasetVersion = 56,

    LocationStore = 57,

    FilterIrRejected = 58,

    ObjectStoreWriteUnsupported = 59,

    MemWalInit = 60,
    MemWalWriterOpen = 61,
    MemWalWriterPut = 62,
    MemWalWriterDelete = 63,
    MemWalWriterFlush = 64,
    MemWalWriterClose = 65,
    DatasetOptimize = 66,
    DatasetVacuum = 67,
}

struct LastError {
    code: i32,
    message: CString,
    raw: CString,
}

thread_local! {
    static LAST_ERROR: RefCell<Option<LastError>> = const { RefCell::new(None) };
}

fn sanitize_message(message: &str) -> CString {
    CString::new(message).unwrap_or_else(|_| {
        CString::new(message.replace('\0', "\\0"))
            .unwrap_or_else(|_| CString::new("invalid error message").unwrap())
    })
}

pub fn clear_last_error() {
    LAST_ERROR.with(|e| {
        *e.borrow_mut() = None;
    });
}

fn is_lance_error(message: &str) -> bool {
    message.contains("LanceError")
}

pub fn set_last_error(code: ErrorCode, message: impl AsRef<str>) {
    let code = code as i32;
    let raw = message.as_ref();
    let presented = if is_lance_error(raw) {
        sanitize_message(&error_text::present(raw))
    } else {
        sanitize_message(raw)
    };
    let raw = sanitize_message(raw);
    LAST_ERROR.with(|e| {
        *e.borrow_mut() = Some(LastError {
            code,
            message: presented,
            raw,
        });
    });
}

#[no_mangle]
pub extern "C" fn lance_last_error_code() -> i32 {
    ffi_guard!({ LAST_ERROR.with(|e| e.borrow().as_ref().map_or(0, |v| v.code)) })
}

#[no_mangle]
pub extern "C" fn lance_last_error_message() -> *const c_char {
    ffi_guard!({
        LAST_ERROR.with(|e| {
            e.borrow().as_ref().map_or(ptr::null(), |err| {
                err.message.clone().into_raw().cast_const()
            })
        })
    })
}

#[no_mangle]
pub extern "C" fn lance_last_error_raw() -> *const c_char {
    ffi_guard!({
        LAST_ERROR.with(|e| {
            e.borrow()
                .as_ref()
                .map_or(ptr::null(), |err| err.raw.clone().into_raw().cast_const())
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_string(s: *const c_char) {
    ffi_guard!({
        if !s.is_null() {
            unsafe {
                let _ = CString::from_raw(s.cast_mut());
            }
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::test_support::header_integer_constant;

    #[test]
    fn dataset_not_found_matches_the_contract_header() {
        let header = header_integer_constant("LANCE_ERROR_DATASET_NOT_FOUND")
            .expect("include/lance_ffi.hpp does not declare LANCE_ERROR_DATASET_NOT_FOUND");
        assert_eq!(i64::from(ErrorCode::DatasetNotFound as i32), header);
    }

    #[test]
    fn filter_ir_rejected_matches_the_contract_header() {
        let header = header_integer_constant("LANCE_ERROR_FILTER_IR_REJECTED")
            .expect("include/lance_ffi.hpp does not declare LANCE_ERROR_FILTER_IR_REJECTED");
        assert_eq!(i64::from(ErrorCode::FilterIrRejected as i32), header);
    }

    #[test]
    fn object_store_write_unsupported_matches_the_contract_header() {
        let header = header_integer_constant("LANCE_ERROR_OBJECT_STORE_WRITE_UNSUPPORTED").expect(
            "include/lance_ffi.hpp does not declare LANCE_ERROR_OBJECT_STORE_WRITE_UNSUPPORTED",
        );
        assert_eq!(
            i64::from(ErrorCode::ObjectStoreWriteUnsupported as i32),
            header
        );
    }

    #[test]
    fn every_error_code_discriminant_is_fixed_and_unique() {
        let expected: [(ErrorCode, i32); 64] = [
            (ErrorCode::InvalidArgument, 1),
            (ErrorCode::Utf8, 2),
            (ErrorCode::Runtime, 3),
            (ErrorCode::DatasetOpen, 4),
            (ErrorCode::DatasetCountRows, 5),
            (ErrorCode::FragmentScan, 6),
            (ErrorCode::StreamCreate, 7),
            (ErrorCode::StreamNext, 8),
            (ErrorCode::SchemaExport, 9),
            (ErrorCode::BatchExport, 10),
            (ErrorCode::KnnSchema, 11),
            (ErrorCode::KnnStreamCreate, 12),
            (ErrorCode::ExplainPlan, 13),
            (ErrorCode::FtsSchema, 14),
            (ErrorCode::FtsStreamCreate, 15),
            (ErrorCode::DatasetScan, 16),
            (ErrorCode::HybridStreamCreate, 17),
            (ErrorCode::DatasetWriteOpen, 18),
            (ErrorCode::DatasetWriteBatch, 19),
            (ErrorCode::DatasetWriteFinish, 20),
            (ErrorCode::NamespaceListTables, 21),
            (ErrorCode::NamespaceDescribeTable, 22),
            (ErrorCode::DirNamespaceListTables, 23),
            (ErrorCode::DatasetWriteFinishUncommitted, 24),
            (ErrorCode::DatasetCommitTransaction, 25),
            (ErrorCode::DirNamespaceDropTable, 26),
            (ErrorCode::DatasetDelete, 27),
            (ErrorCode::DatasetUpdateOverwrite, 28),
            (ErrorCode::DatasetCreateIndex, 29),
            (ErrorCode::DatasetDropIndex, 30),
            (ErrorCode::DatasetDescribeIndices, 31),
            (ErrorCode::DatasetOptimizeIndices, 32),
            (ErrorCode::IndexStreamCreate, 34),
            (ErrorCode::DatasetAddColumns, 35),
            (ErrorCode::DatasetDropColumns, 36),
            (ErrorCode::DatasetAlterColumns, 37),
            (ErrorCode::DatasetUpdateMetadata, 38),
            (ErrorCode::DatasetUpdateSchemaMetadata, 40),
            (ErrorCode::DatasetUpdateFieldMetadata, 41),
            (ErrorCode::DatasetCompactFiles, 42),
            (ErrorCode::DatasetCleanupOldVersions, 43),
            (ErrorCode::DatasetListKeyValues, 44),
            (ErrorCode::DatasetListIndices, 45),
            (ErrorCode::DatasetCalculateDataStats, 47),
            (ErrorCode::DatasetTake, 48),
            (ErrorCode::NamespaceDescribeTableInfo, 49),
            (ErrorCode::NamespaceCreateEmptyTable, 50),
            (ErrorCode::NamespaceDropTable, 51),
            (ErrorCode::Exec, 52),
            (ErrorCode::DatasetMerge, 53),
            (ErrorCode::NamespaceQueryTable, 54),
            (ErrorCode::DatasetNotFound, 55),
            (ErrorCode::DatasetVersion, 56),
            (ErrorCode::LocationStore, 57),
            (ErrorCode::FilterIrRejected, 58),
            (ErrorCode::ObjectStoreWriteUnsupported, 59),
            (ErrorCode::MemWalInit, 60),
            (ErrorCode::MemWalWriterOpen, 61),
            (ErrorCode::MemWalWriterPut, 62),
            (ErrorCode::MemWalWriterDelete, 63),
            (ErrorCode::MemWalWriterFlush, 64),
            (ErrorCode::MemWalWriterClose, 65),
            (ErrorCode::DatasetOptimize, 66),
            (ErrorCode::DatasetVacuum, 67),
        ];

        for (code, value) in expected {
            assert_eq!(code as i32, value, "{code:?} discriminant moved");
        }

        let mut values: Vec<i32> = expected.iter().map(|(_, value)| *value).collect();
        values.sort_unstable();
        let total = values.len();
        values.dedup();
        assert_eq!(total, values.len(), "two ErrorCode variants share a value");
    }

    #[test]
    fn mem_wal_error_codes_match_the_contract_header() {
        assert_eq!(
            i64::from(ErrorCode::MemWalInit as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_INIT").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::MemWalWriterOpen as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_WRITER_OPEN").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::MemWalWriterPut as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_WRITER_PUT").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::MemWalWriterDelete as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_WRITER_DELETE").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::MemWalWriterFlush as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_WRITER_FLUSH").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::MemWalWriterClose as i32),
            header_integer_constant("LANCE_ERROR_MEM_WAL_WRITER_CLOSE").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::DatasetOptimize as i32),
            header_integer_constant("LANCE_ERROR_DATASET_OPTIMIZE").unwrap()
        );
        assert_eq!(
            i64::from(ErrorCode::DatasetVacuum as i32),
            header_integer_constant("LANCE_ERROR_DATASET_VACUUM").unwrap()
        );
    }

    #[test]
    fn raw_message_keeps_the_unpresented_text() {
        set_last_error(
            ErrorCode::DatasetOpen,
            "dataset open: LanceError(Arrow): Offset overflow error: 2249804697, /opt/build/lance-11.0.0/src/x.rs:1:2 (code=42)",
        );
        let raw = lance_last_error_raw();
        let presented = lance_last_error_message();
        assert!(!presented.is_null());
        assert!(!raw.is_null());
        let presented_text = unsafe { std::ffi::CStr::from_ptr(presented) }
            .to_str()
            .unwrap()
            .to_string();
        let raw_text = unsafe { std::ffi::CStr::from_ptr(raw) }
            .to_str()
            .unwrap()
            .to_string();
        unsafe {
            lance_free_string(presented);
            lance_free_string(raw);
        }
        assert!(presented_text.contains("hint: "), "{presented_text}");
        assert!(!presented_text.contains("code=42"), "{presented_text}");
        assert!(raw_text.contains("code=42"), "{raw_text}");
    }

    #[test]
    fn last_error_message_survives_repeated_reads() {
        set_last_error(
            ErrorCode::DatasetMerge,
            "transaction could not be completed",
        );
        let first = lance_last_error_message();
        let second = lance_last_error_message();
        assert!(!first.is_null());
        assert!(!second.is_null());
        let first_text = unsafe { std::ffi::CStr::from_ptr(first) }
            .to_str()
            .unwrap()
            .to_string();
        let second_text = unsafe { std::ffi::CStr::from_ptr(second) }
            .to_str()
            .unwrap()
            .to_string();
        unsafe {
            lance_free_string(first);
            lance_free_string(second);
        }
        assert_eq!(first_text, second_text);
        assert_eq!(first_text, "transaction could not be completed");
    }

    #[test]
    fn every_last_error_read_returns_an_owned_copy() {
        set_last_error(ErrorCode::DatasetDelete, "delete could not be completed");
        let message = lance_last_error_message();
        let raw = lance_last_error_raw();
        assert!(!message.is_null());
        assert!(!raw.is_null());
        unsafe {
            lance_free_string(message);
            lance_free_string(raw);
        }
        let again = lance_last_error_message();
        assert!(!again.is_null());
        unsafe {
            lance_free_string(again);
        }
        assert_eq!(
            lance_last_error_code(),
            ErrorCode::DatasetDelete as i32,
            "reading the message must not clear the code"
        );
    }

    #[test]
    fn validation_messages_are_not_presented() {
        set_last_error(
            ErrorCode::InvalidArgument,
            "older_than_seconds must be >= 0",
        );
        let message = lance_last_error_message();
        let text = unsafe { std::ffi::CStr::from_ptr(message) }
            .to_str()
            .unwrap()
            .to_string();
        unsafe {
            lance_free_string(message);
        }
        assert_eq!(text, "older_than_seconds must be >= 0");
    }
}
