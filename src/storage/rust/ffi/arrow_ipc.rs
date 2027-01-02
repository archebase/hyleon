use std::ffi::c_char;
use std::io::Cursor;
use std::sync::Arc;

use arrow::array::{Array, BinaryArray};
use arrow::datatypes::{DataType, Field, Schema};
use arrow::record_batch::RecordBatch;
use arrow_ipc::reader::StreamReader;
use arrow_ipc::writer::{
    DictionaryTracker, IpcDataGenerator, IpcWriteContext, IpcWriteOptions,
};

use crate::error::ErrorCode;

use super::out::to_c_status_with_string_out;
use super::util::{cstr_to_str, FfiError, FfiResult};

fn invalid(message: impl Into<String>) -> FfiError {
    FfiError::new(ErrorCode::InvalidArgument, message)
}

fn runtime_error(message: impl Into<String>) -> FfiError {
    FfiError::new(ErrorCode::Runtime, message)
}

fn base64_encode_bytes(bytes: &[u8]) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let first = chunk[0];
        let second = chunk.get(1).copied();
        let third = chunk.get(2).copied();
        out.push(char::from(ALPHABET[usize::from(first >> 2)]));
        out.push(char::from(ALPHABET[usize::from(
            ((first & 0x03) << 4) | (second.unwrap_or(0) >> 4),
        )]));
        if let Some(second) = second {
            out.push(char::from(ALPHABET[usize::from(
                ((second & 0x0f) << 2) | (third.unwrap_or(0) >> 6),
            )]));
        } else {
            out.push('=');
        }
        if let Some(third) = third {
            out.push(char::from(ALPHABET[usize::from(third & 0x3f)]));
        } else {
            out.push('=');
        }
    }
    out
}

fn base64_decode_text(text: &str) -> FfiResult<Vec<u8>> {
    let bytes = text.as_bytes();
    let mut output = Vec::with_capacity(text.len() / 4 * 3);
    let mut index = 0usize;
    let mut values = Vec::with_capacity(4);
    while index < bytes.len() {
        values.clear();
        while index < bytes.len() && values.len() < 4 {
            let ch = bytes[index];
            index += 1;
            if ch.is_ascii_whitespace() {
                continue;
            }
            let value = match ch {
                b'A'..=b'Z' => ch - b'A',
                b'a'..=b'z' => ch - b'a' + 26,
                b'0'..=b'9' => ch - b'0' + 52,
                b'+' => 62,
                b'/' => 63,
                b'=' => 64,
                _ => return Err(invalid("invalid base64 in Arrow IPC payload")),
            };
            values.push(value);
        }
        if values.is_empty() {
            break;
        }
        if values.len() != 4 {
            return Err(invalid("truncated base64 in Arrow IPC payload"));
        }
        let first = values[0];
        let second = values[1];
        let third = values[2];
        let fourth = values[3];
        if first >= 64 || second >= 64 {
            return Err(invalid("invalid base64 padding in Arrow IPC payload"));
        }
        output.push((first << 2) | (second >> 4));
        if third < 64 {
            output.push(((second & 0x0f) << 4) | (third >> 2));
            if fourth < 64 {
                output.push(((third & 0x03) << 6) | fourth);
            } else if fourth != 64 {
                return Err(invalid("invalid base64 in Arrow IPC payload"));
            }
        } else if third != 64 || fourth != 64 {
            return Err(invalid("invalid base64 padding in Arrow IPC payload"));
        }
    }
    Ok(output)
}

fn frame_ipc_message(header: &[u8], body: &[u8]) -> Vec<u8> {
    let padded_header_len = (header.len() + 7) & !7;
    let padding = padded_header_len - header.len();
    let mut stream = Vec::with_capacity(8 + padded_header_len + body.len());
    stream.extend_from_slice(&[0xff, 0xff, 0xff, 0xff]);
    stream.extend_from_slice(&(padded_header_len as u32).to_le_bytes());
    stream.extend_from_slice(header);
    stream.resize(stream.len() + padding, 0);
    stream.extend_from_slice(body);
    stream
}

fn encode_binary_batch(values: &[Vec<u8>]) -> FfiResult<String> {
    let schema = Arc::new(Schema::new(vec![Field::new("payload", DataType::Binary, false)]));
    let array = BinaryArray::from_iter_values(values.iter().map(|value| value.as_slice()));
    let batch = RecordBatch::try_new(schema.clone(), vec![Arc::new(array)])
        .map_err(|error| runtime_error(format!("build Arrow record batch: {error}")))?;
    let options = IpcWriteOptions::default();
    let generator = IpcDataGenerator::default();
    let mut schema_tracker = DictionaryTracker::new(false);
    let schema_message =
        generator.schema_to_bytes_with_dictionary_tracker(&schema, &mut schema_tracker, &options);
    let mut batch_tracker = DictionaryTracker::new(false);
    let mut write_context = IpcWriteContext::default();
    let (dictionaries, encoded) = generator
        .encode(&batch, &mut batch_tracker, &options, &mut write_context)
        .map_err(|error| runtime_error(format!("encode Arrow IPC record batch: {error}")))?;
    if !dictionaries.is_empty() {
        return Err(runtime_error("binary Arrow IPC batch unexpectedly encoded dictionaries"));
    }
    let value = serde_json::json!({
        "schema_b64": base64_encode_bytes(&schema_message.ipc_message),
        "header_b64": base64_encode_bytes(&encoded.ipc_message),
        "body_b64": base64_encode_bytes(&encoded.arrow_data),
        "num_rows": values.len(),
    });
    serde_json::to_string(&value)
        .map_err(|error| runtime_error(format!("serialize Arrow IPC result: {error}")))
}

fn decode_binary_batch(schema_b64: &str, header_b64: &str, body_b64: &str) -> FfiResult<String> {
    let schema = base64_decode_text(schema_b64)?;
    let header = base64_decode_text(header_b64)?;
    let body = base64_decode_text(body_b64)?;
    if schema.is_empty() || header.is_empty() {
        return Err(invalid("Arrow IPC schema and record batch header must be non-empty"));
    }
    let mut stream = frame_ipc_message(&schema, &[]);
    stream.extend_from_slice(&frame_ipc_message(&header, &body));
    let reader = StreamReader::try_new(Cursor::new(stream), None)
        .map_err(|error| runtime_error(format!("read Arrow IPC stream: {error}")))?;
    let batches: Vec<RecordBatch> = reader
        .collect::<Result<Vec<_>, _>>()
        .map_err(|error| runtime_error(format!("decode Arrow IPC record batch: {error}")))?;
    if batches.is_empty() {
        return Err(runtime_error("Arrow IPC payload contained no record batch"));
    }
    if batches.len() != 1 {
        return Err(runtime_error("Arrow IPC payload contained multiple record batches"));
    }
    let batch = &batches[0];
    if batch.num_columns() != 1 {
        return Err(runtime_error("Arrow IPC batch must have one binary payload column"));
    }
    let array = batch
        .column(0)
        .as_any()
        .downcast_ref::<BinaryArray>()
        .ok_or_else(|| runtime_error("Arrow IPC payload column is not binary"))?;
    let mut values = Vec::with_capacity(array.len());
    for index in 0..array.len() {
        if array.is_null(index) {
            return Err(runtime_error("Arrow IPC payload contains a null binary value"));
        }
        values.push(base64_encode_bytes(array.value(index)));
    }
    let value = serde_json::json!({
        "values_b64": values,
        "num_rows": batch.num_rows(),
    });
    serde_json::to_string(&value)
        .map_err(|error| runtime_error(format!("serialize Arrow IPC decode result: {error}")))
}

#[no_mangle]
pub unsafe extern "C" fn lance_arrow_ipc_encode_binary_batch(
    values: *const *const u8,
    lengths: *const i64,
    count: i64,
    out_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_json, "encode_arrow_ipc_binary_batch", || {
            if count < 0 {
                return Err(invalid("Arrow IPC batch row count cannot be negative"));
            }
            if count > 0 && (values.is_null() || lengths.is_null()) {
                return Err(invalid("Arrow IPC batch values and lengths must be provided"));
            }
            let mut rows = Vec::with_capacity(usize::try_from(count).unwrap_or(0));
            for index in 0..count {
                let length = unsafe { *lengths.add(usize::try_from(index).unwrap_or(0)) };
                if length < 0 {
                    return Err(invalid("Arrow IPC batch value length cannot be negative"));
                }
                let pointer = unsafe { *values.add(usize::try_from(index).unwrap_or(0)) };
                let mut value = Vec::with_capacity(usize::try_from(length).unwrap_or(0));
                if length > 0 {
                    if pointer.is_null() {
                        return Err(invalid("Arrow IPC batch value pointer is null"));
                    }
                    value.extend_from_slice(unsafe {
                        std::slice::from_raw_parts(pointer, usize::try_from(length).unwrap_or(0))
                    });
                }
                rows.push(value);
            }
            encode_binary_batch(&rows)
        })
    })
}

#[no_mangle]
pub unsafe extern "C" fn lance_arrow_ipc_decode_binary_batch(
    schema_b64: *const c_char,
    header_b64: *const c_char,
    body_b64: *const c_char,
    out_json: *mut *mut c_char,
) -> i32 {
    ffi_guard!({
        to_c_status_with_string_out(out_json, "decode_arrow_ipc_binary_batch", || {
            let schema = unsafe { cstr_to_str(schema_b64, "schema_b64")? };
            let header = unsafe { cstr_to_str(header_b64, "header_b64")? };
            let body = unsafe { cstr_to_str(body_b64, "body_b64")? };
            decode_binary_batch(&schema, &header, &body)
        })
    })
}
