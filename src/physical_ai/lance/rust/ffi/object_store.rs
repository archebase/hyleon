// SPDX-License-Identifier: Apache-2.0

use std::collections::HashMap;
use std::ffi::{c_char, CString};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

use bytes::Bytes;
use lance::io::{ObjectStore, ObjectStoreParams, ObjectStoreRegistry, StorageOptionsAccessor};
use object_store::path::Path as ObjectPath;
use object_store::{Error as ObjectStoreError, PutPayload};

use crate::error::{clear_last_error, ErrorCode};
use crate::runtime;

use super::out::{to_c_owned_string, to_c_status, to_c_status_with_out};
use super::outcome;
use super::util::{
    cstr_to_str, free_owned_list_with_len, is_dataset_not_found, parse_storage_options,
    runtime_error, slice_from_ptr, to_c_bytes_with_len, to_c_string_checked, u64_to_usize,
    EmptyField, FfiError, FfiResult, FieldRows, RowEnding, LIST_ITEM_RULE,
};

const DELETING_MARKER: &str = ".hyleon_deleting";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ConditionalWrite {
    Written,
    AlreadyExists,
    Unsupported,
}

macro_rules! runtime_result {
    ($future:expr) => {
        runtime::block_on($future).map_err(runtime_error)??
    };
}

#[derive(Clone)]
struct LocationStore {
    store: Arc<ObjectStore>,
    path: ObjectPath,
}

static STORE_CREATIONS: AtomicUsize = AtomicUsize::new(0);

struct CachedLocation {
    uri: String,
    options: HashMap<String, String>,
    location: LocationStore,
}

static STORE_CACHE: Mutex<Vec<CachedLocation>> = Mutex::new(Vec::new());

fn cache_guard() -> std::sync::MutexGuard<'static, Vec<CachedLocation>> {
    match STORE_CACHE.lock() {
        Ok(guard) => guard,
        Err(poisoned) => poisoned.into_inner(),
    }
}

fn take_cached_location(uri: &str, options: &HashMap<String, String>) -> Option<LocationStore> {
    if super::cache_config::object_store_cache_max_entries() == 0 {
        return None;
    }
    let mut cache = cache_guard();
    let position = cache
        .iter()
        .position(|entry| entry.uri == uri && entry.options == *options)?;
    let entry = cache.remove(position);
    let location = entry.location.clone();
    cache.push(entry);
    drop(cache);
    Some(location)
}

fn cache_location(uri: &str, options: &HashMap<String, String>, location: &LocationStore) {
    let capacity = super::cache_config::object_store_cache_max_entries();
    if capacity == 0 {
        return;
    }
    let mut cache = cache_guard();
    cache.retain(|entry| entry.uri != uri || entry.options != *options);
    if cache.len() >= capacity {
        cache.remove(0);
    }
    cache.push(CachedLocation {
        uri: uri.to_string(),
        options: options.clone(),
        location: location.clone(),
    });
}

async fn open_location(uri: &str, options: HashMap<String, String>) -> FfiResult<LocationStore> {
    if let Some(location) = take_cached_location(uri, &options) {
        return Ok(location);
    }
    let mut params = ObjectStoreParams::default();
    if !options.is_empty() {
        params.storage_options_accessor = Some(Arc::new(
            StorageOptionsAccessor::with_static_options(options.clone()),
        ));
    }
    let registry = Arc::new(ObjectStoreRegistry::default());
    let (store, path) = ObjectStore::from_uri_and_params(registry, uri, &params)
        .await
        .map_err(|err| {
            FfiError::new(
                ErrorCode::LocationStore,
                format!("object store '{uri}': {err}"),
            )
        })?;
    STORE_CREATIONS.fetch_add(1, Ordering::Relaxed);
    let location = LocationStore { store, path };
    cache_location(uri, &options, &location);
    Ok(location)
}

fn location_error(uri: &str, what: &str, err: impl std::fmt::Display) -> FfiError {
    FfiError::new(ErrorCode::LocationStore, format!("{what} '{uri}': {err}"))
}

async fn location_size(location: &LocationStore, uri: &str) -> FfiResult<u64> {
    match location.store.size(&location.path).await {
        Ok(size) => Ok(size),
        Err(err) if is_dataset_not_found(&err) => Err(location_error(
            uri,
            "read",
            "the location does not carry it",
        )),
        Err(err) => Err(location_error(uri, "read", err)),
    }
}

fn child_name(path: &ObjectPath) -> String {
    path.filename().unwrap_or_default().to_string()
}

fn list_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<Vec<(String, bool)>> {
    let uri = uri.to_string();
    let entries = runtime::block_on(async move {
        let location = open_location(&uri, options).await?;
        match location
            .store
            .list_with_delimiter(Some(&location.path))
            .await
        {
            Ok(listing) => {
                let mut entries =
                    Vec::with_capacity(listing.objects.len() + listing.common_prefixes.len());
                for prefix in &listing.common_prefixes {
                    entries.push((child_name(prefix), true));
                }
                for object in &listing.objects {
                    entries.push((child_name(&object.location), false));
                }
                Ok(entries)
            }
            Err(err) if is_dataset_not_found(&err) => Ok(Vec::new()),
            Err(err) => Err(location_error(&uri, "list", err)),
        }
    })
    .map_err(runtime_error)??;
    Ok(entries)
}

fn exists_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<bool> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        location
            .store
            .exists(&location.path)
            .await
            .map_err(|err| location_error(&uri, "read", err))
    }))
}

fn read_text_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<String> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        let size = u64_to_usize(location_size(&location, &uri).await?, "object size")?;
        let reader = location
            .store
            .open_with_size(&location.path, size)
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        let content = reader
            .get_all()
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        String::from_utf8(content.to_vec()).map_err(|err| location_error(&uri, "read", err))
    }))
}

fn size_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<u64> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        location_size(&location, &uri).await
    }))
}

fn read_bytes_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<Vec<u8>> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        let size = u64_to_usize(location_size(&location, &uri).await?, "object size")?;
        let reader = location
            .store
            .open_with_size(&location.path, size)
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        let content = reader
            .get_all()
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        Ok(content.to_vec())
    }))
}

fn read_range_inner(
    uri: &str,
    offset: u64,
    length: u64,
    options: HashMap<String, String>,
) -> FfiResult<Vec<u8>> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        let size = location_size(&location, &uri).await?;
        let end = offset.checked_add(length).ok_or_else(|| {
            FfiError::new(
                ErrorCode::InvalidArgument,
                format!("read '{uri}' range: offset {offset} + length {length} overflows u64"),
            )
        })?;
        if end > size {
            return Err(FfiError::new(
                ErrorCode::LocationStore,
                format!(
                    "read '{uri}' range: offset {offset} + length {length} ends at {end}, but the \
                     object holds {size} bytes"
                ),
            ));
        }
        if length == 0 {
            return Ok(Vec::new());
        }
        let offset = u64_to_usize(offset, "offset")?;
        let end = u64_to_usize(end, "range end")?;
        let size = u64_to_usize(size, "object size")?;
        let reader = location
            .store
            .open_with_size(&location.path, size)
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        let content = reader
            .get_range(offset..end)
            .await
            .map_err(|err| location_error(&uri, "read", err))?;
        Ok(content.to_vec())
    }))
}

fn write_payload<'a>(data: *const u8, data_len: usize) -> FfiResult<&'a [u8]> {
    if data_len == 0 {
        return Ok(&[]);
    }
    unsafe { slice_from_ptr(data, data_len, "data") }
}

fn write_if_absent_answer(
    uri: &str,
    result: object_store::Result<()>,
) -> FfiResult<ConditionalWrite> {
    match result {
        Ok(()) => Ok(ConditionalWrite::Written),
        Err(ObjectStoreError::AlreadyExists { .. }) => Ok(ConditionalWrite::AlreadyExists),
        Err(ObjectStoreError::NotSupported { .. } | ObjectStoreError::NotImplemented { .. }) => {
            Ok(ConditionalWrite::Unsupported)
        }
        Err(err) => Err(location_error(uri, "write", err)),
    }
}

fn write_if_absent_inner(
    uri: &str,
    content: &[u8],
    options: HashMap<String, String>,
) -> FfiResult<ConditionalWrite> {
    let uri = uri.to_string();
    let payload = PutPayload::from(Bytes::copy_from_slice(content));
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        write_if_absent_answer(
            &uri,
            location.store.put_if_absent(&location.path, payload).await,
        )
    }))
}

fn write_inner(uri: &str, content: &[u8], options: HashMap<String, String>) -> FfiResult<()> {
    let uri = uri.to_string();
    let content = content.to_vec();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        location
            .store
            .put(&location.path, &content)
            .await
            .map(|_| ())
            .map_err(|err| location_error(&uri, "write", err))
    }))
}

fn delete_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<()> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        match location.store.delete(&location.path).await {
            Ok(()) => Ok(()),
            Err(err) if is_dataset_not_found(&err) => Ok(()),
            Err(err) => Err(location_error(&uri, "delete", err)),
        }
    }))
}

fn remove_tree_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<()> {
    let uri = uri.to_string();
    Ok(runtime_result!(async move {
        let location = open_location(&uri, options).await?;
        match location
            .store
            .list_with_delimiter(Some(&location.path))
            .await
        {
            Ok(listing) => {
                if listing.objects.is_empty() && listing.common_prefixes.is_empty() {
                    return Ok(());
                }
            }
            Err(err) if is_dataset_not_found(&err) => return Ok(()),
            Err(err) => return Err(location_error(&uri, "list", err)),
        }

        let marker = ObjectPath::from(format!("{}/{}", location.path, DELETING_MARKER));
        location
            .store
            .put(&marker, b"deleting")
            .await
            .map_err(|err| location_error(&uri, "mark", err))?;

        let mut pending = vec![location.path.clone()];
        let mut files = Vec::new();
        while let Some(directory) = pending.pop() {
            match location.store.list_with_delimiter(Some(&directory)).await {
                Ok(listing) => {
                    pending.extend(listing.common_prefixes.iter().cloned());
                    for object in listing.objects {
                        if object.location != marker {
                            files.push(object.location);
                        }
                    }
                }
                Err(err) if is_dataset_not_found(&err) => {}
                Err(err) => return Err(location_error(&uri, "list", err)),
            }
        }
        for file in files {
            match location.store.delete(&file).await {
                Ok(()) => {}
                Err(err) if is_dataset_not_found(&err) => {}
                Err(err) => return Err(location_error(&uri, "delete", err)),
            }
        }
        match location.store.delete(&marker).await {
            Ok(()) => {}
            Err(err) if is_dataset_not_found(&err) => {}
            Err(err) => return Err(location_error(&uri, "delete", err)),
        }

        match location.store.remove_dir_all(location.path.clone()).await {
            Ok(()) => {}
            Err(err) if is_dataset_not_found(&err) => {}
            Err(err) => return Err(location_error(&uri, "remove", err)),
        }
        Ok(())
    }))
}

fn list_payload(entries: &[(String, bool)], uri: &str) -> FfiResult<CString> {
    let list = format!("object store listing of '{uri}'");
    let mut rows = FieldRows::new(
        &list,
        LIST_ITEM_RULE,
        EmptyField::Rejected,
        RowEnding::Terminated,
    );
    for (name, is_directory) in entries {
        let kind = if *is_directory { "dir" } else { "file" };
        rows.push_item(name, &[kind])?;
    }
    to_c_string_checked(&rows.finish(), &list)
}

fn prefix_size_inner(uri: &str, options: HashMap<String, String>) -> FfiResult<u64> {
    use futures::StreamExt;
    let uri = uri.to_string();
    let total = runtime::block_on(async move {
        let location = open_location(&uri, options).await?;
        let mut stream = location.store.list(Some(location.path.clone()));
        let mut total = 0u64;
        while let Some(item) = stream.next().await {
            let object = item.map_err(|err| location_error(&uri, "list", err))?;
            total = total.saturating_add(object.size);
        }
        Ok::<u64, FfiError>(total)
    })
    .map_err(|err| FfiError::new(ErrorCode::Runtime, format!("runtime: {err}")))??;
    Ok(total)
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_prefix_size(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    out_bytes: *mut u64,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<u64> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            prefix_size_inner(uri, options)
        })();
        to_c_status_with_out(out_bytes, 0u64, result, "out_bytes")
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_list(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> *mut c_char {
    ffi_guard!({
        let result = (|| -> FfiResult<CString> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            let entries = list_inner(uri, options)?;
            list_payload(&entries, uri)
        })();
        to_c_owned_string(result).cast_mut()
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_exists(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<bool> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            exists_inner(uri, options)
        })();
        outcome::finished(result.map(i32::from))
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_read_text(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> *mut c_char {
    ffi_guard!({
        let result = (|| -> FfiResult<CString> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            let content = read_text_inner(uri, options)?;
            to_c_string_checked(&content, &format!("object store text at '{uri}'"))
        })();
        to_c_owned_string(result).cast_mut()
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_size(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    out_size: *mut u64,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<u64> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            size_inner(uri, options)
        })();
        to_c_status_with_out(out_size, 0u64, result, "out_size")
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_read_bytes(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    out_len: *mut usize,
) -> *mut u8 {
    ffi_guard!({
        let result = (|| -> FfiResult<Vec<u8>> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            read_bytes_inner(uri, options)
        })();
        to_c_bytes_with_len(result, out_len)
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_read_range(
    uri: *const c_char,
    offset: u64,
    length: u64,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
    out_len: *mut usize,
) -> *mut u8 {
    ffi_guard!({
        let result = (|| -> FfiResult<Vec<u8>> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            read_range_inner(uri, offset, length, options)
        })();
        to_c_bytes_with_len(result, out_len)
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_bytes(ptr: *mut u8, len: usize) {
    ffi_guard!({
        unsafe { free_owned_list_with_len(ptr, len, |_| {}) };
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_write_if_absent(
    uri: *const c_char,
    data: *const u8,
    data_len: usize,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<ConditionalWrite> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let content = write_payload(data, data_len)?;
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            write_if_absent_inner(uri, content, options)
        })();
        answer_write_if_absent(result)
    })
}

fn answer_write_if_absent(result: FfiResult<ConditionalWrite>) -> i32 {
    match result {
        Ok(ConditionalWrite::Written) => {
            clear_last_error();
            outcome::LANCE_STATUS_EMPTY
        }
        Ok(ConditionalWrite::AlreadyExists) => {
            clear_last_error();
            outcome::LANCE_STATUS_DONE
        }
        Ok(ConditionalWrite::Unsupported) => outcome::rejected(write_if_absent_rejection()),
        Err(err) => outcome::rejected(err),
    }
}

fn write_if_absent_rejection() -> FfiError {
    FfiError::new(
        ErrorCode::ObjectStoreWriteUnsupported,
        "the object store does not support conditional writes, so this location cannot be written \
         only if it is absent",
    )
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_write(
    uri: *const c_char,
    data: *const u8,
    data_len: usize,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<()> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let content = write_payload(data, data_len)?;
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            write_inner(uri, content, options)
        })();
        to_c_status(result)
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_delete(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<()> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            delete_inner(uri, options)
        })();
        to_c_status(result)
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_object_store_remove_tree(
    uri: *const c_char,
    option_keys: *const *const c_char,
    option_values: *const *const c_char,
    options_len: usize,
) -> i32 {
    ffi_guard!({
        let result = (|| -> FfiResult<()> {
            let uri = unsafe { cstr_to_str(uri, "uri")? };
            let options =
                unsafe { parse_storage_options(option_keys, option_values, options_len) }?;
            remove_tree_inner(uri, options)
        })();
        to_c_status(result)
    })
}

#[cfg(test)]
mod tests {
    use super::super::outcome::{LANCE_STATUS_DONE, LANCE_STATUS_EMPTY, LANCE_STATUS_FAILED};
    use super::super::util::registered_capacities;
    use super::*;
    use crate::error::lance_last_error_code;
    use std::ffi::CStr;
    use std::path::PathBuf;

    use super::super::test_support::{
        assert_header_integer_constant, header_integer_constant, last_error, last_error_message,
        temp_dir,
    };

    static TEST_LOCK: Mutex<()> = Mutex::new(());

    fn test_lock() -> std::sync::MutexGuard<'static, ()> {
        TEST_LOCK
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn store_creations() -> usize {
        STORE_CREATIONS.load(Ordering::Relaxed)
    }

    struct TestDir(PathBuf);

    impl TestDir {
        fn new(name: &str) -> Self {
            let path = temp_dir(&format!("lance_object_store_{name}"));
            std::fs::create_dir_all(&path).unwrap();
            Self(path)
        }

        fn write(&self, name: &str, content: &[u8]) -> CString {
            let path = self.0.join(name);
            std::fs::write(&path, content).unwrap();
            CString::new(path.to_str().unwrap()).unwrap()
        }
    }

    impl Drop for TestDir {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    fn round_trip_through_raw(data: Vec<u8>) -> Vec<u8> {
        let len = data.len();
        let ptr = Box::into_raw(data.into_boxed_slice()).cast::<u8>();
        let bytes = if len == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec()
        };
        unsafe { lance_free_bytes(ptr, len) };
        bytes
    }

    unsafe fn take(ptr: *mut u8, len: usize, what: &str) -> Vec<u8> {
        assert!(!ptr.is_null(), "{what} failed: {}", last_error());
        let bytes = unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec();
        unsafe { lance_free_bytes(ptr, len) };
        bytes
    }

    unsafe fn read_bytes(uri: &CString) -> Vec<u8> {
        let null = std::ptr::null();
        let mut len = usize::MAX;
        let ptr =
            unsafe { lance_object_store_read_bytes(uri.as_ptr(), null, null, 0, &raw mut len) };
        unsafe { take(ptr, len, "read_bytes") }
    }

    unsafe fn read_range(uri: &CString, offset: u64, length: u64) -> Vec<u8> {
        let null = std::ptr::null();
        let mut len = usize::MAX;
        let ptr = unsafe {
            lance_object_store_read_range(uri.as_ptr(), offset, length, null, null, 0, &raw mut len)
        };
        assert_eq!(len as u64, length, "read_range returned a short buffer");
        unsafe { take(ptr, len, "read_range") }
    }

    unsafe fn object_size(uri: &CString) -> u64 {
        let null = std::ptr::null();
        let mut size = u64::MAX;
        let answer = unsafe { lance_object_store_size(uri.as_ptr(), null, null, 0, &raw mut size) };
        assert_eq!(answer, 0, "size failed: {}", last_error());
        size
    }

    unsafe fn failed_range(uri: &CString, offset: u64, length: u64) -> String {
        let null = std::ptr::null();
        let mut len = usize::MAX;
        let ptr = unsafe {
            lance_object_store_read_range(uri.as_ptr(), offset, length, null, null, 0, &raw mut len)
        };
        assert!(ptr.is_null(), "a past-the-end range returned a buffer");
        assert_eq!(len, 0);
        last_error()
    }

    #[test]
    #[cfg(unix)]
    fn read_bytes_and_a_range_work_without_listing_the_parent() {
        use std::os::unix::fs::PermissionsExt;
        let _guard = test_lock();
        let dir = TestDir::new("whole");
        let content: Vec<u8> = (0..=255u8).chain([0, 0, 7, 0]).collect();
        let uri = dir.write("object.bin", &content);

        assert_eq!(unsafe { object_size(&uri) }, content.len() as u64);
        assert_eq!(unsafe { read_bytes(&uri) }, content);
        assert_eq!(crate::error::lance_last_error_code(), 0);

        std::fs::set_permissions(&dir.0, std::fs::Permissions::from_mode(0o111)).unwrap();
        let reread = unsafe { read_range(&uri, 0, content.len() as u64) };
        std::fs::set_permissions(&dir.0, std::fs::Permissions::from_mode(0o755)).unwrap();
        assert_eq!(reread, content);
    }

    #[test]
    fn read_range_reads_the_middle_and_the_tail() {
        let _guard = test_lock();
        let dir = TestDir::new("range");
        let content: Vec<u8> = (0..100u8).collect();
        let uri = dir.write("object.bin", &content);

        assert_eq!(
            unsafe { read_range(&uri, 10, 20) },
            content[10..30].to_vec()
        );
        assert_eq!(
            unsafe { read_range(&uri, 90, 10) },
            content[90..100].to_vec()
        );
        assert_eq!(unsafe { read_range(&uri, 0, 100) }, content);
    }

    #[test]
    fn read_range_past_the_end_reports_the_size() {
        let _guard = test_lock();
        let dir = TestDir::new("past-end");
        let uri = dir.write("object.bin", &[1, 2, 3, 4, 5]);

        let message = unsafe { failed_range(&uri, 3, 10) };
        assert!(message.contains(uri.to_str().unwrap()), "{message}");
        assert!(message.contains("offset 3"), "{message}");
        assert!(message.contains("length 10"), "{message}");
        assert!(message.contains("5 bytes"), "{message}");
    }

    #[test]
    fn an_empty_object_is_a_freeable_empty_buffer() {
        let _guard = test_lock();
        let dir = TestDir::new("empty");
        let uri = dir.write("empty.bin", &[]);

        assert_eq!(unsafe { object_size(&uri) }, 0);
        assert!(unsafe { read_bytes(&uri) }.is_empty());
        assert_eq!(crate::error::lance_last_error_code(), 0);

        assert!(unsafe { read_range(&uri, 0, 0) }.is_empty());
        assert!(unsafe { failed_range(&uri, 0, 1) }.contains("0 bytes"));
    }

    #[test]
    fn a_memory_store_reads_bytes_ranges_and_size_without_rebuilding() {
        let _guard = test_lock();
        let uri = CString::new(format!(
            "memory://object-read-ffi-{}/episode.mcap",
            std::process::id()
        ))
        .unwrap();
        let path = uri.to_str().unwrap();
        let location = runtime::block_on(open_location(path, HashMap::new()))
            .unwrap()
            .unwrap();
        let content: Vec<u8> = (0..100u8).chain([0, 0, 255]).collect();
        runtime::block_on(location.store.put(&location.path, &content))
            .unwrap()
            .unwrap();
        let created = store_creations();

        assert_eq!(unsafe { object_size(&uri) }, content.len() as u64);
        assert_eq!(unsafe { read_bytes(&uri) }, content);
        assert_eq!(
            unsafe { read_range(&uri, 40, 60) },
            content[40..100].to_vec()
        );
        assert_eq!(
            unsafe { read_range(&uri, 90, 13) },
            content[90..103].to_vec()
        );
        assert_eq!(store_creations(), created, "a read rebuilt the store");
        assert!(unsafe { failed_range(&uri, 101, 3) }.contains("103 bytes"));
    }

    fn written_bytes(bytes: &[u8]) -> (*mut u8, usize) {
        let mut len = usize::MAX;
        let ptr = to_c_bytes_with_len(Ok(bytes.to_vec()), &raw mut len);
        assert!(!ptr.is_null());
        assert_eq!(len, bytes.len());
        (ptr, len)
    }

    #[test]
    fn free_bytes_releases_a_buffer_that_carries_no_bytes() {
        let (ptr, len) = written_bytes(&[]);
        assert_eq!(len, 0);
        assert_eq!(
            registered_capacities(),
            1,
            "lance_read_bytes did not record the buffer it handed out"
        );
        unsafe { lance_free_bytes(ptr, len) };
        assert_eq!(
            registered_capacities(),
            0,
            "lance_free_bytes left the {len} byte buffer unreleased"
        );
        assert_eq!(lance_last_error_code(), 0, "{}", last_error());
    }

    #[test]
    fn free_bytes_releases_the_buffer_it_was_given() {
        let (ptr, len) = written_bytes(&[0, 1, 2, 3]);
        assert_eq!(registered_capacities(), 1);
        unsafe { lance_free_bytes(ptr, len) };
        assert_eq!(registered_capacities(), 0);
        assert_eq!(lance_last_error_code(), 0, "{}", last_error());
    }

    #[test]
    fn free_bytes_reports_a_length_the_buffer_did_not_come_with() {
        let (ptr, len) = written_bytes(&[0, 1, 2, 3]);
        clear_last_error();
        unsafe { lance_free_bytes(ptr, len - 1) };

        assert_eq!(lance_last_error_code(), ErrorCode::InvalidArgument as i32);
        let message = last_error_message();
        assert!(
            message.contains("bytes list length 3 does not match"),
            "{message}"
        );
    }

    #[test]
    fn byte_buffers_free_by_length_alone() {
        let empty: Vec<u8> = Vec::new();
        assert!(round_trip_through_raw(empty).is_empty());

        let exact: Vec<u8> = (0..32u8).collect();
        assert_eq!(exact.capacity(), exact.len());
        assert_eq!(round_trip_through_raw(exact.clone()), exact);

        let mut slack = Vec::with_capacity(4096);
        slack.extend_from_slice(&[9, 8, 7, 6, 5]);
        assert!(slack.capacity() > slack.len());
        assert_eq!(round_trip_through_raw(slack), vec![9u8, 8, 7, 6, 5]);

        unsafe {
            lance_free_bytes(std::ptr::null_mut(), 0);
            lance_free_bytes(std::ptr::null_mut(), 5);
        }
    }

    #[test]
    fn read_text_rejects_an_embedded_nul() {
        let _guard = test_lock();
        let dir = TestDir::new("text-nul");
        let uri = dir.write("text.txt", b"header\0payload");
        let null = std::ptr::null();
        let ptr = unsafe { lance_object_store_read_text(uri.as_ptr(), null, null, 0) };

        assert!(ptr.is_null(), "read_text rewrote an embedded NUL");
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::Utf8 as i32
        );
        let message = last_error();
        assert!(message.contains(uri.to_str().unwrap()), "{message}");
        assert!(message.contains("offset 6"), "{message}");
    }

    #[test]
    fn read_text_returns_the_stored_bytes_verbatim() {
        let _guard = test_lock();
        let dir = TestDir::new("text");
        let content = b"episode\tmeta\nkind=video\n";
        let uri = dir.write("text.txt", content);
        let null = std::ptr::null();
        let ptr = unsafe { lance_object_store_read_text(uri.as_ptr(), null, null, 0) };

        assert!(!ptr.is_null(), "read_text failed: {}", last_error());
        assert_eq!(unsafe { CStr::from_ptr(ptr) }.to_bytes(), content);
        unsafe { crate::error::lance_free_string(ptr) };
    }

    #[test]
    #[cfg(unix)]
    fn exists_and_read_text_work_without_listing_the_parent() {
        use std::os::unix::fs::PermissionsExt;
        let _guard = test_lock();
        let dir = TestDir::new("marker-no-list");
        let content = b"owner\tcatalog\n";
        let uri = dir.write(".hyleon_owner", content);
        let null = std::ptr::null();

        std::fs::set_permissions(&dir.0, std::fs::Permissions::from_mode(0o111)).unwrap();
        let found = unsafe { lance_object_store_exists(uri.as_ptr(), null, null, 0) };
        let ptr = unsafe { lance_object_store_read_text(uri.as_ptr(), null, null, 0) };
        let error = last_error();
        std::fs::set_permissions(&dir.0, std::fs::Permissions::from_mode(0o755)).unwrap();

        assert_eq!(found, 1, "{error}");
        assert!(!ptr.is_null(), "read_text failed: {error}");
        assert_eq!(unsafe { CStr::from_ptr(ptr) }.to_bytes(), content);
        unsafe { crate::error::lance_free_string(ptr) };
    }

    #[test]
    fn exists_reports_a_missing_marker_as_absent() {
        let _guard = test_lock();
        let dir = TestDir::new("marker-absent");
        let uri = object_uri(&dir, ".hyleon_deleting");
        let null = std::ptr::null();

        let found = unsafe { lance_object_store_exists(uri.as_ptr(), null, null, 0) };
        assert_eq!(found, 0, "{}", last_error());
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    #[test]
    fn read_text_reports_a_missing_marker_as_a_location_error() {
        let _guard = test_lock();
        let dir = TestDir::new("marker-text-absent");
        let uri = object_uri(&dir, ".hyleon_owner");
        let null = std::ptr::null();
        let ptr = unsafe { lance_object_store_read_text(uri.as_ptr(), null, null, 0) };

        assert!(
            ptr.is_null(),
            "read_text returned text for a missing marker"
        );
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::LocationStore as i32
        );
        let message = last_error();
        assert!(message.contains(uri.to_str().unwrap()), "{message}");
        assert!(message.contains("does not carry it"), "{message}");
    }

    fn list_export(uri: &CString) -> Result<String, String> {
        let null = std::ptr::null();
        let ptr = unsafe { lance_object_store_list(uri.as_ptr(), null, null, 0) };
        if ptr.is_null() {
            return Err(last_error());
        }
        let text = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { crate::error::lance_free_string(ptr) };
        Ok(text)
    }

    #[test]
    fn list_payload_keeps_separator_free_entries() {
        let entries = vec![
            ("events.bin".to_string(), false),
            ("nested".to_string(), true),
        ];
        let payload = list_payload(&entries, "/tmp/root").expect("entries convert");
        assert_eq!(payload.as_bytes(), b"events.bin\tfile\nnested\tdir\n");
    }

    #[test]
    fn list_payload_rejects_names_the_tsv_protocol_cannot_carry() {
        for (name, code) in [
            ("a\nb.bin", ErrorCode::InvalidArgument),
            ("a\tb.bin", ErrorCode::InvalidArgument),
            ("a\0b.bin", ErrorCode::Utf8),
            ("", ErrorCode::InvalidArgument),
        ] {
            let entries = vec![("first.bin".to_string(), false), (name.to_string(), false)];
            let err =
                list_payload(&entries, "/tmp/root").expect_err("the payload must be rejected");
            assert_eq!(err.code as i32, code as i32, "{name:?}");
            assert!(err.message.contains("/tmp/root"), "{}", err.message);
            assert!(err.message.contains("item 2"), "{}", err.message);
        }
    }

    #[test]
    fn list_payload_keeps_an_empty_listing_empty() {
        let payload = list_payload(&[], "/tmp/root").expect("an empty listing converts");
        assert_eq!(payload.as_bytes(), b"");
    }

    #[test]
    fn list_export_lists_clean_entries() {
        let _guard = test_lock();
        let dir = TestDir::new("list");
        let root = CString::new(dir.0.to_str().unwrap().to_string()).unwrap();
        dir.write("plain.bin", b"x");
        std::fs::create_dir(dir.0.join("nested")).unwrap();

        let listing = list_export(&root).expect("a clean listing converts");
        let mut lines: Vec<&str> = listing.lines().collect();
        lines.sort_unstable();
        assert_eq!(lines, vec!["nested\tdir", "plain.bin\tfile"]);
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    fn invalid_utf8() -> CString {
        unsafe { CString::from_vec_unchecked(b"\xff\xfe".to_vec()) }
    }

    fn object_uri(dir: &TestDir, name: &str) -> CString {
        CString::new(dir.0.join(name).to_str().unwrap()).unwrap()
    }

    fn write_status(uri: *const std::ffi::c_char, data: *const u8, data_len: usize) -> i32 {
        let null = std::ptr::null();
        unsafe { lance_object_store_write(uri, data, data_len, null, null, 0) }
    }

    fn write_if_absent_status(
        uri: *const std::ffi::c_char,
        data: *const u8,
        data_len: usize,
    ) -> i32 {
        let null = std::ptr::null();
        unsafe { lance_object_store_write_if_absent(uri, data, data_len, null, null, 0) }
    }

    unsafe fn assert_write_side_rejects(
        uri: *const std::ffi::c_char,
        data: &[u8],
        keys: *const *const std::ffi::c_char,
        values: *const *const std::ffi::c_char,
        options_len: usize,
        code: ErrorCode,
        fragment: &str,
    ) {
        let written = unsafe {
            lance_object_store_write(uri, data.as_ptr(), data.len(), keys, values, options_len)
        };
        assert_eq!(written, -1);
        assert_eq!(crate::error::lance_last_error_code(), code as i32);
        assert!(last_error().contains(fragment), "write: {}", last_error());

        let absent = unsafe {
            lance_object_store_write_if_absent(
                uri,
                data.as_ptr(),
                data.len(),
                keys,
                values,
                options_len,
            )
        };
        assert_eq!(absent, -1);
        assert_eq!(crate::error::lance_last_error_code(), code as i32);
        assert!(
            last_error().contains(fragment),
            "write_if_absent: {}",
            last_error()
        );

        let deleted = unsafe { lance_object_store_delete(uri, keys, values, options_len) };
        assert_eq!(deleted, -1);
        assert_eq!(crate::error::lance_last_error_code(), code as i32);
        assert!(last_error().contains(fragment), "delete: {}", last_error());

        let removed = unsafe { lance_object_store_remove_tree(uri, keys, values, options_len) };
        assert_eq!(removed, -1);
        assert_eq!(crate::error::lance_last_error_code(), code as i32);
        assert!(
            last_error().contains(fragment),
            "remove_tree: {}",
            last_error()
        );

        let found = unsafe { lance_object_store_exists(uri, keys, values, options_len) };
        assert_eq!(found, -1);
        assert_eq!(crate::error::lance_last_error_code(), code as i32);
        assert!(last_error().contains(fragment), "exists: {}", last_error());
    }

    #[test]
    fn write_entries_accept_an_empty_payload() {
        let _guard = test_lock();
        let dir = TestDir::new("write-empty");
        let written = object_uri(&dir, "written.txt");
        let absent = object_uri(&dir, "absent.txt");
        let empty = std::ptr::null();

        let rc = write_status(written.as_ptr(), empty, 0);
        assert_eq!(rc, 0, "{}", last_error());
        assert_eq!(unsafe { object_size(&written) }, 0);
        assert!(unsafe { read_bytes(&written) }.is_empty());

        let answer = write_if_absent_status(absent.as_ptr(), empty, 0);
        assert_eq!(answer, 1, "{}", last_error());
        assert_eq!(unsafe { object_size(&absent) }, 0);
        assert!(unsafe { read_bytes(&absent) }.is_empty());
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    #[test]
    fn write_entries_reject_null_data_with_a_non_zero_length() {
        let _guard = test_lock();
        let dir = TestDir::new("write-null-data");
        let uri = object_uri(&dir, "object.bin");
        let data = std::ptr::null();

        let rc = write_status(uri.as_ptr(), data, 4);
        assert_eq!(rc, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
        assert!(last_error().contains("data is null"), "{}", last_error());

        let answer = write_if_absent_status(uri.as_ptr(), data, 4);
        assert_eq!(answer, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
        assert!(last_error().contains("data is null"), "{}", last_error());
        assert!(!dir.0.join("object.bin").exists());
    }

    #[test]
    fn write_side_entries_reject_a_null_uri() {
        let _guard = test_lock();
        let data = b"location\n";
        unsafe {
            assert_write_side_rejects(
                std::ptr::null(),
                data,
                std::ptr::null(),
                std::ptr::null(),
                0,
                ErrorCode::InvalidArgument,
                "uri is null",
            );
        }
    }

    #[test]
    fn prefix_size_sums_the_objects_under_a_prefix() {
        let _guard = test_lock();
        let dir = TestDir::new("prefix-size");
        let first = object_uri(&dir, "first.txt");
        let second = object_uri(&dir, "second.txt");
        let payload = b"abcd";
        let null = std::ptr::null();
        assert_eq!(
            write_status(first.as_ptr(), payload.as_ptr(), payload.len()),
            0,
            "{}",
            last_error()
        );
        assert_eq!(
            write_status(second.as_ptr(), payload.as_ptr(), payload.len()),
            0,
            "{}",
            last_error()
        );
        let prefix = CString::new(dir.0.to_str().unwrap()).unwrap();
        let mut bytes = 0u64;
        let out = std::ptr::addr_of_mut!(bytes);
        let rc = unsafe { lance_object_store_prefix_size(prefix.as_ptr(), null, null, 0, out) };
        assert_eq!(rc, 0, "{}", last_error());
        assert_eq!(bytes, 8);
    }

    #[test]
    fn prefix_size_rejects_a_null_uri() {
        let _guard = test_lock();
        let mut bytes = 0u64;
        let out = std::ptr::addr_of_mut!(bytes);
        let rc = unsafe {
            lance_object_store_prefix_size(
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                out,
            )
        };
        assert_eq!(rc, -1);
        assert_eq!(
            crate::error::lance_last_error_code(),
            ErrorCode::InvalidArgument as i32
        );
        assert!(last_error().contains("uri is null"), "{}", last_error());
    }

    #[test]
    fn write_side_entries_reject_an_invalid_utf8_uri() {
        let _guard = test_lock();
        let uri = invalid_utf8();
        let data = b"location\n";
        let null = std::ptr::null();
        unsafe {
            assert_write_side_rejects(
                uri.as_ptr(),
                data,
                null,
                null,
                0,
                ErrorCode::Utf8,
                "uri utf8",
            );
        }
    }

    #[test]
    fn write_side_entries_reject_storage_options_that_do_not_pair_up() {
        let _guard = test_lock();
        let dir = TestDir::new("write-options");
        let uri = object_uri(&dir, "object.bin");
        let data = b"location\n";
        let null = std::ptr::null();
        let value = CString::new("value").unwrap();
        let value_ptrs = [value.as_ptr()];

        unsafe {
            assert_write_side_rejects(
                uri.as_ptr(),
                data,
                null,
                value_ptrs.as_ptr(),
                1,
                ErrorCode::InvalidArgument,
                "option_keys is null with non-zero length",
            );
        }

        let key = CString::new("access_key_id").unwrap();
        let key_ptrs = [key.as_ptr()];
        let bad_value = invalid_utf8();
        let bad_value_ptrs = [bad_value.as_ptr()];

        unsafe {
            assert_write_side_rejects(
                uri.as_ptr(),
                data,
                key_ptrs.as_ptr(),
                bad_value_ptrs.as_ptr(),
                1,
                ErrorCode::Utf8,
                "option_values[0] utf8",
            );
        }
    }

    #[test]
    fn write_if_absent_reports_written_then_existing() {
        let _guard = test_lock();
        let dir = TestDir::new("write-absent");
        let uri = object_uri(&dir, "location.txt");
        let first = b"first\n";
        let second = b"second\n";

        let answer = write_if_absent_status(uri.as_ptr(), first.as_ptr(), first.len());
        assert_eq!(answer, 1, "{}", last_error());
        assert_eq!(crate::error::lance_last_error_code(), 0);

        let answer = write_if_absent_status(uri.as_ptr(), second.as_ptr(), second.len());
        assert_eq!(answer, 0, "{}", last_error());
        assert_eq!(crate::error::lance_last_error_code(), 0);
        assert_eq!(unsafe { read_bytes(&uri) }, first.to_vec());
    }

    #[test]
    fn write_if_absent_answers_only_the_three_published_statuses() {
        assert_eq!(
            write_if_absent_answer("memory://object", Ok(())).unwrap(),
            ConditionalWrite::Written
        );
        assert_eq!(
            write_if_absent_answer(
                "memory://object",
                Err(ObjectStoreError::AlreadyExists {
                    path: "object".into(),
                    source: std::io::Error::other("exists").into(),
                }),
            )
            .unwrap(),
            ConditionalWrite::AlreadyExists
        );

        let err = write_if_absent_answer(
            "memory://object",
            Err(ObjectStoreError::Generic {
                store: "test",
                source: std::io::Error::other("boom").into(),
            }),
        )
        .unwrap_err();
        assert_eq!(err.code as i32, ErrorCode::LocationStore as i32);
        assert!(
            err.message.contains("write 'memory://object'"),
            "{}",
            err.message
        );
    }

    #[test]
    fn write_if_absent_reports_unsupported_conditional_puts_as_failure() {
        for answer in [
            write_if_absent_answer(
                "memory://object",
                Err(ObjectStoreError::NotSupported {
                    source: std::io::Error::other("no conditional create").into(),
                }),
            )
            .unwrap(),
            write_if_absent_answer(
                "memory://object",
                Err(ObjectStoreError::NotImplemented {
                    operation: "put_if_absent".into(),
                    implementer: "test".into(),
                }),
            )
            .unwrap(),
        ] {
            assert_eq!(answer, ConditionalWrite::Unsupported);
        }

        clear_last_error();
        let status = answer_write_if_absent(Ok(ConditionalWrite::Unsupported));
        assert_eq!(status, LANCE_STATUS_FAILED);
        assert_eq!(
            lance_last_error_code(),
            ErrorCode::ObjectStoreWriteUnsupported as i32
        );
        assert!(
            last_error().contains("does not support conditional writes"),
            "{}",
            last_error()
        );
    }

    #[test]
    fn write_if_absent_statuses_are_the_published_three() {
        let written = answer_write_if_absent(write_if_absent_answer("memory://object", Ok(())));
        assert_eq!(written, LANCE_STATUS_EMPTY);

        let existing = answer_write_if_absent(write_if_absent_answer(
            "memory://object",
            Err(ObjectStoreError::AlreadyExists {
                path: "object".into(),
                source: std::io::Error::other("exists").into(),
            }),
        ));
        assert_eq!(existing, LANCE_STATUS_DONE);

        let failed = outcome::rejected::<i32>(FfiError::new(
            ErrorCode::ObjectStoreWriteUnsupported,
            "the object store does not support conditional writes",
        ));
        assert_eq!(failed, LANCE_STATUS_FAILED);
        assert_eq!(
            answer_write_if_absent(Err::<ConditionalWrite, _>(FfiError::new(
                ErrorCode::ObjectStoreWriteUnsupported,
                "the object store does not support conditional writes",
            ))),
            LANCE_STATUS_FAILED
        );

        assert_header_integer_constant(
            "LANCE_ERROR_OBJECT_STORE_WRITE_UNSUPPORTED",
            i64::from(ErrorCode::ObjectStoreWriteUnsupported as i32),
        );
        assert_eq!(
            header_integer_constant("LANCE_OBJECT_STORE_WRITE_UNSUPPORTED"),
            None,
            "the header still publishes a status value outside the three-state set"
        );
    }

    #[test]
    fn delete_and_remove_tree_are_idempotent_on_missing_locations() {
        let _guard = test_lock();
        let dir = TestDir::new("write-missing");
        let object = object_uri(&dir, "missing.bin");
        let tree = object_uri(&dir, "missing-tree");
        let null = std::ptr::null();

        let rc = unsafe { lance_object_store_delete(object.as_ptr(), null, null, 0) };
        assert_eq!(rc, 0, "{}", last_error());
        assert_eq!(crate::error::lance_last_error_code(), 0);

        let rc = unsafe { lance_object_store_remove_tree(tree.as_ptr(), null, null, 0) };
        assert_eq!(rc, 0, "{}", last_error());
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }

    #[test]
    fn delete_and_remove_tree_clear_a_written_location() {
        let _guard = test_lock();
        let dir = TestDir::new("write-cleared");
        let object = object_uri(&dir, "location.txt");
        let content = b"location\n";
        let null = std::ptr::null();

        let rc = write_status(object.as_ptr(), content.as_ptr(), content.len());
        assert_eq!(rc, 0, "{}", last_error());
        let found = unsafe { lance_object_store_exists(object.as_ptr(), null, null, 0) };
        assert_eq!(found, 1, "{}", last_error());

        let rc = unsafe { lance_object_store_delete(object.as_ptr(), null, null, 0) };
        assert_eq!(rc, 0, "{}", last_error());
        let found = unsafe { lance_object_store_exists(object.as_ptr(), null, null, 0) };
        assert_eq!(found, 0, "{}", last_error());

        std::fs::create_dir(dir.0.join("nested")).unwrap();
        dir.write("nested/one.bin", b"one");
        dir.write("two.bin", b"two");
        let tree = CString::new(dir.0.to_str().unwrap()).unwrap();

        let rc = unsafe { lance_object_store_remove_tree(tree.as_ptr(), null, null, 0) };
        assert_eq!(rc, 0, "{}", last_error());
        assert!(!dir.0.exists());
        assert_eq!(crate::error::lance_last_error_code(), 0);
    }
}
