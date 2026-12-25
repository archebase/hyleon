use std::any::Any;

use crate::error::{set_last_error, ErrorCode};

pub trait FfiPanicFallback {
    fn ffi_panic_fallback() -> Self;
}

impl FfiPanicFallback for () {
    fn ffi_panic_fallback() {}
}

impl FfiPanicFallback for i32 {
    fn ffi_panic_fallback() -> Self {
        -1
    }
}

impl FfiPanicFallback for i64 {
    fn ffi_panic_fallback() -> Self {
        -1
    }
}

impl<T> FfiPanicFallback for *mut T {
    fn ffi_panic_fallback() -> Self {
        std::ptr::null_mut()
    }
}

impl<T> FfiPanicFallback for *const T {
    fn ffi_panic_fallback() -> Self {
        std::ptr::null()
    }
}

pub fn set_panic_error(payload: &(dyn Any + Send)) {
    let message = payload
        .downcast_ref::<&str>()
        .map(|message| (*message).to_string())
        .or_else(|| payload.downcast_ref::<String>().cloned())
        .unwrap_or_else(|| "panic in the Lance FFI layer".to_string());
    set_last_error(ErrorCode::Runtime, format!("panic: {message}"));
}

#[macro_export]
macro_rules! ffi_guard {
    ($body:block) => {
        match ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(move || $body)) {
            Ok(value) => value,
            Err(payload) => {
                $crate::ffi::guard::set_panic_error(payload.as_ref());
                <_ as $crate::ffi::guard::FfiPanicFallback>::ffi_panic_fallback()
            }
        }
    };
}

pub use ffi_guard;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn body_value_passes_through() {
        let value: i32 = ffi_guard!({ 7 });
        assert_eq!(value, 7);
    }

    #[test]
    fn panic_becomes_a_runtime_error() {
        let value: i32 = ffi_guard!({ panic!("guard test") });
        assert_eq!(value, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Runtime as i32
        );
        let message = crate::error::lance_last_error_message();
        assert!(!message.is_null());
        let message = unsafe { std::ffi::CStr::from_ptr(message) }
            .to_string_lossy()
            .into_owned();
        assert!(
            message.contains("guard test"),
            "unexpected message: {message}"
        );
    }

    #[test]
    fn panic_becomes_a_negative_i64() {
        let value: i64 = ffi_guard!({ panic!("guard test") });
        assert_eq!(value, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Runtime as i32
        );
        let message = crate::error::lance_last_error_message();
        assert!(!message.is_null());
        let message = unsafe { std::ffi::CStr::from_ptr(message) }
            .to_string_lossy()
            .into_owned();
        assert!(
            message.contains("guard test"),
            "unexpected message: {message}"
        );
    }

    #[test]
    fn panic_becomes_a_null_pointer() {
        let value: *mut std::ffi::c_void = ffi_guard!({ panic!("guard test") });
        assert!(value.is_null());
        let value: *const i8 = ffi_guard!({ panic!("guard test") });
        assert!(value.is_null());
    }

    #[test]
    fn panic_becomes_an_empty_result() {
        let value: () = ffi_guard!({ panic!("guard test") });
        assert_eq!(value, ());
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Runtime as i32
        );
    }
}
