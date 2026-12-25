use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use crate::error::ErrorCode;

use super::out::{reject, to_c_status};
use super::util::FfiError;

const READ_SNAPSHOT_CACHE_MAX_ENTRIES: usize = 32;
const READ_SNAPSHOT_CACHE_MAX_BYTES: usize = 2 * 1024 * 1024 * 1024;
const REPLAY_CACHE_MAX_ENTRIES: usize = 128;
const REPLAY_CACHE_MAX_BYTES: usize = 64 * 1024 * 1024;
const OBJECT_STORE_CACHE_MAX_ENTRIES: usize = 8;

static WRITER_CACHE_ENABLED: AtomicBool = AtomicBool::new(true);
static WRITER_CACHE_MAX_ENTRIES: AtomicUsize = AtomicUsize::new(16);

pub(crate) fn read_snapshot_cache_enabled() -> bool {
    true
}

pub(crate) fn read_snapshot_cache_max_entries() -> usize {
    READ_SNAPSHOT_CACHE_MAX_ENTRIES
}

pub(crate) fn read_snapshot_cache_max_bytes() -> usize {
    READ_SNAPSHOT_CACHE_MAX_BYTES
}

pub(crate) fn writer_cache_enabled() -> bool {
    WRITER_CACHE_ENABLED.load(Ordering::Relaxed)
}

pub(crate) fn writer_cache_max_entries() -> usize {
    WRITER_CACHE_MAX_ENTRIES.load(Ordering::Relaxed)
}

pub(crate) fn replay_cache_max_entries() -> usize {
    REPLAY_CACHE_MAX_ENTRIES
}

pub(crate) fn replay_cache_max_bytes() -> usize {
    REPLAY_CACHE_MAX_BYTES
}

pub(crate) fn object_store_cache_max_entries() -> usize {
    OBJECT_STORE_CACHE_MAX_ENTRIES
}

fn as_usize(value: u64) -> usize {
    usize::try_from(value).unwrap_or(usize::MAX)
}

#[no_mangle]
pub unsafe extern "C" fn lance_configure_caches(
    writer_enabled: u8,
    writer_max_entries: u64,
) -> i32 {
    ffi_guard!({
        if writer_max_entries == 0 {
            return reject(FfiError::new(
                ErrorCode::InvalidArgument,
                "writer cache max entries must be positive",
            ));
        }
        WRITER_CACHE_ENABLED.store(writer_enabled != 0, Ordering::Relaxed);
        WRITER_CACHE_MAX_ENTRIES.store(as_usize(writer_max_entries), Ordering::Relaxed);
        to_c_status(Ok(()))
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::error::{clear_last_error, lance_last_error_code};
    use crate::ffi::dataset::lance_read_caches_invalidate;
    use std::ffi::CString;

    fn restore_cache_config(enabled: bool, max_entries: usize) {
        WRITER_CACHE_ENABLED.store(enabled, Ordering::Relaxed);
        WRITER_CACHE_MAX_ENTRIES.store(max_entries, Ordering::Relaxed);
    }

    #[test]
    fn configure_caches_applies_the_writer_cache_settings() {
        let enabled = writer_cache_enabled();
        let max_entries = writer_cache_max_entries();
        let status = unsafe { lance_configure_caches(0, 7) };
        assert_eq!(status, 0);
        assert!(!writer_cache_enabled());
        assert_eq!(writer_cache_max_entries(), 7);
        let status = unsafe { lance_configure_caches(1, 16) };
        assert_eq!(status, 0);
        assert!(writer_cache_enabled());
        assert_eq!(writer_cache_max_entries(), 16);
        restore_cache_config(enabled, max_entries);
    }

    #[test]
    fn configure_caches_rejects_a_zero_entry_limit() {
        let enabled = writer_cache_enabled();
        let max_entries = writer_cache_max_entries();
        clear_last_error();
        let status = unsafe { lance_configure_caches(1, 0) };
        assert_eq!(status, -1);
        assert_ne!(lance_last_error_code(), 0);
        assert_eq!(writer_cache_enabled(), enabled);
        assert_eq!(writer_cache_max_entries(), max_entries);
    }

    #[test]
    fn invalidate_caches_accepts_a_path_and_rejects_null() {
        clear_last_error();
        let path = CString::new("/tmp/hyleon-stab-cache-invalidate").unwrap();
        assert_eq!(unsafe { lance_read_caches_invalidate(path.as_ptr()) }, 0);
        clear_last_error();
        assert_eq!(
            unsafe { lance_read_caches_invalidate(std::ptr::null()) },
            -1
        );
        assert_ne!(lance_last_error_code(), 0);
    }
}
