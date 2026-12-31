use std::ffi::c_void;
use std::ptr;

use arrow::ffi::{FFI_ArrowArray, FFI_ArrowSchema};

use crate::error::{clear_last_error, set_last_error, ErrorCode};

use super::util::{write_out, FfiError, FfiResult, NullOut};

pub const LANCE_STATUS_DONE: i32 = 0;
pub const LANCE_STATUS_EMPTY: i32 = 1;
pub const LANCE_STATUS_FAILED: i32 = -1;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FfiOutcome {
    Done,
    Empty,
    Failed,
}

impl FfiOutcome {
    pub const fn code(self) -> i32 {
        match self {
            Self::Done => LANCE_STATUS_DONE,
            Self::Empty => LANCE_STATUS_EMPTY,
            Self::Failed => LANCE_STATUS_FAILED,
        }
    }

    pub const fn is_failed(self) -> bool {
        matches!(self, Self::Failed)
    }
}

pub trait FfiOutcomeValue: Sized {
    fn empty_value() -> Self;

    fn failure_value() -> Self {
        Self::empty_value()
    }
}

impl<T> FfiOutcomeValue for *mut T {
    fn empty_value() -> Self {
        ptr::null_mut()
    }
}

impl<T> FfiOutcomeValue for *const T {
    fn empty_value() -> Self {
        ptr::null()
    }
}

macro_rules! zero_empty {
    ($($type:ty),* $(,)?) => {
        $(
            impl FfiOutcomeValue for $type {
                fn empty_value() -> Self {
                    0
                }
            }
        )*
    };
}

zero_empty!(usize, u64);

impl FfiOutcomeValue for i64 {
    fn empty_value() -> Self {
        0
    }

    fn failure_value() -> Self {
        -1
    }
}

impl FfiOutcomeValue for i32 {
    fn empty_value() -> Self {
        0
    }

    fn failure_value() -> Self {
        LANCE_STATUS_FAILED
    }
}

impl FfiOutcomeValue for FFI_ArrowArray {
    fn empty_value() -> Self {
        Self::empty()
    }
}

impl FfiOutcomeValue for FFI_ArrowSchema {
    fn empty_value() -> Self {
        Self::empty()
    }
}

pub struct FfiValue<T> {
    outcome: FfiOutcome,
    value: T,
}

impl<T> FfiValue<T> {
    pub const fn done(value: T) -> Self {
        Self {
            outcome: FfiOutcome::Done,
            value,
        }
    }

    pub const fn empty(value: T) -> Self {
        Self {
            outcome: FfiOutcome::Empty,
            value,
        }
    }

    pub const fn from_parts(outcome: FfiOutcome, value: T) -> Self {
        Self { outcome, value }
    }

    pub const fn outcome(&self) -> FfiOutcome {
        self.outcome
    }

    #[cfg(test)]
    pub fn into_value(self) -> T {
        self.value
    }

    pub fn into_parts(self) -> (FfiOutcome, T) {
        (self.outcome, self.value)
    }
}

pub const fn done<T>(value: T) -> FfiValue<T> {
    FfiValue::done(value)
}

fn settle_with<T: FfiOutcomeValue>(result: FfiResult<FfiValue<T>>) -> FfiValue<T> {
    match result {
        Ok(value) if !value.outcome.is_failed() => {
            clear_last_error();
            value
        }
        Ok(_) => {
            set_last_error(
                ErrorCode::Runtime,
                "an entry point reported failure without an error",
            );
            FfiValue::from_parts(FfiOutcome::Failed, T::failure_value())
        }
        Err(err) => {
            set_last_error(err.code, err.message);
            FfiValue::from_parts(FfiOutcome::Failed, T::failure_value())
        }
    }
}

pub fn settle<T: FfiOutcomeValue>(result: FfiResult<FfiValue<T>>) -> FfiValue<T> {
    settle_with(result)
}

pub fn finish<T: FfiOutcomeValue>(result: FfiResult<FfiValue<T>>) -> T {
    settle(result).value
}

pub fn finished<T: FfiOutcomeValue>(result: FfiResult<T>) -> T {
    finish(result.map(FfiValue::done))
}

pub fn rejected<T: FfiOutcomeValue>(err: FfiError) -> T {
    finish(Err::<FfiValue<T>, _>(err))
}

pub fn reset<T: FfiOutcomeValue>(out: *mut T, what: &'static str) -> FfiResult<()> {
    write_out(out, T::empty_value(), what, NullOut::Accepts)
}

pub fn require_out<T: FfiOutcomeValue>(out: *mut T, what: &'static str) -> FfiResult<()> {
    write_out(out, T::empty_value(), what, NullOut::Rejects)
}

pub fn status_of<T>(result: FfiResult<FfiValue<T>>) -> i32 {
    match result {
        Ok(value) if !value.outcome.is_failed() => {
            clear_last_error();
            value.outcome().code()
        }
        Ok(_) => {
            set_last_error(
                ErrorCode::Runtime,
                "an entry point reported failure without an error",
            );
            LANCE_STATUS_FAILED
        }
        Err(err) => {
            set_last_error(err.code, err.message);
            LANCE_STATUS_FAILED
        }
    }
}

pub fn status_with_default<T: FfiOutcomeValue>(
    out: *mut T,
    default: T,
    result: FfiResult<T>,
    what: &'static str,
) -> i32 {
    if let Err(err) = write_out(out, default, what, NullOut::Rejects) {
        return rejected::<i32>(err);
    }
    match result.and_then(|value| write_out(out, value, what, NullOut::Rejects)) {
        Ok(()) => {
            clear_last_error();
            FfiOutcome::Done.code()
        }
        Err(err) => rejected::<i32>(err),
    }
}

pub fn handle_out<T>(value: Option<T>) -> FfiValue<*mut c_void> {
    value.map_or_else(
        || FfiValue::empty(ptr::null_mut()),
        |value| FfiValue::done(Box::into_raw(Box::new(value)).cast::<c_void>()),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn outcome_codes_match_the_contract_header() {
        let header = [
            (
                "LANCE_STATUS_DONE",
                crate::ffi::test_support::header_integer_constant("LANCE_STATUS_DONE"),
                FfiOutcome::Done.code(),
            ),
            (
                "LANCE_STATUS_EMPTY",
                crate::ffi::test_support::header_integer_constant("LANCE_STATUS_EMPTY"),
                FfiOutcome::Empty.code(),
            ),
            (
                "LANCE_STATUS_FAILED",
                crate::ffi::test_support::header_integer_constant("LANCE_STATUS_FAILED"),
                FfiOutcome::Failed.code(),
            ),
        ];
        for (name, declared, actual) in header {
            assert_eq!(
                declared,
                Some(i64::from(actual)),
                "include/lance_ffi.hpp does not declare {name} = {actual}"
            );
        }
    }

    #[test]
    fn outcome_codes_are_the_published_three_state_protocol() {
        assert_eq!(FfiOutcome::Done.code(), 0);
        assert_eq!(FfiOutcome::Empty.code(), 1);
        assert_eq!(FfiOutcome::Failed.code(), -1);
        assert_eq!(LANCE_STATUS_DONE, FfiOutcome::Done.code());
        assert_eq!(LANCE_STATUS_EMPTY, FfiOutcome::Empty.code());
        assert_eq!(LANCE_STATUS_FAILED, FfiOutcome::Failed.code());
    }

    #[test]
    fn empty_and_failed_are_distinguishable_on_every_value_type() {
        let empty: *mut c_void = finish(Ok(done(ptr::null_mut())));
        let failed: *mut c_void = rejected(FfiError::new(ErrorCode::Runtime, "boom"));
        assert!(empty.is_null());
        assert!(failed.is_null());
        assert_eq!(FfiOutcome::Empty.code(), 1);
        assert_eq!(FfiOutcome::Failed.code(), -1);
    }

    #[test]
    fn a_done_value_clears_the_last_error() {
        set_last_error(ErrorCode::Runtime, "stale");
        let value: i32 = finished(Ok(0));
        assert_eq!(value, 0);
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    #[test]
    fn a_failure_sets_the_error_code_and_returns_the_empty_value() {
        let value: usize = rejected(FfiError::new(ErrorCode::DatasetDelete, "gone"));
        assert_eq!(value, 0);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::DatasetDelete as i32
        );
    }

    #[test]
    fn an_empty_outcome_is_a_success_and_clears_the_last_error() {
        set_last_error(ErrorCode::Runtime, "stale");
        let value: i32 = finish(Ok(FfiValue::empty(-1)));
        assert_eq!(value, -1);
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    #[test]
    fn a_failed_outcome_without_an_error_is_reported_as_a_runtime_error() {
        let value: i32 = finish(Ok(FfiValue::from_parts(FfiOutcome::Failed, 0)));
        assert_eq!(value, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Runtime as i32
        );
    }

    #[test]
    fn status_of_maps_the_three_outcomes_to_the_return_value() {
        assert_eq!(status_of(Ok(FfiValue::from_parts(FfiOutcome::Done, 0))), 0);
        assert_eq!(status_of(Ok(FfiValue::from_parts(FfiOutcome::Empty, 0))), 1);
        assert_eq!(
            status_of::<FfiOutcome>(Err(FfiError::new(ErrorCode::Exec, "nope"))),
            -1
        );
    }

    #[test]
    fn reset_writes_the_type_specific_empty_value() {
        let mut count: u64 = 7;
        reset(&raw mut count, "out_count").unwrap();
        assert_eq!(count, 0);

        let mut handle: *mut c_void = 8usize as *mut c_void;
        reset(&raw mut handle, "out_transaction").unwrap();
        assert!(handle.is_null());
    }

    #[test]
    fn a_null_optional_out_is_accepted() {
        assert!(reset(ptr::null_mut::<u64>(), "out_count").is_ok());
    }

    #[test]
    fn status_with_reports_a_misaligned_out_as_an_argument_error() {
        let mut slots = [0u128; 2];
        #[allow(
            clippy::cast_ptr_alignment,
            reason = "the out parameter must be misaligned so the entry point can be shown to \
                      reject it before writing anything"
        )]
        let misaligned = unsafe { slots.as_mut_ptr().cast::<u8>().add(1) }.cast::<u64>();
        let rc = status_with_default(misaligned, 0u64, Ok(3u64), "out_size");
        assert_eq!(rc, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
    }

    #[test]
    fn handle_out_separates_a_present_handle_from_an_absent_one() {
        let present = handle_out(Some(5u32));
        assert_eq!(present.outcome(), FfiOutcome::Done);
        assert!(!present.into_value().is_null());

        let absent = handle_out(None::<u32>);
        assert_eq!(absent.outcome(), FfiOutcome::Empty);
        assert!(absent.into_value().is_null());
    }
}
