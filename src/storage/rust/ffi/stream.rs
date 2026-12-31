use std::ffi::c_void;

use crate::error::ErrorCode;

use super::outcome::{self, FfiValue};
use super::util::{release_handle, stream_handle_mut, write_out, FfiError, FfiResult, NullOut};

#[no_mangle]
pub unsafe extern "C" fn lance_stream_next(
    stream: *mut c_void,
    out_batch: *mut *mut c_void,
) -> i32 {
    ffi_guard!({ stream_next_status(stream, out_batch) })
}

fn stream_next_status(stream: *mut c_void, out_batch: *mut *mut c_void) -> i32 {
    outcome::status_of(
        stream_next_inner(stream, out_batch).map(|batch| {
            batch.map_or_else(|| FfiValue::empty(std::ptr::null_mut()), FfiValue::done)
        }),
    )
}

fn stream_next_inner(
    stream: *mut c_void,
    out_batch: *mut *mut c_void,
) -> FfiResult<Option<*mut c_void>> {
    outcome::reset::<*mut c_void>(out_batch, "out_batch")?;

    let stream = unsafe { stream_handle_mut(stream)? };
    match stream.next_batch() {
        Ok(Some(batch)) => {
            let batch_ptr = Box::into_raw(Box::new(batch)).cast::<c_void>();
            write_out(out_batch, batch_ptr, "out_batch", NullOut::Accepts)?;
            Ok(Some(batch_ptr))
        }
        Ok(None) => Ok(None),
        Err(err) => Err(FfiError::new(
            ErrorCode::StreamNext,
            format!("stream next: {err}"),
        )),
    }
}

#[no_mangle]
pub unsafe extern "C" fn lance_close_stream(stream: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<super::types::StreamHandle>(stream);
        }
    });
}
