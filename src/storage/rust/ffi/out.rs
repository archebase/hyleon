use std::ffi::{c_char, c_void, CString};
use std::ptr;

use serde::Serialize;

use crate::error::ErrorCode;

use super::outcome::{self, status_with_default, FfiOutcomeValue};
use super::util::{to_c_string_checked, write_out, FfiError, FfiResult, NullOut};

fn checked_string_out(
    out: *mut *mut c_char,
    value: &str,
    what: &'static str,
) -> FfiResult<Option<CString>> {
    if out.is_null() {
        return Ok(None);
    }
    to_c_string_checked(value, what).map(Some)
}

fn complete_string_outs<T, const N: usize>(
    outs: [*mut *mut c_char; N],
    result: FfiResult<(T, [Option<CString>; N])>,
) -> T
where
    T: FfiOutcomeValue,
{
    let written = result.and_then(|(value, texts)| {
        for (out, text) in outs.into_iter().zip(texts) {
            if let Some(text) = text {
                write_out(out, text.into_raw(), "string out", NullOut::Accepts)?;
            }
        }
        Ok(outcome::done(value))
    });
    outcome::finish(written)
}

pub fn to_c_status(result: FfiResult<()>) -> i32 {
    outcome::finished(result.map(|()| 0))
}

pub fn to_c_status_with_string_out<F>(
    out: *mut *mut c_char,
    what: &'static str,
    operation: F,
) -> i32
where
    F: FnOnce() -> FfiResult<String>,
{
    let initialized = unsafe { init_string_out(out) };
    complete_string_outs(
        [out],
        initialized.and_then(|()| {
            operation().and_then(|text| {
                let text = checked_string_out(out, &text, what)?;
                Ok((0, [text]))
            })
        }),
    )
}

pub fn to_c_status_with_two_string_outs<F>(
    first: *mut *mut c_char,
    second: *mut *mut c_char,
    first_what: &'static str,
    second_what: &'static str,
    operation: F,
) -> i32
where
    F: FnOnce() -> FfiResult<(String, String)>,
{
    let initialized = unsafe { init_string_out(first).and_then(|()| init_string_out(second)) };
    complete_string_outs(
        [first, second],
        initialized.and_then(|()| {
            operation().and_then(|(first_text, second_text)| {
                Ok((
                    0,
                    [
                        checked_string_out(first, &first_text, first_what)?,
                        checked_string_out(second, &second_text, second_what)?,
                    ],
                ))
            })
        }),
    )
}

pub unsafe fn init_string_out(out: *mut *mut c_char) -> FfiResult<()> {
    write_out(out, ptr::null_mut(), "string out", NullOut::Accepts)
}

pub fn to_c_handle<T>(result: FfiResult<T>) -> *mut c_void {
    outcome::finished(result.map(|handle| Box::into_raw(Box::new(handle)).cast::<c_void>()))
}

pub fn to_c_handle_with_string_out<T, F>(
    out: *mut *mut c_char,
    what: &'static str,
    operation: F,
) -> *mut c_void
where
    F: FnOnce() -> FfiResult<(T, String)>,
{
    let initialized = unsafe { init_string_out(out) };
    complete_string_outs(
        [out],
        initialized.and_then(|()| {
            operation().and_then(|(handle, text)| {
                let text = checked_string_out(out, &text, what)?;
                let handle = Box::into_raw(Box::new(handle)).cast::<c_void>();
                Ok((handle, [text]))
            })
        }),
    )
}

pub fn to_c_owned_string(result: FfiResult<CString>) -> *const c_char {
    outcome::finished(result.map(|value| value.into_raw().cast_const()))
}

pub fn reject(err: FfiError) -> i32 {
    outcome::rejected(err)
}

pub fn to_c_i64(result: FfiResult<i64>) -> i64 {
    outcome::finished(result)
}

#[cfg(test)]
pub fn to_c_code(result: FfiResult<i32>) -> i32 {
    outcome::finished(result)
}

pub fn to_c_status_with_out<T>(
    out: *mut T,
    default: T,
    result: FfiResult<T>,
    what: &'static str,
) -> i32
where
    T: FfiOutcomeValue,
{
    status_with_default(out, default, result, what)
}

pub fn write_metrics_json<T: Serialize>(
    value: &T,
    out_metrics_json: *mut *mut c_char,
    context: &'static str,
    code: ErrorCode,
) -> FfiResult<()> {
    if out_metrics_json.is_null() {
        return Ok(());
    }
    let payload = serde_json::to_string(value)
        .map_err(|err| FfiError::new(code, format!("{context} serialize: {err}")))?;
    let text = to_c_string_checked(&payload, context)?;
    write_out(out_metrics_json, text.into_raw(), context, NullOut::Accepts)
}
