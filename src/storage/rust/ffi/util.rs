use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::fmt;
use std::future::Future;
use std::mem::ManuallyDrop;
use std::ptr;
use std::sync::{Arc, Mutex};

use anyhow::Context;
use arrow::array::RecordBatch;
use arrow::datatypes::{DataType, Schema};
use chrono::{DateTime, Duration, Utc};
use lance::dataset::builder::DatasetBuilder;
use lance::deps::datafusion::logical_expr::Expr;
use lance::io::{ObjectStoreParams, StorageOptionsAccessor};
use lance::session::Session;
use lance::Dataset;
use lance_core::datatypes::Schema as LanceSchema;
use lance_core::Error as LanceError;
use lance_namespace::NamespaceError;
use lance_namespace_impls::{RestNamespace, RestNamespaceBuilder};
use object_store::Error as ObjectStoreError;
use serde::de::DeserializeOwned;

use crate::error::{clear_last_error, ErrorCode};
use crate::runtime;

use super::mem_wal_visibility::{parse_visible_ranges, VisibleMemWalRanges};
use super::merge::MergeHandle;
use super::output::reject;
use super::types::{DatasetHandle, MemWalVisibility, SchemaHandle, SessionHandle, StreamHandle};
use super::write_pipeline::WriterHandle;

#[derive(Debug)]
pub struct FfiError {
    pub code: ErrorCode,
    pub message: String,
    pub rejected_filter_ir: bool,
}

impl FfiError {
    pub fn new(code: ErrorCode, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
            rejected_filter_ir: false,
        }
    }

    pub fn filter_ir_rejected(message: impl Into<String>) -> Self {
        Self {
            code: crate::filter_ir::FILTER_IR_REJECTED,
            message: message.into(),
            rejected_filter_ir: true,
        }
    }

    pub fn into_outer(self, code: ErrorCode, prefix: &str) -> Self {
        let code = if self.rejected_filter_ir {
            crate::filter_ir::FILTER_IR_REJECTED
        } else {
            code
        };
        Self {
            code,
            message: format!("{prefix}: {}", self.message),
            rejected_filter_ir: self.rejected_filter_ir,
        }
    }
}

pub type FfiResult<T> = Result<T, FfiError>;

#[cfg(test)]
pub fn to_c_pointer_with_len<T>(
    result: FfiResult<Vec<T>>,
    out_len: *mut usize,
    what: &'static str,
) -> *mut T {
    to_c_pointer_with_len_mapped(out_len, what, || result, std::convert::identity)
}

#[derive(Clone, Copy)]
pub struct ListProducer {
    list: &'static str,
}

impl ListProducer {
    pub const fn new(list: &'static str) -> Self {
        Self { list }
    }

    pub const fn list(self) -> &'static str {
        self.list
    }
}

#[derive(Clone, Copy)]
struct ListCapacity {
    producer: ListProducer,
    len: usize,
}

impl ListCapacity {
    const fn new(producer: ListProducer, len: usize) -> Self {
        Self { producer, len }
    }

    const fn producer(self) -> ListProducer {
        self.producer
    }
}

struct CapacityRegistry {
    lists: HashMap<usize, Vec<ListCapacity>>,
}

impl CapacityRegistry {
    fn insert(&mut self, address: usize, capacity: ListCapacity) {
        self.lists.entry(address).or_default().push(capacity);
    }

    fn claim_nearest(&mut self, address: usize, len: usize) -> Option<ListCapacity> {
        let capacities = self.lists.get_mut(&address)?;
        let index = capacities
            .iter()
            .position(|capacity| capacity.len == len)
            .or_else(|| (!capacities.is_empty()).then_some(0))?;
        let claimed = capacities.remove(index);
        if capacities.is_empty() {
            self.lists.remove(&address);
        }
        Some(claimed)
    }
}

#[cfg(not(test))]
fn capacity_registry() -> &'static Mutex<CapacityRegistry> {
    static REGISTRY: std::sync::OnceLock<Mutex<CapacityRegistry>> = std::sync::OnceLock::new();
    REGISTRY.get_or_init(|| {
        Mutex::new(CapacityRegistry {
            lists: HashMap::new(),
        })
    })
}

#[cfg(test)]
thread_local! {
    static TEST_CAPACITY_REGISTRY: Mutex<CapacityRegistry> =
        Mutex::new(CapacityRegistry { lists: HashMap::new() });
}

#[cfg(test)]
fn with_capacity_registry<T>(operation: impl FnOnce(&mut CapacityRegistry) -> T) -> Option<T> {
    TEST_CAPACITY_REGISTRY.with(|registry| {
        registry
            .lock()
            .ok()
            .map(|mut registry| operation(&mut registry))
    })
}

#[cfg(not(test))]
fn with_capacity_registry<T>(operation: impl FnOnce(&mut CapacityRegistry) -> T) -> Option<T> {
    capacity_registry()
        .lock()
        .ok()
        .map(|mut registry| operation(&mut registry))
}

fn remember_capacity<T>(data: *const T, capacity: ListCapacity) {
    with_capacity_registry(|registry| registry.insert(data as usize, capacity));
}

#[cfg(test)]
pub fn registered_capacities() -> usize {
    with_capacity_registry(|registry| registry.lists.values().map(Vec::len).sum()).unwrap_or(0)
}

fn claim_capacity<T>(data: *const T, len: usize) -> Option<ListCapacity> {
    let claimed = with_capacity_registry(|registry| registry.claim_nearest(data as usize, len))??;
    Some(claimed)
}

pub struct OwnedList<T> {
    boxed: Box<[T]>,
    capacity: Option<ListCapacity>,
}

impl<T> From<Vec<T>> for OwnedList<T> {
    fn from(items: Vec<T>) -> Self {
        Self::new(items)
    }
}

impl<T> OwnedList<T> {
    pub fn new(items: Vec<T>) -> Self {
        Self {
            boxed: items.into_boxed_slice(),
            capacity: None,
        }
    }

    fn into_raw(self) -> (*mut T, usize) {
        let len = self.boxed.len();
        let ptr = Box::into_raw(self.boxed).cast::<T>();
        (ptr, len)
    }
}

fn rejected_list<T>(err: FfiError, out_len: *mut usize) -> *mut T {
    write_out(out_len, 0, "out_len", NullOut::Accepts).ok();
    super::outcome::rejected::<*mut T>(err)
}

fn build_owned_list<S, T, L>(
    what: &'static str,
    build: impl FnOnce() -> FfiResult<Vec<S>>,
    map: impl FnOnce(Vec<S>) -> L,
) -> FfiResult<OwnedList<T>>
where
    L: Into<OwnedList<T>>,
{
    build().and_then(|items| {
        checked_slice_len::<T>(items.len(), what)?;
        Ok(map(items).into())
    })
}

fn export_owned_list<T>(owned: OwnedList<T>, len_out: &mut usize) -> *mut T {
    clear_last_error();
    let capacity = owned.capacity;
    let (data, len) = owned.into_raw();
    if let Some(capacity) = capacity {
        remember_capacity(data, ListCapacity::new(capacity.producer(), len));
    }
    *len_out = len;
    data
}

pub fn to_c_pointer_with_len_tracked<S, T, L>(
    out_len: *mut usize,
    what: &'static str,
    producer: ListProducer,
    build: impl FnOnce() -> FfiResult<Vec<S>>,
    map: impl FnOnce(Vec<S>) -> L,
) -> *mut T
where
    L: Into<OwnedList<T>>,
{
    let len_out = match checked_out_ptr(out_len, "out_len") {
        Ok(len_out) => len_out,
        Err(err) => return rejected_list(err, out_len),
    };
    let mut owned = match build_owned_list(what, build, map) {
        Ok(owned) => owned,
        Err(err) => return rejected_list(err, out_len),
    };
    owned.capacity = Some(ListCapacity::new(producer, owned.boxed.len()));
    export_owned_list(owned, len_out)
}

#[cfg(test)]
pub fn to_c_pointer_with_len_mapped<S, T, L>(
    out_len: *mut usize,
    what: &'static str,
    build: impl FnOnce() -> FfiResult<Vec<S>>,
    map: impl FnOnce(Vec<S>) -> L,
) -> *mut T
where
    L: Into<OwnedList<T>>,
{
    let len_out = match checked_out_ptr(out_len, "out_len") {
        Ok(len_out) => len_out,
        Err(err) => return rejected_list(err, out_len),
    };
    let owned = match build_owned_list(what, build, map) {
        Ok(owned) => owned,
        Err(err) => return rejected_list(err, out_len),
    };
    export_owned_list(owned, len_out)
}

pub fn checked_out_ptr<'a, T>(out: *mut T, what: &'static str) -> FfiResult<&'a mut T> {
    if out.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null"),
        ));
    }
    checked_ptr_alignment::<T>(out, what)?;
    Ok(unsafe { &mut *out })
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum NullOut {
    Accepts,
    Rejects,
}

pub fn write_out<T>(out: *mut T, value: T, what: &'static str, null_out: NullOut) -> FfiResult<()> {
    if out.is_null() && null_out == NullOut::Accepts {
        return Ok(());
    }
    *checked_out_ptr(out, what)? = value;
    Ok(())
}

pub fn to_c_bytes_with_len(result: FfiResult<Vec<u8>>, out_len: *mut usize) -> *mut u8 {
    to_c_pointer_with_len_tracked(
        out_len,
        "bytes",
        ListProducer::new("bytes"),
        || result,
        std::convert::identity,
    )
}

unsafe fn free_list<T>(ptr: *mut T, len: usize, mut release: impl FnMut(&mut T)) -> FfiResult<()> {
    if ptr.is_null() {
        if len != 0 {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!("a null list was handed over with length {len}, which names no items"),
            ));
        }
        return Ok(());
    }
    match claim_capacity(ptr, len) {
        None => {
            let address = ptr as usize;
            let slice = ptr::slice_from_raw_parts_mut(ptr, 0);
            drop(unsafe { Box::from_raw(slice) });
            Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!("list {address:#x} carries no length this library can release"),
            ))
        }
        Some(recorded) if recorded.len != len => {
            let producer = recorded.producer();
            let capacity = recorded.len;
            let slice = ptr::slice_from_raw_parts_mut(ptr, capacity);
            drop(unsafe { Box::from_raw(slice) });
            Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!(
                    "{} list length {len} does not match the {capacity} items its producer recorded; the buffer is released with the recorded length and the items are not visited",
                    producer.list()
                ),
            ))
        }
        Some(recorded) => {
            let slice = ptr::slice_from_raw_parts_mut(ptr, recorded.len);
            let mut owned = unsafe { Box::from_raw(slice) };
            for item in &mut owned {
                release(item);
            }
            drop(owned);
            Ok(())
        }
    }
}

pub unsafe fn free_owned_list_with_len<T>(ptr: *mut T, len: usize, release: impl FnMut(&mut T)) {
    match unsafe { free_list(ptr, len, release) } {
        Ok(()) => clear_last_error(),
        Err(err) => {
            reject(err);
        }
    }
}

pub unsafe fn take_handle<T>(handle: *mut c_void, what: &'static str) -> FfiResult<Box<T>> {
    if handle.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null"),
        ));
    }
    Ok(unsafe { Box::from_raw(handle.cast::<T>()) })
}

pub unsafe fn release_handle<T>(handle: *mut c_void) {
    if handle.is_null() {
        return;
    }
    drop(unsafe { Box::from_raw(handle.cast::<T>()) });
}

pub unsafe fn read_struct_in<T>(
    ptr: *const T,
    what: &'static str,
    read: impl FnOnce(*const T) -> T,
) -> FfiResult<T> {
    if ptr.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null"),
        ));
    }
    checked_ptr_alignment::<T>(ptr, what)?;
    Ok(read(ptr))
}

pub unsafe fn optional_struct_in<T>(
    ptr: *const T,
    what: &'static str,
    read: impl FnOnce(*const T) -> T,
) -> FfiResult<Option<T>> {
    if ptr.is_null() {
        return Ok(None);
    }
    checked_ptr_alignment::<T>(ptr, what)?;
    Ok(Some(read(ptr)))
}

pub unsafe fn take_arrow_schema(
    schema: *mut c_void,
    what: &'static str,
) -> FfiResult<ManuallyDrop<arrow::ffi::FFI_ArrowSchema>> {
    let out = checked_out_ptr(schema.cast::<arrow::ffi::FFI_ArrowSchema>(), what)?;
    Ok(ManuallyDrop::new(unsafe { ptr::read(out) }))
}

pub unsafe fn take_arrow_array(
    array: *mut c_void,
    what: &'static str,
) -> FfiResult<arrow::ffi::FFI_ArrowArray> {
    if array.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null"),
        ));
    }
    let source = array.cast::<arrow::ffi::FFI_ArrowArray>();
    let imported = unsafe { ptr::read_unaligned(source) };
    unsafe { ptr::write_unaligned(source, arrow::ffi::FFI_ArrowArray::empty()) };
    Ok(imported)
}

pub fn to_c_string_checked(value: &str, what: &str) -> FfiResult<CString> {
    CString::new(value).map_err(|err| {
        FfiError::new(
            ErrorCode::Utf8,
            format!(
                "{what} contains an embedded NUL byte at offset {}",
                err.nul_position()
            ),
        )
    })
}

pub fn to_c_strings_checked<I, S>(values: I, what: &str) -> FfiResult<Vec<CString>>
where
    I: IntoIterator<Item = S>,
    S: AsRef<str>,
{
    values
        .into_iter()
        .map(|value| to_c_string_checked(value.as_ref(), what))
        .collect()
}

#[derive(Clone, Copy)]
pub struct FieldRule {
    rejected: &'static [(char, &'static str)],
    protocol: &'static str,
}

pub const LIST_ITEM_RULE: FieldRule = FieldRule {
    rejected: &[('\n', "newline"), ('\t', "tab")],
    protocol: "line protocol",
};

pub const TSV_FIELD_RULE: FieldRule = FieldRule {
    rejected: &[('\t', "tab"), ('\n', "newline")],
    protocol: "TSV line protocol",
};

pub const HEADER_FIELD_RULE: FieldRule = FieldRule {
    rejected: &[('\r', "carriage return"), ('\n', "newline")],
    protocol: "HTTP header line protocol",
};

#[derive(Clone, Copy)]
pub enum FieldLabel<'a> {
    ListItem {
        list: &'a str,
        position: usize,
        value: &'a str,
    },
    RowKey {
        export: &'a str,
        key: &'a str,
        part: &'a str,
    },
    Plain(&'a str),
}

impl fmt::Display for FieldLabel<'_> {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        match *self {
            Self::ListItem {
                list,
                position,
                value,
            } => write!(out, "{list} item {position} '{value}'"),
            Self::RowKey { export, key, part } => write!(out, "{export} key '{key}' {part}"),
            Self::Plain(name) => out.write_str(name),
        }
    }
}

pub fn validate_field(value: &str, label: FieldLabel<'_>, rule: FieldRule) -> FfiResult<()> {
    for (byte, name) in rule.rejected {
        if let Some(offset) = value.find(*byte) {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!(
                    "{label} contains a {name} at offset {offset}, which the {} does not escape",
                    rule.protocol
                ),
            ));
        }
    }
    if let Some(offset) = value.find('\0') {
        return Err(FfiError::new(
            ErrorCode::Utf8,
            format!("{label} contains an embedded NUL byte at offset {offset}"),
        ));
    }
    Ok(())
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum EmptyField {
    Allowed,
    Rejected,
}

#[derive(Clone, Copy)]
pub enum RowEnding {
    Terminated,
    Separated,
}

const ROW_COLUMN_SEPARATOR: char = '\t';
const ROW_TERMINATOR: char = '\n';

pub struct FieldRows<'a> {
    out: String,
    export: &'a str,
    rule: FieldRule,
    empty: EmptyField,
    ending: RowEnding,
    rows: usize,
}

impl<'a> FieldRows<'a> {
    pub const fn new(
        export: &'a str,
        rule: FieldRule,
        empty: EmptyField,
        ending: RowEnding,
    ) -> Self {
        Self {
            out: String::new(),
            export,
            rule,
            empty,
            ending,
            rows: 0,
        }
    }

    pub fn push_item(&mut self, value: &str, columns: &[&'static str]) -> FfiResult<()> {
        let position = self.rows + 1;
        if self.empty == EmptyField::Rejected && value.is_empty() {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!(
                    "{} item {position} is empty, and the line protocol drops empty lines",
                    self.export
                ),
            ));
        }
        validate_field(
            value,
            FieldLabel::ListItem {
                list: self.export,
                position,
                value,
            },
            self.rule,
        )?;
        self.open_row();
        self.out.push_str(value);
        for column in columns {
            self.out.push(ROW_COLUMN_SEPARATOR);
            self.out.push_str(column);
        }
        self.close_row();
        Ok(())
    }

    pub fn push_key_value(&mut self, key: &str, value: &str) -> FfiResult<()> {
        validate_field(
            key,
            FieldLabel::RowKey {
                export: self.export,
                key,
                part: "key",
            },
            self.rule,
        )?;
        validate_field(
            value,
            FieldLabel::RowKey {
                export: self.export,
                key,
                part: "value",
            },
            self.rule,
        )?;
        self.open_row();
        self.out.push_str(key);
        self.out.push(ROW_COLUMN_SEPARATOR);
        self.out.push_str(value);
        self.close_row();
        Ok(())
    }

    pub fn finish(self) -> String {
        self.out
    }

    fn open_row(&mut self) {
        if self.rows > 0 && matches!(self.ending, RowEnding::Separated) {
            self.out.push(ROW_TERMINATOR);
        }
        self.rows += 1;
    }

    fn close_row(&mut self) {
        if matches!(self.ending, RowEnding::Terminated) {
            self.out.push(ROW_TERMINATOR);
        }
    }
}

pub fn join_list_lines(items: &[String], list: &str) -> FfiResult<CString> {
    let mut rows = FieldRows::new(
        list,
        LIST_ITEM_RULE,
        EmptyField::Rejected,
        RowEnding::Separated,
    );
    for item in items {
        rows.push_item(item, &[])?;
    }
    to_c_string_checked(&rows.finish(), list)
}

pub fn canonicalize_lance_field_path(
    schema: &LanceSchema,
    column: &str,
    what: &'static str,
) -> FfiResult<String> {
    let column = column.trim();
    if column.is_empty() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} cannot be empty"),
        ));
    }

    let field = schema.field_case_insensitive(column).ok_or_else(|| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} not found: '{column}'"),
        )
    })?;

    schema.field_path(field.id).map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} path normalize: {err}"),
        )
    })
}

pub fn canonicalize_lance_field_paths(
    schema: &LanceSchema,
    columns: &[String],
    what: &'static str,
) -> FfiResult<Vec<String>> {
    let mut canonical = Vec::with_capacity(columns.len());
    for column in columns {
        let column = column.trim();
        if lance_core::is_system_column(column) {
            canonical.push(column.to_string());
            continue;
        }
        canonical.push(canonicalize_lance_field_path(schema, column, what)?);
    }
    Ok(canonical)
}

pub fn resolve_field_paths<Id>(
    schema: &LanceSchema,
    field_ids: &[Id],
    code: ErrorCode,
    entry: &str,
) -> FfiResult<Vec<String>>
where
    Id: Copy + std::fmt::Display + TryInto<i32>,
{
    field_ids
        .iter()
        .map(|&field_id| {
            let id = field_id.try_into().map_err(|_| {
                FfiError::new(
                    code,
                    format!(
                        "{entry}: index metadata field id {field_id} does not fit in a schema field id"
                    ),
                )
            })?;
            schema.field_path(id).map_err(|err| {
                FfiError::new(
                    code,
                    format!(
                        "{entry}: index metadata field id {field_id} does not resolve in the dataset schema: {err}"
                    ),
                )
            })
        })
        .collect()
}

pub unsafe fn cstr_to_str<'a>(ptr: *const c_char, what: &'static str) -> FfiResult<&'a str> {
    unsafe { cstr_to_str_at(ptr, what, None) }
}

pub unsafe fn cstr_to_str_at<'a>(
    ptr: *const c_char,
    what: &'static str,
    position: Option<usize>,
) -> FfiResult<&'a str> {
    let label = position.map_or_else(|| what.to_string(), |index| format!("{what}[{index}]"));
    if ptr.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{label} is null"),
        ));
    }
    let s = unsafe { CStr::from_ptr(ptr) }
        .to_str()
        .context("utf8 decode")
        .map_err(|err| FfiError::new(ErrorCode::Utf8, format!("{label} utf8: {err}")))?;
    Ok(s)
}

fn checked_slice_len<T>(len: usize, what: &str) -> FfiResult<()> {
    let max_bytes = isize::MAX as usize;
    let elem_size = std::mem::size_of::<T>();
    let total = len.checked_mul(elem_size).ok_or_else(|| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!(
                "{what} length {len} with element width {elem_size} overflows usize and the isize::MAX byte bound {max_bytes}"
            ),
        )
    })?;
    if total > max_bytes {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!(
                "{what} length {len} with element width {elem_size} needs {total} bytes, above the isize::MAX byte bound {max_bytes}"
            ),
        ));
    }
    Ok(())
}

fn checked_ptr_alignment<T>(ptr: *const T, what: &str) -> FfiResult<()> {
    let align = std::mem::align_of::<T>();
    let addr = ptr as usize;
    if !addr.is_multiple_of(align) {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} pointer {addr:#x} is not aligned to {align} bytes"),
        ));
    }
    Ok(())
}

pub unsafe fn slice_from_ptr<'a, T>(
    ptr: *const T,
    len: usize,
    what: &'static str,
) -> FfiResult<&'a [T]> {
    if ptr.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null"),
        ));
    }
    checked_ptr_alignment::<T>(ptr, what)?;
    checked_slice_len::<T>(len, what)?;
    Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
}

pub unsafe fn optional_cstr_array(
    ptr: *const *const c_char,
    len: usize,
    what: &'static str,
) -> FfiResult<Vec<String>> {
    if len == 0 {
        return Ok(Vec::new());
    }
    if ptr.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} is null with non-zero length"),
        ));
    }
    checked_ptr_alignment::<*const c_char>(ptr, what)?;
    checked_slice_len::<*const c_char>(len, what)?;

    let slice = unsafe { std::slice::from_raw_parts(ptr, len) };
    let mut out = Vec::with_capacity(len);
    for (idx, &item) in slice.iter().enumerate() {
        let s = unsafe { cstr_to_str_at(item, what, Some(idx))? };
        out.push(s.to_string());
    }
    Ok(out)
}

pub unsafe fn optional_cstr_to_string(
    ptr: *const c_char,
    what: &'static str,
) -> FfiResult<Option<String>> {
    if ptr.is_null() {
        return Ok(None);
    }
    let s = unsafe { cstr_to_str(ptr, what)? };
    if s.is_empty() {
        return Ok(None);
    }
    Ok(Some(s.to_string()))
}

pub unsafe fn options_json_text<'a>(options_json: *const c_char) -> FfiResult<Option<&'a str>> {
    if options_json.is_null() {
        return Ok(None);
    }
    let text = unsafe { CStr::from_ptr(options_json) }
        .to_str()
        .map_err(|err| FfiError::new(ErrorCode::Utf8, format!("options_json utf8: {err}")))?;
    if text.trim().is_empty() {
        return Ok(None);
    }
    Ok(Some(text))
}

pub unsafe fn parse_options_json<T>(options_json: *const c_char, what: &'static str) -> FfiResult<T>
where
    T: DeserializeOwned + Default,
{
    let Some(text) = (unsafe { options_json_text(options_json) })? else {
        return Ok(T::default());
    };
    serde_json::from_str(text).map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} options_json parse: {err}"),
        )
    })
}

pub fn parse_headers_tsv(headers_tsv: Option<&str>) -> FfiResult<Vec<(String, String)>> {
    let Some(tsv) = headers_tsv else {
        return Ok(Vec::new());
    };
    if tsv.is_empty() {
        return Ok(Vec::new());
    }
    let body = tsv.strip_suffix('\n').unwrap_or(tsv);
    let mut headers = Vec::new();
    for (index, line) in body.split('\n').enumerate() {
        let position = index + 1;
        let Some((name, value)) = line.split_once('\t') else {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!(
                    "headers_tsv line {position} '{line}' has no tab separator, and the line protocol drops such lines"
                ),
            ));
        };
        if name.is_empty() {
            return Err(FfiError::new(
                ErrorCode::InvalidArgument,
                format!(
                    "headers_tsv line {position} has an empty header name, and the line protocol drops such lines"
                ),
            ));
        }
        validate_field(
            name,
            FieldLabel::Plain(&format!("headers_tsv line {position} header name")),
            HEADER_FIELD_RULE,
        )?;
        validate_field(
            value,
            FieldLabel::Plain(&format!("headers_tsv line {position} header value")),
            HEADER_FIELD_RULE,
        )?;
        headers.push((name.to_string(), value.to_string()));
    }
    Ok(headers)
}

const DEFAULT_DELIMITER: &str = "$";

pub struct RestNamespaceParams {
    endpoint: String,
    bearer_token: Option<String>,
    api_key: Option<String>,
    delimiter: Option<String>,
    headers: Vec<(String, String)>,
}

impl RestNamespaceParams {
    pub unsafe fn from_cstr(
        endpoint: &str,
        bearer_token: *const c_char,
        api_key: *const c_char,
        delimiter: *const c_char,
        headers_tsv: *const c_char,
    ) -> FfiResult<Self> {
        let delimiter = unsafe { optional_cstr_to_string(delimiter, "delimiter")? };
        let bearer_token = unsafe { optional_cstr_to_string(bearer_token, "bearer_token")? };
        let api_key = unsafe { optional_cstr_to_string(api_key, "api_key")? };
        let headers_tsv = unsafe { optional_cstr_to_string(headers_tsv, "headers_tsv")? };
        if let Some(token) = bearer_token.as_deref() {
            validate_field(token, FieldLabel::Plain("bearer_token"), HEADER_FIELD_RULE)?;
        }
        if let Some(key) = api_key.as_deref() {
            validate_field(key, FieldLabel::Plain("api_key"), HEADER_FIELD_RULE)?;
        }
        let headers = parse_headers_tsv(headers_tsv.as_deref())?;
        Ok(Self {
            endpoint: endpoint.to_string(),
            bearer_token,
            api_key,
            delimiter,
            headers,
        })
    }

    pub fn build_namespace(self) -> RestNamespace {
        let mut builder = RestNamespaceBuilder::new(self.endpoint);
        if let Some(token) = self.bearer_token {
            builder = builder.header("Authorization", format!("Bearer {token}"));
        }
        if let Some(key) = self.api_key {
            builder = builder.header("x-api-key", key);
        }
        for (key, value) in self.headers {
            builder = builder.header(key, value);
        }
        let delimiter = self
            .delimiter
            .unwrap_or_else(|| DEFAULT_DELIMITER.to_string());
        builder.delimiter(delimiter).build()
    }
}

pub unsafe fn parse_storage_options(
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> FfiResult<HashMap<String, String>> {
    let keys = unsafe { optional_cstr_array(option_keys, options_len, "option_keys")? };
    let values = unsafe { optional_cstr_array(option_values, options_len, "option_values")? };
    if keys.len() != values.len() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "storage option keys and values differ in length",
        ));
    }
    Ok(keys.into_iter().zip(values).collect())
}

pub unsafe fn parse_optional_filter_ir(
    filter_ir: *const u8,
    filter_ir_len: usize,
    _code: ErrorCode,
    what: &'static str,
) -> FfiResult<Option<Expr>> {
    if filter_ir_len == 0 {
        return Ok(None);
    }
    if filter_ir.is_null() {
        return Err(FfiError::filter_ir_rejected(format!(
            "{what}: is null with non-zero length"
        )));
    }
    checked_slice_len::<u8>(filter_ir_len, what)
        .map_err(|err| FfiError::filter_ir_rejected(format!("{what}: {}", err.message)))?;

    let bytes = unsafe {
        slice_from_ptr(filter_ir, filter_ir_len, what)
            .map_err(|err| FfiError::filter_ir_rejected(format!("{what}: {}", err.message)))?
    };
    crate::filter_ir::parse_filter_ir(bytes)
        .map(Some)
        .map_err(|err| FfiError::filter_ir_rejected(format!("{what}: {err}")))
}

pub fn scan_window(limit: i64, offset: i64, code: ErrorCode) -> FfiResult<(Option<i64>, i64)> {
    if offset < 0 {
        return Err(FfiError::new(code, "offset must be non-negative"));
    }
    if limit < -1 {
        return Err(FfiError::new(code, "limit must be >= -1"));
    }
    let limit_opt = if limit == -1 { None } else { Some(limit) };
    Ok((limit_opt, offset))
}

pub fn u64_to_usize(v: u64, what: &'static str) -> FfiResult<usize> {
    u64_to_usize_with_code(v, what, ErrorCode::InvalidArgument)
}

pub fn u64_to_usize_with_code(v: u64, what: &'static str, code: ErrorCode) -> FfiResult<usize> {
    usize::try_from(v).map_err(|err| FfiError::new(code, format!("invalid {what}: {err}")))
}

pub fn parse_write_limits(
    max_rows_per_file: u64,
    max_rows_per_group: u64,
    max_bytes_per_file: u64,
    code: ErrorCode,
) -> FfiResult<(usize, usize, usize)> {
    Ok((
        u64_to_usize_with_code(max_rows_per_file, "max_rows_per_file", code)?,
        u64_to_usize_with_code(max_rows_per_group, "max_rows_per_group", code)?,
        u64_to_usize_with_code(max_bytes_per_file, "max_bytes_per_file", code)?,
    ))
}

pub fn nonzero_u64_to_usize(v: u64, what: &'static str) -> FfiResult<usize> {
    let v = u64_to_usize(v, what)?;
    if v == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} must be > 0"),
        ));
    }
    Ok(v)
}

pub fn nonzero_u64_to_i64(v: u64, what: &'static str) -> FfiResult<i64> {
    let v = i64::try_from(v).map_err(|err| {
        FfiError::new(ErrorCode::InvalidArgument, format!("invalid {what}: {err}"))
    })?;
    if v <= 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} must be > 0"),
        ));
    }
    Ok(v)
}

pub fn nonzero_u64_to_usize_opt(v: Option<u64>, what: &'static str) -> FfiResult<Option<usize>> {
    let Some(v) = v else {
        return Ok(None);
    };
    if v == 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} must be > 0"),
        ));
    }
    let v = usize::try_from(v).map_err(|err| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} too large: {err}"),
        )
    })?;
    Ok(Some(v))
}

pub fn before_timestamp_from_seconds(seconds: i64, what: &'static str) -> FfiResult<DateTime<Utc>> {
    if seconds < 0 {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} must be >= 0"),
        ));
    }
    let older_than = Duration::try_seconds(seconds).ok_or_else(|| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} out of range: {seconds}"),
        )
    })?;
    Utc::now().checked_sub_signed(older_than).ok_or_else(|| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("{what} out of range: {seconds}"),
        )
    })
}

pub unsafe fn dataset_handle<'a>(dataset: *mut c_void) -> FfiResult<&'a DatasetHandle> {
    if dataset.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "dataset is null"));
    }
    Ok(unsafe { &*(dataset as *const DatasetHandle) })
}

pub unsafe fn dataset_handle_mut<'a>(dataset: *mut c_void) -> FfiResult<&'a mut DatasetHandle> {
    if dataset.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "dataset is null"));
    }
    Ok(unsafe { &mut *dataset.cast::<DatasetHandle>() })
}

pub fn narrow_fragment_id(fragment_id: impl TryInto<u32>) -> Option<u32> {
    fragment_id.try_into().ok()
}

#[allow(
    clippy::unnecessary_wraps,
    reason = "the fallible signature is the uniform FFI handle-parsing contract shared by 12 \
              call sites across 6 modules; narrowing it is a cross-module refactor that does not \
              belong in a repair MR"
)]
pub unsafe fn optional_session_handle(session: *mut c_void) -> FfiResult<Option<Arc<Session>>> {
    if session.is_null() {
        return Ok(None);
    }
    let handle = unsafe { &*(session as *const SessionHandle) };
    Ok(Some(handle.session.clone()))
}

pub unsafe fn parse_metadata_update(
    key: *const c_char,
    value: *const c_char,
) -> FfiResult<(String, Option<String>)> {
    let key = unsafe { cstr_to_str(key, "key")? }.to_string();
    let value = unsafe { optional_cstr_to_string(value, "value")? };
    Ok((key, value))
}

pub fn runtime_error(err: impl std::fmt::Display) -> FfiError {
    FfiError::new(ErrorCode::Runtime, format!("runtime: {err}"))
}

pub fn runtime_failure_for(code: ErrorCode, err: impl std::fmt::Display) -> FfiError {
    FfiError::new(code, format!("runtime: {err}"))
}

pub fn is_dataset_not_found(err: &LanceError) -> bool {
    let mut current: Option<&(dyn std::error::Error + 'static)> = Some(err);
    while let Some(error) = current {
        let table_not_found = error
            .downcast_ref::<NamespaceError>()
            .is_some_and(|namespace| matches!(namespace, NamespaceError::TableNotFound { .. }));
        if table_not_found {
            return true;
        }
        if let Some(lance_error) = error.downcast_ref::<LanceError>() {
            if lance_error.is_not_found() {
                return true;
            }
            match lance_error {
                LanceError::NotFound { .. } | LanceError::DatasetNotFound { .. } => return true,
                LanceError::IO { source, .. } => {
                    let missing_object = source
                        .downcast_ref::<std::io::Error>()
                        .is_some_and(|source| source.kind() == std::io::ErrorKind::NotFound)
                        || source
                            .downcast_ref::<ObjectStoreError>()
                            .is_some_and(|source| {
                                matches!(source, ObjectStoreError::NotFound { .. })
                            });
                    if missing_object {
                        return true;
                    }
                }
                _ => {}
            }
        }
        current = error.source();
    }
    false
}

pub fn dataset_error_code(err: &LanceError, fallback: ErrorCode) -> ErrorCode {
    if is_dataset_not_found(err) {
        ErrorCode::DatasetNotFound
    } else {
        fallback
    }
}

pub fn block_on_result<T, E>(
    future: impl Future<Output = Result<T, E>>,
    code: ErrorCode,
    what: &str,
) -> FfiResult<T>
where
    E: std::fmt::Display,
{
    shutdown_result(code, what, runtime::block_on(future))
}

pub fn shutdown_result<T, E>(
    code: ErrorCode,
    what: &str,
    outcome: Result<Result<T, E>, std::io::Error>,
) -> FfiResult<T>
where
    E: std::fmt::Display,
{
    match outcome {
        Ok(Ok(value)) => Ok(value),
        Ok(Err(err)) => Err(FfiError::new(code, format!("{what}: {err}"))),
        Err(err) => Err(runtime_failure_for(code, err)),
    }
}

pub const LANCE_INTERNAL_VERSION_KEY: &str = "__hyleon_dataset_version";
pub const LANCE_INTERNAL_VISIBLE_TXIDS_KEY: &str = "__hyleon_memwal_visible_txids";
pub const LANCE_INTERNAL_OWN_TXID_KEY: &str = "__hyleon_memwal_own_txid";
pub const LANCE_INTERNAL_VISIBLE_RANGES_KEY: &str = "__hyleon_memwal_visible_ranges";

#[derive(Clone, Default)]
pub struct DatasetInternalOptions {
    pub version: Option<u64>,
    pub visibility: Option<Arc<MemWalVisibility>>,
}

fn remove_dataset_internal_options(storage_options: &mut HashMap<String, String>) {
    storage_options.remove(LANCE_INTERNAL_VERSION_KEY);
    storage_options.remove(LANCE_INTERNAL_VISIBLE_TXIDS_KEY);
    storage_options.remove(LANCE_INTERNAL_OWN_TXID_KEY);
    storage_options.remove(LANCE_INTERNAL_VISIBLE_RANGES_KEY);
}

pub fn dataset_internal_options(
    storage_options: &HashMap<String, String>,
) -> FfiResult<DatasetInternalOptions> {
    let mut options = DatasetInternalOptions::default();
    if let Some(raw) = storage_options.get(LANCE_INTERNAL_VERSION_KEY) {
        let version = raw.trim().parse::<u64>().map_err(|err| {
            FfiError::new(
                ErrorCode::InvalidArgument,
                format!("invalid internal dataset version '{raw}': {err}"),
            )
        })?;
        if version > 0 {
            options.version = Some(version);
        }
    }
    let visible = storage_options
        .get(LANCE_INTERNAL_VISIBLE_TXIDS_KEY)
        .map(|raw| {
            serde_json::from_str::<Vec<String>>(raw).map_err(|err| {
                FfiError::new(
                    ErrorCode::InvalidArgument,
                    format!("invalid internal memwal visibility: {err}"),
                )
            })
        })
        .transpose()?;
    let own_txid = storage_options
        .get(LANCE_INTERNAL_OWN_TXID_KEY)
        .filter(|value| !value.is_empty())
        .cloned();
    let ranges_raw = storage_options.get(LANCE_INTERNAL_VISIBLE_RANGES_KEY);
    let visible_ranges = match ranges_raw {
        Some(raw) => parse_visible_ranges(raw)?,
        None => VisibleMemWalRanges::default(),
    };
    if visible.is_some() || own_txid.is_some() || ranges_raw.is_some() {
        options.visibility = Some(Arc::new(MemWalVisibility {
            visible_txids: visible.unwrap_or_default().into_iter().collect(),
            own_txid,
            visible_ranges: visible_ranges.ranges,
            visible_sstables: visible_ranges.sstables,
            ranges_active: ranges_raw.is_some(),
        }));
    }
    Ok(options)
}

pub fn take_dataset_internal_options(
    storage_options: &mut HashMap<String, String>,
) -> FfiResult<DatasetInternalOptions> {
    let options = dataset_internal_options(storage_options)?;
    remove_dataset_internal_options(storage_options);
    Ok(options)
}

fn load_dataset_at_version(
    path: &str,
    storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
    fallback: ErrorCode,
    version: u64,
) -> FfiResult<Dataset> {
    match runtime::block_on(async {
        let mut builder = DatasetBuilder::from_uri(path).with_storage_options(storage_options);
        if version > 0 {
            builder = builder.with_version(version);
        }
        if let Some(session) = session {
            builder = builder.with_session(session);
        }
        builder.load().await
    }) {
        Ok(Ok(dataset)) => Ok(dataset),
        Ok(Err(err)) => Err(FfiError::new(
            dataset_error_code(&err, fallback),
            format!("dataset open '{path}': {err}"),
        )),
        Err(err) => Err(runtime_failure_for(fallback, err)),
    }
}

pub fn open_dataset_at_version(
    path: &str,
    mut storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
    fallback: ErrorCode,
    override_version: Option<u64>,
) -> FfiResult<Dataset> {
    let internal = take_dataset_internal_options(&mut storage_options)?;
    let version = override_version.or(internal.version).unwrap_or(0);
    load_dataset_at_version(path, storage_options, session, fallback, version)
}

pub fn open_dataset_arc(
    path: &str,
    mut storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
    fallback: ErrorCode,
    override_version: Option<u64>,
) -> FfiResult<Arc<Dataset>> {
    let internal = take_dataset_internal_options(&mut storage_options)?;
    let version = override_version.or(internal.version).unwrap_or(0);
    Ok(Arc::new(load_dataset_at_version(
        path,
        storage_options,
        session,
        fallback,
        version,
    )?))
}

pub fn open_dataset(
    path: &str,
    storage_options: HashMap<String, String>,
    session: Option<Arc<Session>>,
    fallback: ErrorCode,
) -> FfiResult<Dataset> {
    open_dataset_at_version(path, storage_options, session, fallback, None)
}

pub fn dataset_error(err: &LanceError, fallback: ErrorCode, what: &str) -> FfiError {
    FfiError::new(dataset_error_code(err, fallback), format!("{what}: {err}"))
}

pub fn commit_dataset_error<T>(
    handle: &mut DatasetHandle,
    dataset: Dataset,
    outcome: Result<lance::Result<T>, FfiError>,
    code: ErrorCode,
    what: &'static str,
) -> FfiResult<T> {
    match outcome {
        Ok(Ok(value)) => {
            handle.refresh(dataset);
            Ok(value)
        }
        Ok(Err(err)) => Err(dataset_error(&err, code, what)),
        Err(err) => Err(err),
    }
}

pub fn object_store_params(mut storage_options: HashMap<String, String>) -> ObjectStoreParams {
    remove_dataset_internal_options(&mut storage_options);
    let mut params = ObjectStoreParams::default();
    if !storage_options.is_empty() {
        params.storage_options_accessor = Some(Arc::new(
            StorageOptionsAccessor::with_static_options(storage_options),
        ));
    }
    params
}

pub unsafe fn stream_handle_mut<'a>(stream: *mut c_void) -> FfiResult<&'a mut StreamHandle> {
    if stream.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "stream is null"));
    }
    Ok(unsafe { &mut *stream.cast::<StreamHandle>() })
}

pub unsafe fn schema_handle<'a>(schema: *mut c_void) -> FfiResult<&'a SchemaHandle> {
    if schema.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "schema is null"));
    }
    Ok(unsafe { &*(schema as *const SchemaHandle) })
}

pub unsafe fn batch_handle<'a>(batch: *mut c_void) -> FfiResult<&'a RecordBatch> {
    if batch.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "batch is null"));
    }
    Ok(unsafe { &*(batch as *const RecordBatch) })
}

pub unsafe fn merge_handle<'a>(merge_handle: *mut c_void) -> FfiResult<&'a MergeHandle> {
    if merge_handle.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "merge_handle is null",
        ));
    }
    Ok(unsafe { &*(merge_handle as *const MergeHandle) })
}

pub unsafe fn merge_handle_mut<'a>(merge_handle: *mut c_void) -> FfiResult<&'a mut MergeHandle> {
    if merge_handle.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "merge_handle is null",
        ));
    }
    Ok(unsafe { &mut *merge_handle.cast::<MergeHandle>() })
}

pub unsafe fn writer_handle<'a>(writer: *mut c_void) -> FfiResult<&'a WriterHandle> {
    if writer.is_null() {
        return Err(FfiError::new(ErrorCode::InvalidArgument, "writer is null"));
    }
    Ok(unsafe { &*(writer as *const WriterHandle) })
}

pub fn schema_to_ffi_arrow_schema(schema: &Schema) -> FfiResult<arrow::ffi::FFI_ArrowSchema> {
    let data_type = arrow::datatypes::DataType::Struct(exported_fields(schema));
    arrow::ffi::FFI_ArrowSchema::try_from(&data_type)
        .map_err(|err| FfiError::new(ErrorCode::SchemaExport, format!("schema export: {err}")))
}

const LANCE_JSON_EXTENSION: &str = "lance.json";

fn exported_fields(schema: &Schema) -> arrow::datatypes::Fields {
    let fields: Vec<arrow::datatypes::FieldRef> = schema
        .fields()
        .iter()
        .map(|field| {
            let is_lance_json = field
                .metadata()
                .get("ARROW:extension:name")
                .is_some_and(|name| name == LANCE_JSON_EXTENSION);
            if !is_lance_json || field.data_type() != &DataType::LargeBinary {
                return field.clone();
            }
            let mut exported = field.as_ref().clone().with_data_type(DataType::Binary);
            exported.set_metadata(field.metadata().clone());
            Arc::new(exported)
        })
        .collect();
    fields.into()
}

pub fn logical_arrow_schema(schema: &Schema) -> Schema {
    let fields: Vec<arrow::datatypes::FieldRef> = schema
        .fields()
        .iter()
        .map(|field| Arc::new(lance_arrow::json::lance_json_to_arrow_json(field)))
        .collect();
    Schema::new_with_metadata(fields, schema.metadata().clone())
}

#[cfg(test)]
mod tests {
    use super::super::output::{
        to_c_code, to_c_handle, to_c_handle_with_string_out, to_c_i64, to_c_owned_string,
        to_c_status, to_c_status_with_out,
    };
    use super::*;
    use crate::error::{
        clear_last_error, lance_free_string, lance_last_error_code, lance_last_error_message,
        set_last_error,
    };

    use super::super::test_support::last_error_message;

    #[test]
    fn to_c_status_clears_a_stale_error_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        assert_eq!(to_c_status(Ok(())), 0);
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
    }

    #[test]
    fn to_c_status_reports_the_error_on_failure() {
        clear_last_error();
        assert_eq!(
            to_c_status(Err(FfiError::new(
                ErrorCode::InvalidArgument,
                "bad argument",
            ))),
            -1
        );
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = lance_last_error_message();
        assert!(!message.is_null());
        let text = unsafe { CStr::from_ptr(message) }
            .to_str()
            .expect("utf8")
            .to_string();
        unsafe {
            lance_free_string(message);
        }
        assert_eq!(text, "bad argument");
    }

    #[test]
    fn to_c_handle_clears_a_stale_error_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        let handle = to_c_handle(Ok(7usize));
        assert!(!handle.is_null());
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
        unsafe {
            drop(Box::from_raw(handle.cast::<usize>()));
        }
    }

    #[test]
    fn to_c_handle_reports_the_error_on_failure() {
        clear_last_error();
        let handle =
            to_c_handle::<usize>(Err(FfiError::new(ErrorCode::InvalidArgument, "no handle")));
        assert!(handle.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        assert_eq!(last_error_message(), "no handle");
    }

    #[test]
    fn to_c_handle_with_string_out_writes_the_handle_and_the_text() {
        let mut out: *mut c_char = ptr::null_mut();
        let handle = to_c_handle_with_string_out(&raw mut out, "table uri", || {
            Ok::<_, FfiError>((7usize, "file:///w/events.lance".to_string()))
        });
        assert!(!handle.is_null());
        assert_eq!(lance_last_error_code(), 0);
        assert!(!out.is_null());
        let text = unsafe { CStr::from_ptr(out) }
            .to_str()
            .expect("utf8")
            .to_string();
        assert_eq!(text, "file:///w/events.lance");
        unsafe {
            lance_free_string(out);
            drop(Box::from_raw(handle.cast::<usize>()));
        }
    }

    #[test]
    fn to_c_handle_with_string_out_keeps_a_null_out_on_failure() {
        let mut out: *mut c_char = ptr::null_mut();
        let handle = to_c_handle_with_string_out::<usize, _>(&raw mut out, "table uri", || {
            Err::<(usize, String), FfiError>(FfiError::new(ErrorCode::DatasetOpen, "open failed"))
        });
        assert!(handle.is_null());
        assert!(out.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::DatasetOpen as i32);
        assert_eq!(last_error_message(), "open failed");
    }

    #[test]
    fn to_c_handle_with_string_out_ignores_a_null_out() {
        let handle = to_c_handle_with_string_out(ptr::null_mut(), "table uri", || {
            Ok::<_, FfiError>((7usize, "unused".to_string()))
        });
        assert!(!handle.is_null());
        assert_eq!(lance_last_error_code(), 0);
        unsafe {
            drop(Box::from_raw(handle.cast::<usize>()));
        }
    }

    #[test]
    fn to_c_owned_string_clears_a_stale_error_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        let value = to_c_owned_string(Ok(CString::new("events.lance").unwrap()));
        assert!(!value.is_null());
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
        let text = unsafe { CStr::from_ptr(value) }
            .to_str()
            .expect("utf8")
            .to_string();
        assert_eq!(text, "events.lance");
        unsafe {
            lance_free_string(value);
        }
    }

    #[test]
    fn to_c_owned_string_reports_the_error_on_failure() {
        clear_last_error();
        let value = to_c_owned_string(Err(FfiError::new(ErrorCode::Utf8, "bad text")));
        assert!(value.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::Utf8 as i32);
        assert_eq!(last_error_message(), "bad text");
    }

    #[test]
    fn to_c_string_checked_keeps_nul_free_values() {
        let value = "file:///warehouse/events.lance";
        let converted = to_c_string_checked(value, "location").expect("value converts");
        assert_eq!(converted.as_bytes(), value.as_bytes());
    }

    #[test]
    fn to_c_string_checked_reports_embedded_nul() {
        let err = to_c_string_checked("file:///warehouse/ev\0ents.lance", "table uri")
            .expect_err("embedded NUL must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(err.message.contains("table uri"), "{}", err.message);
        assert!(err.message.contains("embedded NUL"), "{}", err.message);
        assert!(err.message.contains("offset 20"), "{}", err.message);
    }

    #[test]
    fn to_c_strings_checked_keeps_nul_free_values() {
        let values = ["events", "sensor.readings"];
        let converted = to_c_strings_checked(values, "field name").expect("values convert");
        let exported: Vec<&[u8]> = converted.iter().map(CString::as_bytes).collect();
        assert_eq!(
            exported,
            vec![b"events".as_slice(), b"sensor.readings".as_slice()]
        );
    }

    #[test]
    fn to_c_strings_checked_reports_embedded_nul() {
        let values = ["events", "sensor\0readings"];
        let err = to_c_strings_checked(values, "field name").expect_err("embedded NUL must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(err.message.contains("field name"), "{}", err.message);
        assert!(err.message.contains("embedded NUL"), "{}", err.message);
        assert!(err.message.contains("offset 6"), "{}", err.message);
    }

    #[test]
    fn join_list_lines_keeps_separator_free_items() {
        let items = vec!["events.lance".to_string(), "dim users.lance".to_string()];
        let joined = join_list_lines(&items, "tables").expect("separator-free items join");
        assert_eq!(joined.as_bytes(), b"events.lance\ndim users.lance");
    }

    #[test]
    fn join_list_lines_rejects_a_newline_in_an_item() {
        let items = vec!["ok.lance".to_string(), "a\nb.lance".to_string()];
        let err = join_list_lines(&items, "tables").expect_err("a newline must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("tables"), "{}", err.message);
        assert!(err.message.contains("item 2"), "{}", err.message);
        assert!(err.message.contains("newline"), "{}", err.message);
    }

    #[test]
    fn join_list_lines_rejects_a_tab_in_an_item() {
        let items = vec!["a\tb.lance".to_string()];
        let err = join_list_lines(&items, "tables").expect_err("a tab must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("item 1"), "{}", err.message);
        assert!(err.message.contains("tab"), "{}", err.message);
    }

    #[test]
    fn join_list_lines_rejects_an_embedded_nul() {
        let items = vec!["a\0b.lance".to_string()];
        let err = join_list_lines(&items, "tables").expect_err("an embedded NUL must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(err.message.contains("embedded NUL"), "{}", err.message);
        assert!(err.message.contains("item 1"), "{}", err.message);
    }

    #[test]
    fn join_list_lines_rejects_an_empty_item() {
        let items = vec!["keep.lance".to_string(), String::new()];
        let err = join_list_lines(&items, "tables").expect_err("an empty item must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("item 2"), "{}", err.message);
        assert!(err.message.contains("empty"), "{}", err.message);
    }

    #[test]
    fn join_list_lines_keeps_an_empty_list_empty() {
        let joined = join_list_lines(&[], "tables").expect("an empty list joins");
        assert_eq!(joined.as_bytes(), b"");
    }

    #[test]
    fn validate_field_rejects_only_the_callers_byte_set() {
        let newline_only = FieldRule {
            rejected: &[('\n', "newline")],
            protocol: "test protocol",
        };
        validate_field(
            "dim users.lance",
            FieldLabel::Plain("tables item 1"),
            newline_only,
        )
        .expect("a tab outside the byte set passes");

        let err = validate_field(
            "a\nb.lance",
            FieldLabel::Plain("tables item 1"),
            newline_only,
        )
        .expect_err("a byte inside the byte set must fail");

        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("test protocol"), "{}", err.message);
        assert!(err.message.contains("offset 1"), "{}", err.message);
    }

    #[test]
    fn field_rows_end_every_row_with_the_chosen_terminator() {
        let mut terminated = FieldRows::new(
            "metadata",
            TSV_FIELD_RULE,
            EmptyField::Allowed,
            RowEnding::Terminated,
        );
        terminated
            .push_key_value("owner", "eric")
            .expect("row appends");
        terminated
            .push_key_value("team", "storage")
            .expect("row appends");
        assert_eq!(terminated.finish(), "owner\teric\nteam\tstorage\n");

        let mut separated = FieldRows::new(
            "metadata",
            TSV_FIELD_RULE,
            EmptyField::Allowed,
            RowEnding::Separated,
        );
        separated
            .push_key_value("owner", "eric")
            .expect("row appends");
        separated
            .push_key_value("team", "storage")
            .expect("row appends");
        assert_eq!(separated.finish(), "owner\teric\nteam\tstorage");
    }

    #[test]
    fn field_rows_keep_an_empty_value_and_reject_an_empty_item() {
        let mut values = FieldRows::new(
            "metadata",
            TSV_FIELD_RULE,
            EmptyField::Allowed,
            RowEnding::Terminated,
        );
        values
            .push_key_value("owner", "")
            .expect("an empty value is written");
        assert_eq!(values.finish(), "owner\t\n");

        let mut items = FieldRows::new(
            "tables",
            LIST_ITEM_RULE,
            EmptyField::Rejected,
            RowEnding::Separated,
        );
        let err = items
            .push_item("", &[])
            .expect_err("an empty item must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("item 1"), "{}", err.message);
        assert!(items.finish().is_empty());
    }

    #[test]
    fn field_rows_append_constant_columns_after_the_item() {
        let mut rows = FieldRows::new(
            "listing",
            LIST_ITEM_RULE,
            EmptyField::Rejected,
            RowEnding::Terminated,
        );
        rows.push_item("events.bin", &["file"])
            .expect("row appends");
        rows.push_item("nested", &["dir"]).expect("row appends");
        assert_eq!(rows.finish(), "events.bin\tfile\nnested\tdir\n");
    }

    #[test]
    fn parse_headers_tsv_splits_each_line_at_its_first_tab() {
        let parsed = parse_headers_tsv(Some("x-one\t1\tvalue\nx-two\t2\n"))
            .expect("a well formed headers_tsv parses");
        assert_eq!(
            parsed,
            vec![
                ("x-one".to_string(), "1\tvalue".to_string()),
                ("x-two".to_string(), "2".to_string()),
            ]
        );
        let without_trailing_newline =
            parse_headers_tsv(Some("x-one\t1")).expect("a single header line parses");
        assert_eq!(
            without_trailing_newline,
            vec![("x-one".to_string(), "1".to_string())]
        );
    }

    #[test]
    fn parse_headers_tsv_treats_absent_and_empty_as_no_headers() {
        assert!(parse_headers_tsv(None)
            .expect("an absent headers_tsv is no headers")
            .is_empty());
        assert!(parse_headers_tsv(Some(""))
            .expect("an empty headers_tsv is no headers")
            .is_empty());
    }

    #[test]
    fn parse_headers_tsv_rejects_a_line_without_a_tab() {
        let err = parse_headers_tsv(Some("x-one\t1\nno-tab\n"))
            .expect_err("a line without a tab must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("line 2"), "{}", err.message);
        assert!(err.message.contains("no tab separator"), "{}", err.message);
        assert!(err.message.contains("no-tab"), "{}", err.message);
    }

    #[test]
    fn parse_headers_tsv_rejects_an_empty_header_name() {
        let err =
            parse_headers_tsv(Some("\tempty-key\n")).expect_err("an empty header name must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("line 1"), "{}", err.message);
        assert!(err.message.contains("empty header name"), "{}", err.message);
    }

    #[test]
    fn parse_headers_tsv_rejects_a_blank_line() {
        let err =
            parse_headers_tsv(Some("x-one\t1\n\nx-two\t2\n")).expect_err("a blank line must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("line 2"), "{}", err.message);
        assert!(err.message.contains("no tab separator"), "{}", err.message);
    }

    #[test]
    fn parse_headers_tsv_rejects_line_breaks_in_a_name_or_value() {
        let name = parse_headers_tsv(Some("x-one\r\t1\n")).expect_err("a CR in the name must fail");
        assert!(matches!(name.code, ErrorCode::InvalidArgument));
        assert!(name.message.contains("header name"), "{}", name.message);
        assert!(name.message.contains("carriage return"), "{}", name.message);

        let value =
            parse_headers_tsv(Some("x-one\t1\r\n")).expect_err("a CR in the value must fail");
        assert!(matches!(value.code, ErrorCode::InvalidArgument));
        assert!(value.message.contains("header value"), "{}", value.message);
        assert!(
            value.message.contains("carriage return"),
            "{}",
            value.message
        );

        let newline =
            parse_headers_tsv(Some("x-one\t1\nx-two\n")).expect_err("a tabless line must fail");
        assert!(matches!(newline.code, ErrorCode::InvalidArgument));
    }

    #[test]
    fn parse_headers_tsv_rejects_an_embedded_nul() {
        let err = parse_headers_tsv(Some("x-one\t1\0")).expect_err("an embedded NUL must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(err.message.contains("embedded NUL"), "{}", err.message);
    }

    #[test]
    fn rest_namespace_params_rejects_line_breaks_in_the_credentials() {
        let endpoint = "https://example.test";
        let token = CString::new("tok\nen").unwrap();
        let err = unsafe {
            RestNamespaceParams::from_cstr(
                endpoint,
                token.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
            )
        }
        .err()
        .expect("a newline in bearer_token must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("bearer_token"), "{}", err.message);
        assert!(err.message.contains("newline"), "{}", err.message);

        let key = CString::new("key\rvalue").unwrap();
        let err = unsafe {
            RestNamespaceParams::from_cstr(
                endpoint,
                std::ptr::null(),
                key.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
            )
        }
        .err()
        .expect("a carriage return in api_key must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("api_key"), "{}", err.message);
        assert!(err.message.contains("carriage return"), "{}", err.message);
    }

    #[test]
    fn rest_namespace_params_rejects_a_malformed_headers_tsv() {
        let endpoint = "https://example.test";
        let tsv = CString::new("x-one\t1\nno-tab\n").unwrap();
        let err = unsafe {
            RestNamespaceParams::from_cstr(
                endpoint,
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                tsv.as_ptr(),
            )
        }
        .err()
        .expect("a malformed headers_tsv must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("line 2"), "{}", err.message);
        assert!(err.message.contains("no tab separator"), "{}", err.message);
    }

    #[test]
    fn rest_namespace_params_accepts_absent_and_valid_headers() {
        let endpoint = "https://example.test";
        let absent = unsafe {
            RestNamespaceParams::from_cstr(
                endpoint,
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
            )
        }
        .expect("absent headers are valid");
        assert!(absent.headers.is_empty());

        let tsv = CString::new("x-one\t1\nx-two\t2\n").unwrap();
        let valid = unsafe {
            RestNamespaceParams::from_cstr(
                endpoint,
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                tsv.as_ptr(),
            )
        }
        .expect("well formed headers are valid");
        assert_eq!(
            valid.headers,
            vec![
                ("x-one".to_string(), "1".to_string()),
                ("x-two".to_string(), "2".to_string()),
            ]
        );
    }

    #[test]
    fn optional_cstr_to_string_treats_null_and_empty_as_absent() {
        assert_eq!(
            unsafe { optional_cstr_to_string(std::ptr::null(), "headers_tsv") }.unwrap(),
            None::<String>
        );
        let empty = CString::new("").unwrap();
        assert_eq!(
            unsafe { optional_cstr_to_string(empty.as_ptr(), "headers_tsv") }.unwrap(),
            None::<String>
        );
        let token = CString::new("token").unwrap();
        assert_eq!(
            unsafe { optional_cstr_to_string(token.as_ptr(), "headers_tsv") }.unwrap(),
            Some("token".to_string())
        );
    }

    #[test]
    fn slice_from_ptr_rejects_a_len_above_the_isize_max_byte_bound() {
        let values = [7u64, 8, 9];
        let err = unsafe { slice_from_ptr(values.as_ptr(), usize::MAX, "row_ids") }
            .expect_err("an oversized length must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("row_ids"), "{}", err.message);
        assert!(err.message.contains("isize::MAX"), "{}", err.message);
    }

    #[test]
    fn slice_from_ptr_keeps_a_valid_len() {
        let values = [7u64, 8, 9];
        let slice =
            unsafe { slice_from_ptr(values.as_ptr(), values.len(), "row_ids") }.expect("valid");
        assert_eq!(slice, values.as_slice());
    }

    #[test]
    fn slice_from_ptr_rejects_a_misaligned_u64_ptr() {
        let values = [7u64, 8, 9];
        #[allow(
            clippy::cast_ptr_alignment,
            reason = "the fixture is deliberately misaligned so slice_from_ptr can be shown to \
                      reject it; align the cast and the test would stop testing alignment"
        )]
        let misaligned = unsafe { values.as_ptr().cast::<u8>().add(1) }.cast::<u64>();
        let err = unsafe { slice_from_ptr(misaligned, 1, "row_ids") }
            .expect_err("a misaligned pointer must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("row_ids"), "{}", err.message);
        assert!(err.message.contains("aligned"), "{}", err.message);
    }

    #[test]
    fn slice_from_ptr_rejects_a_misaligned_f32_ptr() {
        let values = [1.5f32, 2.5, 3.5];
        #[allow(
            clippy::cast_ptr_alignment,
            reason = "the fixture is deliberately misaligned so slice_from_ptr can be shown to \
                      reject it; align the cast and the test would stop testing alignment"
        )]
        let misaligned = unsafe { values.as_ptr().cast::<u8>().add(1) }.cast::<f32>();
        let err = unsafe { slice_from_ptr(misaligned, 1, "query_values") }
            .expect_err("a misaligned pointer must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("query_values"), "{}", err.message);
        assert!(err.message.contains("aligned"), "{}", err.message);
    }

    #[test]
    fn slice_from_ptr_keeps_an_aligned_f32_ptr() {
        let values = [1.5f32, 2.5, 3.5];
        let slice = unsafe { slice_from_ptr(values.as_ptr(), values.len(), "query_values") }
            .expect("an aligned pointer is valid");
        assert_eq!(slice, values.as_slice());
    }

    #[test]
    fn optional_cstr_array_rejects_a_misaligned_ptr() {
        let name = CString::new("events").unwrap();
        let items = [name.as_ptr()];
        #[allow(
            clippy::cast_ptr_alignment,
            reason = "the fixture is deliberately misaligned so optional_cstr_array can be shown \
                      to reject it; align the cast and the test would stop testing alignment"
        )]
        let misaligned = unsafe { items.as_ptr().cast::<u8>().add(1) }.cast::<*const c_char>();
        let err = unsafe { optional_cstr_array(misaligned, 1, "columns") }
            .expect_err("a misaligned pointer must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("columns"), "{}", err.message);
        assert!(err.message.contains("aligned"), "{}", err.message);
    }

    #[test]
    fn optional_cstr_array_rejects_a_len_above_the_isize_max_byte_bound() {
        let name = CString::new("events").unwrap();
        let items = [name.as_ptr()];
        let err = unsafe { optional_cstr_array(items.as_ptr(), usize::MAX, "columns") }
            .expect_err("an oversized length must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("columns"), "{}", err.message);
        assert!(err.message.contains("isize::MAX"), "{}", err.message);
    }

    #[test]
    fn optional_cstr_array_keeps_a_valid_len() {
        let first = CString::new("events").unwrap();
        let second = CString::new("sensor.readings").unwrap();
        let items = [first.as_ptr(), second.as_ptr()];
        let out = unsafe { optional_cstr_array(items.as_ptr(), items.len(), "columns") }
            .expect("valid length");
        assert_eq!(
            out,
            vec!["events".to_string(), "sensor.readings".to_string()]
        );
    }

    #[test]
    fn optional_cstr_array_keeps_a_zero_len_empty() {
        let out = unsafe { optional_cstr_array(ptr::null(), 0, "columns") }
            .expect("a zero length is an empty array");
        assert!(out.is_empty());
    }

    #[test]
    fn optional_cstr_array_reports_the_position_of_a_null_element() {
        let first = CString::new("events").unwrap();
        let items = [first.as_ptr(), ptr::null()];
        let err = unsafe { optional_cstr_array(items.as_ptr(), items.len(), "columns") }
            .expect_err("a null element must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "columns[1] is null");
    }

    #[test]
    fn optional_cstr_array_reports_the_position_of_an_invalid_utf8_element() {
        let first = CString::new("events").unwrap();
        let broken = CString::new(vec![0xffu8]).unwrap();
        let items = [first.as_ptr(), broken.as_ptr()];
        let err = unsafe { optional_cstr_array(items.as_ptr(), items.len(), "columns") }
            .expect_err("an invalid utf8 element must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(
            err.message.starts_with("columns[1] utf8: "),
            "unexpected message: {}",
            err.message
        );
    }

    #[test]
    fn cstr_to_str_at_appends_the_position_to_the_label() {
        let value = CString::new("tag").unwrap();
        assert_eq!(
            unsafe { cstr_to_str_at(value.as_ptr(), "set_columns", Some(3)) }.unwrap(),
            "tag"
        );

        let err = unsafe { cstr_to_str_at(ptr::null(), "set_columns", Some(3)) }
            .expect_err("a null pointer must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "set_columns[3] is null");

        let broken = CString::new(vec![0xffu8]).unwrap();
        let err = unsafe { cstr_to_str_at(broken.as_ptr(), "set_columns", Some(3)) }
            .expect_err("invalid utf8 must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(
            err.message.starts_with("set_columns[3] utf8: "),
            "unexpected message: {}",
            err.message
        );
    }

    #[test]
    fn cstr_to_str_at_without_a_position_matches_cstr_to_str() {
        let value = CString::new("tag").unwrap();
        assert_eq!(
            unsafe { cstr_to_str_at(value.as_ptr(), "key", None) }.unwrap(),
            "tag"
        );

        let err = unsafe { cstr_to_str_at(ptr::null(), "key", None) }
            .expect_err("a null pointer must fail");
        assert_eq!(err.message, "key is null");

        let broken = CString::new(vec![0xffu8]).unwrap();
        let err = unsafe { cstr_to_str_at(broken.as_ptr(), "key", None) }
            .expect_err("invalid utf8 must fail");
        assert!(
            err.message.starts_with("key utf8: "),
            "unexpected message: {}",
            err.message
        );
    }

    #[test]
    fn parse_metadata_update_names_the_key_and_the_value() {
        let key = CString::new("owner").unwrap();
        let value = CString::new("hyleon").unwrap();
        let parsed = unsafe { parse_metadata_update(key.as_ptr(), value.as_ptr()) }.unwrap();
        assert_eq!(parsed, ("owner".to_string(), Some("hyleon".to_string())));

        let deleted = unsafe { parse_metadata_update(key.as_ptr(), ptr::null()) }.unwrap();
        assert_eq!(deleted, ("owner".to_string(), None));

        let err = unsafe { parse_metadata_update(ptr::null(), value.as_ptr()) }
            .expect_err("a null key must fail");
        assert_eq!(err.message, "key is null");

        let broken = CString::new(vec![0xffu8]).unwrap();
        let err = unsafe { parse_metadata_update(broken.as_ptr(), value.as_ptr()) }
            .expect_err("an invalid utf8 key must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(
            err.message.starts_with("key utf8: "),
            "unexpected message: {}",
            err.message
        );
    }

    #[test]
    fn parse_metadata_update_reports_an_invalid_utf8_value_under_the_value_label() {
        let key = CString::new("owner").unwrap();
        let broken = CString::new(vec![0xffu8]).unwrap();
        let err = unsafe { parse_metadata_update(key.as_ptr(), broken.as_ptr()) }
            .expect_err("an invalid utf8 value must fail");
        assert!(matches!(err.code, ErrorCode::Utf8));
        assert!(
            err.message.starts_with("value utf8: "),
            "unexpected message: {}",
            err.message
        );
    }

    #[test]
    fn parse_metadata_update_treats_an_empty_value_as_absent() {
        let key = CString::new("owner").unwrap();
        let empty = CString::new("").unwrap();
        let parsed = unsafe { parse_metadata_update(key.as_ptr(), empty.as_ptr()) }.unwrap();
        assert_eq!(parsed, ("owner".to_string(), None));
    }

    #[test]
    fn parse_optional_filter_ir_rejects_a_len_above_the_isize_max_byte_bound() {
        let filter_ir = b"LFT1\x02\x00";
        let err = unsafe {
            parse_optional_filter_ir(
                filter_ir.as_ptr(),
                usize::MAX,
                ErrorCode::InvalidArgument,
                "filter_ir",
            )
        }
        .expect_err("an oversized length must fail");
        assert!(matches!(err.code, ErrorCode::FilterIrRejected));
        assert!(err.message.contains("filter_ir"), "{}", err.message);
        assert!(err.message.contains("isize::MAX"), "{}", err.message);
    }

    #[test]
    fn parse_optional_filter_ir_keeps_a_valid_len() {
        let filter_ir = b"LFT1\x02\x00";
        let parsed = unsafe {
            parse_optional_filter_ir(
                filter_ir.as_ptr(),
                filter_ir.len(),
                ErrorCode::InvalidArgument,
                "filter_ir",
            )
        }
        .expect("a valid filter_ir parses");
        assert!(parsed.is_some());
    }

    #[test]
    fn parse_optional_filter_ir_keeps_a_zero_len_absent() {
        let absent = unsafe {
            parse_optional_filter_ir(ptr::null(), 0, ErrorCode::InvalidArgument, "filter_ir")
        }
        .expect("a zero length is no filter");
        assert!(absent.is_none());
    }

    #[test]
    fn parse_optional_filter_ir_reports_a_truncated_magic_as_a_rejected_filter_ir() {
        let filter_ir = b"LFT";
        let err = unsafe {
            parse_optional_filter_ir(
                filter_ir.as_ptr(),
                filter_ir.len(),
                ErrorCode::DatasetScan,
                "filter_ir",
            )
        }
        .expect_err("a truncated magic must fail");
        assert!(matches!(err.code, ErrorCode::FilterIrRejected));
        assert!(err.rejected_filter_ir);
        assert!(err.message.contains("is too short"), "{}", err.message);
    }

    #[test]
    fn parse_optional_filter_ir_reports_a_mismatched_magic_as_a_rejected_filter_ir() {
        let filter_ir = b"XXXX";
        let err = unsafe {
            parse_optional_filter_ir(
                filter_ir.as_ptr(),
                filter_ir.len(),
                ErrorCode::DatasetScan,
                "filter_ir",
            )
        }
        .expect_err("a mismatched magic must fail");
        assert!(matches!(err.code, ErrorCode::FilterIrRejected));
        assert!(err.rejected_filter_ir);
        assert!(err.message.contains("magic mismatch"), "{}", err.message);
    }

    #[test]
    fn parse_optional_filter_ir_reports_a_null_filter_ir_as_a_rejected_filter_ir() {
        let err = unsafe {
            parse_optional_filter_ir(ptr::null(), 4, ErrorCode::DatasetScan, "filter_ir")
        }
        .expect_err("a null filter_ir with a length must fail");
        assert!(matches!(err.code, ErrorCode::FilterIrRejected));
        assert!(err.rejected_filter_ir);
        assert!(err.message.contains("null"), "{}", err.message);
    }

    #[test]
    fn parse_optional_filter_ir_reports_a_truncated_payload_as_a_rejected_filter_ir() {
        let filter_ir = b"LFT1\x02";
        let err = unsafe {
            parse_optional_filter_ir(
                filter_ir.as_ptr(),
                filter_ir.len(),
                ErrorCode::DatasetScan,
                "filter_ir",
            )
        }
        .expect_err("a truncated payload must fail");
        assert!(matches!(err.code, ErrorCode::FilterIrRejected));
    }

    #[test]
    fn block_on_result_keeps_the_value_of_a_successful_future() {
        let value = block_on_result(
            std::future::ready(Ok::<_, String>(7u32)),
            ErrorCode::DatasetOpen,
            "dataset open",
        )
        .expect("a successful future yields its value");
        assert_eq!(value, 7);
    }

    #[test]
    fn block_on_result_maps_the_inner_error_with_the_requested_code_and_prefix() {
        let err = block_on_result(
            std::future::ready(Err::<u32, _>("missing".to_string())),
            ErrorCode::DatasetOpen,
            "dataset open",
        )
        .expect_err("an inner error fails the call");
        assert!(matches!(err.code, ErrorCode::DatasetOpen));
        assert_eq!(err.message, "dataset open: missing");
    }

    fn namespace_failure(error: NamespaceError) -> LanceError {
        LanceError::namespace_source(Box::new(LanceError::from(error)))
    }

    #[test]
    fn test_namespace_table_not_found_below_both_wrappers() {
        let error = namespace_failure(NamespaceError::TableNotFound {
            message: "empty".to_string(),
        });
        assert!(is_dataset_not_found(&error));
    }

    #[test]
    fn test_another_namespace_failure_stays_an_open_error() {
        let error = namespace_failure(NamespaceError::NamespaceNotFound {
            message: "empty".to_string(),
        });
        assert!(!is_dataset_not_found(&error));
    }

    #[test]
    fn test_missing_object_is_not_found() {
        assert!(is_dataset_not_found(&LanceError::not_found(
            "ns/empty.lance"
        )));
        assert!(is_dataset_not_found(&LanceError::dataset_not_found(
            "ns/empty.lance",
            Box::new(std::io::Error::from(std::io::ErrorKind::NotFound)),
        )));
        assert!(is_dataset_not_found(&LanceError::io_source(Box::new(
            std::io::Error::from(std::io::ErrorKind::NotFound),
        ))));
    }

    #[test]
    fn test_unreadable_dataset_is_not_not_found() {
        let permission = LanceError::io_source(Box::new(std::io::Error::from(
            std::io::ErrorKind::PermissionDenied,
        )));
        assert!(!is_dataset_not_found(&permission));

        assert!(!is_dataset_not_found(&LanceError::io_source(Box::new(
            permission
        ))));
    }

    #[test]
    fn runtime_error_keeps_the_runtime_code_and_message_prefix() {
        let err = runtime_error(std::io::Error::other("threads unavailable"));
        assert!(matches!(err.code, ErrorCode::Runtime));
        assert_eq!(err.message, "runtime: threads unavailable");
    }

    #[test]
    fn runtime_failure_for_keeps_the_requested_operation_code() {
        let err = runtime_failure_for(
            ErrorCode::DatasetDelete,
            std::io::Error::other("threads unavailable"),
        );
        assert!(matches!(err.code, ErrorCode::DatasetDelete));
        assert_eq!(err.message, "runtime: threads unavailable");
    }

    #[test]
    fn block_on_result_reports_a_runtime_failure_with_the_requested_code() {
        let err = shutdown_result::<u32, String>(
            ErrorCode::DatasetMerge,
            "dataset merge",
            Err(std::io::Error::other("threads unavailable")),
        )
        .expect_err("a runtime failure fails the call");
        assert!(matches!(err.code, ErrorCode::DatasetMerge));
        assert_eq!(err.message, "runtime: threads unavailable");
    }

    #[test]
    fn shutdown_result_keeps_the_inner_error_mapping() {
        let err = shutdown_result(
            ErrorCode::DatasetDelete,
            "dataset delete",
            Ok(Err::<u32, _>("bad fragment".to_string())),
        )
        .expect_err("an inner error fails the call");
        assert!(matches!(err.code, ErrorCode::DatasetDelete));
        assert_eq!(err.message, "dataset delete: bad fragment");
    }

    #[test]
    fn open_dataset_reports_a_missing_dataset_as_dataset_not_found() {
        let path = super::super::test_support::temp_dir("util-open-missing");
        let uri = path.join("absent.lance").to_string_lossy().to_string();
        let err = open_dataset(&uri, HashMap::new(), None, ErrorCode::DatasetMerge)
            .expect_err("a missing dataset fails the call");
        assert!(matches!(err.code, ErrorCode::DatasetNotFound));
        assert_eq!(err.code as i32, 55);
        assert!(
            err.message.starts_with(&format!("dataset open '{uri}': ")),
            "unexpected message: {}",
            err.message
        );
    }

    fn resolve_field_paths_schema() -> LanceSchema {
        let arrow = Schema::new(vec![arrow::datatypes::Field::new(
            "id",
            DataType::Int64,
            false,
        )]);
        let mut schema = LanceSchema::try_from(&arrow).expect("schema builds");
        schema.set_field_id(None);
        schema
    }

    #[test]
    fn resolve_field_paths_returns_a_known_field_path() {
        let schema = resolve_field_paths_schema();
        let good = u32::try_from(schema.fields[0].id).expect("field ids fit in u32");

        assert_eq!(
            resolve_field_paths(
                &schema,
                &[good],
                ErrorCode::DatasetListIndices,
                "test_entry"
            )
            .expect("a known field id resolves"),
            vec!["id".to_string()]
        );
    }

    #[test]
    fn resolve_field_paths_rejects_an_unresolved_field_id() {
        let schema = resolve_field_paths_schema();
        let good = u32::try_from(schema.fields[0].id).expect("field ids fit in u32");
        let missing =
            u32::try_from(schema.max_field_id().unwrap_or(-1) + 1).expect("field ids fit in u32");

        let err = resolve_field_paths(
            &schema,
            &[good, missing],
            ErrorCode::DatasetListIndices,
            "test_entry",
        )
        .expect_err("an unresolved field id must fail");

        assert!(matches!(err.code, ErrorCode::DatasetListIndices));
        assert!(err.message.contains("test_entry"), "{}", err.message);
        assert!(
            err.message.contains(&format!("field id {missing}")),
            "{}",
            err.message
        );
    }

    #[test]
    fn to_c_i64_clears_a_stale_error_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        assert_eq!(to_c_i64(Ok(7)), 7);
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
    }

    #[test]
    fn to_c_i64_returns_minus_one_and_reports_the_error_on_failure() {
        clear_last_error();
        assert_eq!(
            to_c_i64(Err(FfiError::new(
                ErrorCode::DatasetCountRows,
                "count failed",
            ))),
            -1
        );
        assert_eq!(lance_last_error_code(), ErrorCode::DatasetCountRows as i32);
        assert_eq!(last_error_message(), "count failed");
    }

    #[test]
    fn to_c_code_clears_a_stale_error_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        assert_eq!(to_c_code(Ok(1)), 1);
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
    }

    #[test]
    fn to_c_code_returns_minus_one_and_reports_the_error_on_failure() {
        clear_last_error();
        assert_eq!(
            to_c_code(Err(FfiError::new(ErrorCode::StreamNext, "next failed"))),
            -1
        );
        assert_eq!(lance_last_error_code(), ErrorCode::StreamNext as i32);
        assert_eq!(last_error_message(), "next failed");
    }

    #[test]
    fn to_c_pointer_with_len_hands_the_items_to_c() {
        let mut len = usize::MAX;
        let data = to_c_pointer_with_len(Ok(vec![7u64, 8, 9]), &raw mut len, "ids");
        assert!(!data.is_null());
        assert_eq!(len, 3);
        assert_eq!(lance_last_error_code(), 0);
        let values = unsafe { std::slice::from_raw_parts(data, len) }.to_vec();
        assert_eq!(values, vec![7, 8, 9]);
        unsafe {
            drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)));
        }
    }

    #[test]
    fn to_c_pointer_with_len_keeps_an_empty_list() {
        let mut len = usize::MAX;
        let data = to_c_pointer_with_len::<u64>(Ok(Vec::new()), &raw mut len, "ids");
        assert!(!data.is_null());
        assert_eq!(len, 0);
        assert_eq!(lance_last_error_code(), 0);
        unsafe {
            drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)));
        }
    }

    #[test]
    fn to_c_pointer_with_len_writes_a_zero_len_on_failure() {
        clear_last_error();
        let mut len = 7usize;
        let data = to_c_pointer_with_len::<u64>(
            Err(FfiError::new(ErrorCode::FragmentScan, "list failed")),
            &raw mut len,
            "ids",
        );
        assert!(data.is_null());
        assert_eq!(len, 0);
        assert_eq!(lance_last_error_code(), ErrorCode::FragmentScan as i32);
        assert_eq!(last_error_message(), "list failed");
    }

    #[test]
    fn to_c_pointer_with_len_rejects_a_null_out_len() {
        clear_last_error();
        let data = to_c_pointer_with_len(Ok(vec![7u64]), ptr::null_mut(), "ids");
        assert!(data.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        assert_eq!(last_error_message(), "out_len is null");
    }

    #[test]
    fn to_c_bytes_with_len_hands_the_bytes_to_c() {
        let mut len = usize::MAX;
        let data = to_c_bytes_with_len(Ok(vec![1u8, 2, 3]), &raw mut len);
        assert!(!data.is_null());
        assert_eq!(len, 3);
        assert_eq!(lance_last_error_code(), 0);
        let bytes = unsafe { std::slice::from_raw_parts(data, len) }.to_vec();
        assert_eq!(bytes, vec![1, 2, 3]);
        unsafe {
            drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)));
        }
    }

    #[test]
    fn to_c_bytes_with_len_writes_a_zero_len_on_failure() {
        clear_last_error();
        let mut len = 7usize;
        let data = to_c_bytes_with_len(
            Err(FfiError::new(ErrorCode::LocationStore, "read failed")),
            &raw mut len,
        );
        assert!(data.is_null());
        assert_eq!(len, 0);
        assert_eq!(lance_last_error_code(), ErrorCode::LocationStore as i32);
        assert_eq!(last_error_message(), "read failed");
    }

    #[test]
    fn to_c_status_with_out_writes_the_value_on_success() {
        set_last_error(ErrorCode::Runtime, "stale error");
        let mut value = 9u64;
        assert_eq!(
            to_c_status_with_out(&raw mut value, 0u64, Ok(7u64), "out"),
            0
        );
        assert_eq!(value, 7);
        assert_eq!(lance_last_error_code(), 0);
        assert!(lance_last_error_message().is_null());
    }

    #[test]
    fn to_c_status_with_out_writes_the_default_on_failure() {
        clear_last_error();
        let mut value = 9u64;
        assert_eq!(
            to_c_status_with_out(
                &raw mut value,
                0u64,
                Err(FfiError::new(ErrorCode::DatasetOpen, "open failed")),
                "out",
            ),
            -1
        );
        assert_eq!(value, 0);
        assert_eq!(lance_last_error_code(), ErrorCode::DatasetOpen as i32);
        assert_eq!(last_error_message(), "open failed");
    }

    #[test]
    fn to_c_status_with_out_rejects_a_null_out() {
        clear_last_error();
        assert_eq!(
            to_c_status_with_out(ptr::null_mut::<u64>(), 0u64, Ok(7u64), "out_stats"),
            -1
        );
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        assert_eq!(last_error_message(), "out_stats is null");
    }

    const ROW_IDS: ListProducer = ListProducer::new("lance_free_fragment_list");

    fn export_row_ids(values: Vec<u64>) -> (*mut u64, usize) {
        let mut len = 0usize;
        let data = to_c_pointer_with_len_tracked(
            &raw mut len,
            "row ids",
            ROW_IDS,
            || Ok(values),
            OwnedList::new,
        );
        (data, len)
    }

    fn registered_lists() -> usize {
        with_capacity_registry(|registry| registry.lists.values().map(Vec::len).sum())
            .expect("registry")
    }

    #[test]
    fn owned_list_hands_its_items_to_c() {
        let (data, len) = OwnedList::new(vec![5u64, 6, 7]).into_raw();

        assert_eq!(len, 3);
        assert_eq!(unsafe { std::slice::from_raw_parts(data, len) }, [5, 6, 7]);
        drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)) });
    }

    #[test]
    fn to_c_pointer_with_len_tracked_records_the_producer_length() {
        let (data, len) = export_row_ids(vec![1u64, 2, 3, 4]);

        assert!(!data.is_null());
        assert_eq!(len, 4);
        let recorded = claim_capacity(data, len).expect("recorded");
        assert_eq!(recorded.len, 4);
        assert_eq!(recorded.producer().list(), "lance_free_fragment_list");
        drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)) });
    }

    #[test]
    fn to_c_pointer_with_len_mapped_leaves_the_list_unrecorded() {
        let mut len = 0usize;
        let data = to_c_pointer_with_len_mapped(
            &raw mut len,
            "row ids",
            || Ok(vec![1u64, 2, 3, 4]),
            OwnedList::new,
        );

        assert!(!data.is_null());
        assert_eq!(len, 4);
        assert!(claim_capacity(data, len).is_none());
        drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(data, len)) });
    }

    #[test]
    fn to_c_pointer_with_len_tracked_rejects_a_null_out_len() {
        clear_last_error();
        let data = to_c_pointer_with_len_tracked(
            ptr::null_mut::<usize>(),
            "row ids",
            ROW_IDS,
            || Ok(vec![CString::new("never exported").unwrap()]),
            |items| OwnedList::new(items.into_iter().map(CString::into_raw).collect()),
        );

        assert!(data.is_null());
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        assert_eq!(last_error_message(), "out_len is null");
        assert_eq!(registered_lists(), 0);
    }

    #[test]
    fn free_owned_list_with_len_clears_a_stale_error_on_success() {
        let (data, len) = export_row_ids(vec![1u64, 2]);
        set_last_error(ErrorCode::Runtime, "stale error");
        unsafe { free_owned_list_with_len(data, len, |_| {}) };

        assert_eq!(lance_last_error_code(), 0);
        assert_eq!(registered_lists(), 0);
    }

    #[test]
    fn free_owned_list_with_len_clears_a_stale_error_on_a_null_pointer() {
        set_last_error(ErrorCode::Runtime, "stale error");
        unsafe { free_owned_list_with_len(ptr::null_mut::<u64>(), 0, |_| {}) };

        assert_eq!(lance_last_error_code(), 0);
    }

    #[test]
    fn free_owned_list_with_len_rejects_a_null_pointer_with_a_length() {
        clear_last_error();
        let mut visited = 0usize;
        unsafe {
            free_owned_list_with_len(ptr::null_mut::<u64>(), 3, |_| {
                visited += 1;
            });
        };

        assert_eq!(visited, 0);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = last_error_message();
        assert!(message.contains("null list"), "{message}");
        assert!(message.contains("length 3"), "{message}");
    }

    #[test]
    fn free_owned_list_with_len_reports_a_len_below_the_producer_length() {
        let (data, len) = export_row_ids(vec![1u64, 2, 3]);
        clear_last_error();
        unsafe { free_owned_list_with_len(data, len - 1, |_| {}) };

        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = last_error_message();
        assert!(
            message.contains("list length 2 does not match the 3 items"),
            "{message}"
        );
        assert!(message.contains("lance_free_fragment_list"), "{message}");
        assert!(message.contains("released"), "{message}");
        assert_eq!(registered_lists(), 0);
    }

    #[test]
    fn free_owned_list_with_len_reports_a_len_above_the_producer_length() {
        let (data, len) = export_row_ids(vec![1u64, 2, 3]);
        clear_last_error();
        unsafe { free_owned_list_with_len(data, len + 1, |_| {}) };

        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = last_error_message();
        assert!(
            message.contains("list length 4 does not match the 3 items"),
            "{message}"
        );
        assert_eq!(registered_lists(), 0);
    }

    #[test]
    fn free_owned_list_with_len_visits_no_item_when_the_len_does_not_match() {
        let (data, len) = export_row_ids(vec![1u64, 2, 3]);
        let mut visited = 0usize;
        clear_last_error();
        unsafe {
            free_owned_list_with_len(data, len - 1, |_| {
                visited += 1;
            });
        };

        assert_eq!(visited, 0);
        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
    }

    #[test]
    fn free_owned_list_with_len_runs_the_release_hook_on_every_item() {
        let names = vec![
            CString::new("id").unwrap(),
            CString::new("tag").unwrap(),
            CString::new("value").unwrap(),
        ];
        let mut len = 0usize;
        let data = to_c_pointer_with_len_tracked(
            &raw mut len,
            "indexed columns",
            ListProducer::new("lance_free_scalar_indexed_columns"),
            || Ok(names),
            |names| OwnedList::new(names.into_iter().map(CString::into_raw).collect()),
        );
        let mut released = 0usize;
        unsafe {
            free_owned_list_with_len(data, len, |item| {
                released += 1;
                drop(CString::from_raw(*item));
            });
        };

        assert_eq!(released, 3);
        assert_eq!(lance_last_error_code(), 0);
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    struct PaddedInput {
        flag: u8,
        first: u64,
        second: u64,
    }

    impl PaddedInput {
        unsafe fn read(ptr: *const Self) -> Self {
            Self {
                flag: unsafe { ptr::addr_of!((*ptr).flag).read() },
                first: unsafe { ptr::addr_of!((*ptr).first).read() },
                second: unsafe { ptr::addr_of!((*ptr).second).read() },
            }
        }
    }

    #[repr(C)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    struct UnpaddedInput {
        first: u64,
        second: u64,
    }

    impl UnpaddedInput {
        unsafe fn read(ptr: *const Self) -> Self {
            Self {
                first: unsafe { ptr::addr_of!((*ptr).first).read() },
                second: unsafe { ptr::addr_of!((*ptr).second).read() },
            }
        }
    }

    const PADDED_INPUT_PADDING: [usize; 7] = [1, 2, 3, 4, 5, 6, 7];

    fn stamp_padding<T>(value: &mut T, byte: u8, offsets: &[usize]) {
        let start = std::ptr::from_mut(value).cast::<u8>();
        for offset in offsets {
            unsafe { *start.add(*offset) = byte };
        }
    }

    fn padding_bytes<T>(value: &T, offsets: &[usize], byte: u8) -> usize {
        let start = std::ptr::from_ref(value).cast::<u8>();
        offsets
            .iter()
            .filter(|offset| unsafe { *start.add(**offset) } == byte)
            .count()
    }

    #[test]
    fn read_struct_in_copies_only_the_initialised_bytes_of_a_padded_struct() {
        let mut input = PaddedInput {
            flag: 7,
            first: 11,
            second: 13,
        };
        stamp_padding(&mut input, 0xAB, &PADDED_INPUT_PADDING);
        assert_eq!(padding_bytes(&input, &PADDED_INPUT_PADDING, 0xAB), 7);
        let read = unsafe {
            read_struct_in(std::ptr::from_ref(&input), "padded", |ptr| {
                PaddedInput::read(ptr)
            })
        }
        .expect("a padded struct reads field by field");
        assert_eq!(
            padding_bytes(&read, &PADDED_INPUT_PADDING, 0xAB),
            0,
            "the padding bytes do not reach the returned struct"
        );
        assert_eq!(
            read,
            PaddedInput {
                flag: 7,
                first: 11,
                second: 13
            }
        );
        assert_eq!(read, unsafe {
            PaddedInput::read(std::ptr::from_ref(&input))
        });
    }

    #[test]
    fn optional_struct_in_copies_only_the_initialised_bytes_of_a_padded_struct() {
        let mut input = PaddedInput {
            flag: 1,
            first: 2,
            second: 3,
        };
        stamp_padding(&mut input, 0xCD, &PADDED_INPUT_PADDING);
        assert_eq!(padding_bytes(&input, &PADDED_INPUT_PADDING, 0xCD), 7);
        let read = unsafe {
            optional_struct_in(std::ptr::from_ref(&input), "padded", |ptr| {
                PaddedInput::read(ptr)
            })
        }
        .expect("a present padded struct reads field by field");
        let present = read.as_ref().expect("the struct is present");
        assert_eq!(padding_bytes(present, &PADDED_INPUT_PADDING, 0xCD), 0);
        assert_eq!(
            read,
            Some(PaddedInput {
                flag: 1,
                first: 2,
                second: 3
            })
        );
    }

    #[test]
    fn read_struct_in_keeps_a_struct_without_padding_intact() {
        let input = UnpaddedInput {
            first: 21,
            second: 22,
        };
        let read = unsafe {
            read_struct_in(std::ptr::from_ref(&input), "unpadded", |ptr| {
                UnpaddedInput::read(ptr)
            })
        }
        .expect("a struct without padding reads field by field");
        assert_eq!(
            read,
            UnpaddedInput {
                first: 21,
                second: 22
            }
        );
        assert_eq!(read, unsafe {
            UnpaddedInput::read(std::ptr::from_ref(&input))
        });
    }

    #[test]
    fn read_struct_in_rejects_a_null_pointer() {
        let err = unsafe {
            read_struct_in(
                ptr::null::<PaddedInput>(),
                "namespace search config",
                |ptr| PaddedInput::read(ptr),
            )
        }
        .expect_err("a null struct must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "namespace search config is null");
    }

    #[test]
    fn optional_struct_in_keeps_a_null_pointer_absent() {
        let read = unsafe {
            optional_struct_in(ptr::null::<PaddedInput>(), "readahead options", |ptr| {
                PaddedInput::read(ptr)
            })
        }
        .expect("a null struct is absent");
        assert_eq!(read, None::<PaddedInput>);
    }

    #[test]
    #[allow(clippy::cast_ptr_alignment)]
    fn read_struct_in_rejects_a_misaligned_padded_struct() {
        let storage = [0u64; std::mem::size_of::<PaddedInput>() / 4];
        let err = unsafe {
            let misaligned = std::ptr::from_ref(&storage).cast::<u8>().add(1);
            read_struct_in(misaligned.cast::<PaddedInput>(), "padded", |ptr| {
                PaddedInput::read(ptr)
            })
        }
        .expect_err("a misaligned struct must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert!(err.message.contains("padded"), "{}", err.message);
        assert!(err.message.contains("aligned"), "{}", err.message);
    }

    #[test]
    fn before_timestamp_from_seconds_rejects_negative_seconds() {
        let err = before_timestamp_from_seconds(-1, "older_than_seconds")
            .expect_err("a negative duration must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "older_than_seconds must be >= 0");
    }

    #[test]
    fn before_timestamp_from_seconds_rejects_seconds_past_the_calendar_range() {
        for seconds in [10_000_000_000_000i64, i64::MAX] {
            let err = before_timestamp_from_seconds(seconds, "older_than_seconds")
                .expect_err("an out-of-range duration must fail");
            assert!(matches!(err.code, ErrorCode::InvalidArgument));
            assert_eq!(
                err.message,
                format!("older_than_seconds out of range: {seconds}")
            );
        }
    }

    #[test]
    fn before_timestamp_from_seconds_measures_back_from_now() {
        let before =
            before_timestamp_from_seconds(3600, "older_than_seconds").expect("an hour is in range");
        let elapsed = Utc::now().signed_duration_since(before);
        assert!(elapsed >= Duration::seconds(3599), "{elapsed}");
        assert!(elapsed <= Duration::seconds(3601), "{elapsed}");
    }

    #[test]
    fn nonzero_u64_to_usize_opt_keeps_an_absent_limit() {
        assert_eq!(
            nonzero_u64_to_usize_opt(None, "retain_n_versions").expect("absent is valid"),
            None
        );
    }

    #[test]
    fn nonzero_u64_to_usize_opt_converts_a_positive_limit() {
        assert_eq!(
            nonzero_u64_to_usize_opt(Some(3), "retain_n_versions").expect("three is valid"),
            Some(3)
        );
    }

    #[test]
    fn nonzero_u64_to_usize_opt_rejects_zero() {
        let err =
            nonzero_u64_to_usize_opt(Some(0), "retain_n_versions").expect_err("zero must fail");
        assert!(matches!(err.code, ErrorCode::InvalidArgument));
        assert_eq!(err.message, "retain_n_versions must be > 0");
    }

    #[test]
    fn scan_window_keeps_the_open_ended_limit_and_offset() {
        assert_eq!(
            scan_window(-1, 0, ErrorCode::DatasetScan).expect("an open scan window is valid"),
            (None, 0)
        );
        assert_eq!(
            scan_window(5, 2, ErrorCode::DatasetScan).expect("a bounded scan window is valid"),
            (Some(5), 2)
        );
    }

    #[test]
    fn scan_window_rejects_a_negative_limit_and_offset() {
        let err = scan_window(-2, 0, ErrorCode::DatasetScan).expect_err("limit -2 must fail");
        assert!(matches!(err.code, ErrorCode::DatasetScan));
        assert_eq!(err.message, "limit must be >= -1");

        let err = scan_window(-1, -1, ErrorCode::DatasetScan).expect_err("offset -1 must fail");
        assert!(matches!(err.code, ErrorCode::DatasetScan));
        assert_eq!(err.message, "offset must be non-negative");
    }
}
