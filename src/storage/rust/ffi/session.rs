use std::ffi::c_void;
use std::sync::Arc;

use lance::session::Session;

use crate::error::ErrorCode;

use super::outcome::FfiOutcomeValue;
use super::output::{to_c_handle, to_c_status_with_out};
use super::types::SessionHandle;
use super::util::{optional_session_handle, release_handle, u64_to_usize, FfiError, FfiResult};

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct LanceSessionStats {
    pub size_bytes: u64,
    pub approx_num_items: u64,
}

impl FfiOutcomeValue for LanceSessionStats {
    fn empty_value() -> Self {
        Self::default()
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_session(
    index_cache_size_bytes: u64,
    metadata_cache_size_bytes: u64,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_session_inner(
            index_cache_size_bytes,
            metadata_cache_size_bytes,
        ))
    })
}

fn create_session_inner(
    index_cache_size_bytes: u64,
    metadata_cache_size_bytes: u64,
) -> FfiResult<SessionHandle> {
    let session = if index_cache_size_bytes == 0 && metadata_cache_size_bytes == 0 {
        Arc::new(Session::default())
    } else {
        Arc::new(Session::new(
            u64_to_usize(index_cache_size_bytes, "index_cache_size_bytes")?,
            u64_to_usize(metadata_cache_size_bytes, "metadata_cache_size_bytes")?,
            Arc::default(),
        ))
    };
    Ok(SessionHandle { session })
}

#[no_mangle]
pub unsafe extern "C" fn lance_close_session(session: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<SessionHandle>(session);
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_session_get_stats(
    session: *mut c_void,
    out_stats: *mut LanceSessionStats,
) -> i32 {
    ffi_guard!({
        to_c_status_with_out(
            out_stats,
            LanceSessionStats::default(),
            session_get_stats_inner(session),
            "out_stats",
        )
    })
}

fn session_get_stats_inner(session: *mut c_void) -> FfiResult<LanceSessionStats> {
    let Some(session) = (unsafe { optional_session_handle(session)? }) else {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "session is null"));
    };
    Ok(LanceSessionStats {
        size_bytes: session.size_bytes(),
        approx_num_items: session.approx_num_items() as u64,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_create_session_and_get_stats() {
        unsafe {
            let session = lance_create_session(0, 0);
            assert!(!session.is_null());

            let mut stats = LanceSessionStats::default();
            assert_eq!(lance_session_get_stats(session, &raw mut stats), 0);
            assert_eq!(stats.approx_num_items, 0);

            lance_close_session(session);
        }
    }

    #[test]
    fn test_session_get_stats_rejects_null_out_stats() {
        unsafe {
            crate::error::clear_last_error();
            let session = lance_create_session(0, 0);
            assert!(!session.is_null());

            assert_eq!(lance_session_get_stats(session, std::ptr::null_mut()), -1);
            assert_eq!(
                crate::error::lance_last_error_code(),
                ErrorCode::InvalidArgument as i32
            );

            lance_close_session(session);
        }
    }
}
