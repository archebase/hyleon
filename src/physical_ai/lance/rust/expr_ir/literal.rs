use super::{
    validate_decimal128, LIT_ARRAY, LIT_BOOL, LIT_DATE32, LIT_DECIMAL128, LIT_F32, LIT_F64,
    LIT_I64, LIT_LIST, LIT_MAP, LIT_NULL, LIT_STRING, LIT_STRUCT, LIT_TIMESTAMP, LIT_U64,
    TS_UNIT_MICROSECOND, TS_UNIT_MILLISECOND, TS_UNIT_NANOSECOND, TS_UNIT_SECOND, TYPE_ARRAY,
    TYPE_BOOL, TYPE_DATE32, TYPE_DECIMAL128, TYPE_FLOAT32, TYPE_FLOAT64, TYPE_INT16, TYPE_INT32,
    TYPE_INT64, TYPE_INT8, TYPE_LIST, TYPE_MAP, TYPE_STRUCT, TYPE_TIMESTAMP, TYPE_UINT16,
    TYPE_UINT32, TYPE_UINT64, TYPE_UINT8, TYPE_VARCHAR,
};
use crate::constants::{max_expr_ir_array_size, max_expr_ir_depth};
use crate::ir_cursor::ByteCursor;
use arrow::array::{
    new_empty_array, Array, ArrayRef, FixedSizeListArray, ListArray, MapArray, StructArray,
};
use arrow::buffer::OffsetBuffer;
use arrow::datatypes::{DataType, Field, Fields, TimeUnit};
use datafusion::common::ScalarValue;
use lance::deps::datafusion;
use std::sync::Arc;

fn check_depth(depth: u32) -> Result<(), String> {
    let limit = max_expr_ir_depth();
    if depth > limit {
        return Err(format!(
            "expr_ir nesting depth {depth} exceeds limit {limit}"
        ));
    }
    Ok(())
}

pub(super) fn parse_type(cursor: &mut ByteCursor<'_>, depth: u32) -> Result<DataType, String> {
    check_depth(depth)?;
    match cursor.read_u8()? {
        TYPE_BOOL => Ok(DataType::Boolean),
        TYPE_INT8 => Ok(DataType::Int8),
        TYPE_INT16 => Ok(DataType::Int16),
        TYPE_INT32 => Ok(DataType::Int32),
        TYPE_INT64 => Ok(DataType::Int64),
        TYPE_UINT8 => Ok(DataType::UInt8),
        TYPE_UINT16 => Ok(DataType::UInt16),
        TYPE_UINT32 => Ok(DataType::UInt32),
        TYPE_UINT64 => Ok(DataType::UInt64),
        TYPE_FLOAT32 => Ok(DataType::Float32),
        TYPE_FLOAT64 => Ok(DataType::Float64),
        TYPE_VARCHAR => Ok(DataType::Utf8),
        TYPE_DATE32 => Ok(DataType::Date32),
        TYPE_TIMESTAMP => {
            let unit = match cursor.read_u8()? {
                TS_UNIT_SECOND => TimeUnit::Second,
                TS_UNIT_MILLISECOND => TimeUnit::Millisecond,
                TS_UNIT_MICROSECOND => TimeUnit::Microsecond,
                TS_UNIT_NANOSECOND => TimeUnit::Nanosecond,
                other => return Err(format!("invalid expr_ir timestamp unit: {other}")),
            };
            Ok(DataType::Timestamp(unit, None))
        }
        TYPE_DECIMAL128 => {
            let precision = cursor.read_u8()?;
            let scale = validate_decimal128(precision, cursor.read_u8()?)?;
            Ok(DataType::Decimal128(precision, scale))
        }
        TYPE_LIST => {
            let child = parse_type(cursor, depth + 1)?;
            Ok(DataType::List(Arc::new(Field::new_list_field(child, true))))
        }
        TYPE_ARRAY => {
            let child = parse_type(cursor, depth + 1)?;
            let size = cursor.read_u32()?;
            if size > max_expr_ir_array_size() {
                return Err(format!("invalid expr_ir array size: {size}"));
            }
            let size =
                i32::try_from(size).map_err(|_| format!("invalid expr_ir array size: {size}"))?;
            Ok(DataType::FixedSizeList(
                Arc::new(Field::new_list_field(child, true)),
                size,
            ))
        }
        TYPE_STRUCT => {
            let count = cursor.read_count()?;
            let capacity = cursor.capacity_for(count)?;
            let mut fields = Vec::with_capacity(capacity);
            for _ in 0..count {
                let name = cursor.read_string()?;
                let child = parse_type(cursor, depth + 1)?;
                fields.push(Field::new(name, child, true));
            }
            Ok(DataType::Struct(Fields::from(fields)))
        }
        TYPE_MAP => {
            let key = parse_type(cursor, depth + 1)?;
            let value = parse_type(cursor, depth + 1)?;
            let key_field = Field::new("key", key, false);
            let value_field = Field::new("value", value, true);
            let entry = Field::new(
                "entries",
                DataType::Struct(Fields::from(vec![key_field, value_field])),
                false,
            );
            Ok(DataType::Map(Arc::new(entry), false))
        }
        other => Err(format!("invalid expr_ir type tag: {other}")),
    }
}

pub(super) fn parse_literal(
    cursor: &mut ByteCursor<'_>,
    depth: u32,
) -> Result<ScalarValue, String> {
    check_depth(depth)?;
    match cursor.read_u8()? {
        LIT_NULL => Ok(ScalarValue::Null),
        LIT_BOOL => Ok(ScalarValue::Boolean(Some(cursor.read_u8()? != 0))),
        LIT_I64 => Ok(ScalarValue::Int64(Some(cursor.read_i64()?))),
        LIT_U64 => Ok(ScalarValue::UInt64(Some(cursor.read_u64()?))),
        LIT_F32 => Ok(ScalarValue::Float32(Some(cursor.read_f32()?))),
        LIT_F64 => Ok(ScalarValue::Float64(Some(cursor.read_f64()?))),
        LIT_STRING => Ok(ScalarValue::Utf8(Some(cursor.read_string()?))),
        LIT_DATE32 => Ok(ScalarValue::Date32(Some(cursor.read_i32()?))),
        LIT_TIMESTAMP => {
            let unit = cursor.read_u8()?;
            let value = cursor.read_i64()?;
            match unit {
                TS_UNIT_SECOND => Ok(ScalarValue::TimestampSecond(Some(value), None)),
                TS_UNIT_MILLISECOND => Ok(ScalarValue::TimestampMillisecond(Some(value), None)),
                TS_UNIT_MICROSECOND => Ok(ScalarValue::TimestampMicrosecond(Some(value), None)),
                TS_UNIT_NANOSECOND => Ok(ScalarValue::TimestampNanosecond(Some(value), None)),
                other => Err(format!("invalid expr_ir timestamp unit: {other}")),
            }
        }
        LIT_DECIMAL128 => {
            let precision = cursor.read_u8()?;
            let scale = validate_decimal128(precision, cursor.read_u8()?)?;
            Ok(ScalarValue::Decimal128(
                Some(cursor.read_i128()?),
                precision,
                scale,
            ))
        }
        LIT_LIST => parse_list_literal(cursor, depth),
        LIT_ARRAY => parse_array_literal(cursor, depth),
        LIT_STRUCT => parse_struct_literal(cursor, depth),
        LIT_MAP => parse_map_literal(cursor, depth),
        other => Err(format!("invalid expr_ir literal tag: {other}")),
    }
}

fn coerce_scalar(value: ScalarValue, target: &DataType) -> Result<ScalarValue, String> {
    if value.is_null() {
        return ScalarValue::try_new_null(target)
            .map_err(|e| format!("expr_ir literal null for {target}: {e}"));
    }
    if &value.data_type() == target {
        return Ok(value);
    }
    value
        .cast_to(target)
        .map_err(|e| format!("expr_ir literal cast to {target}: {e}"))
}

fn scalar_values_array(values: &[ScalarValue], data_type: &DataType) -> Result<ArrayRef, String> {
    if values.is_empty() {
        return Ok(new_empty_array(data_type));
    }
    let mut arrays = Vec::with_capacity(values.len());
    for value in values {
        arrays.push(
            value
                .to_array()
                .map_err(|e| format!("expr_ir literal array: {e}"))?,
        );
    }
    let mut refs: Vec<&dyn Array> = Vec::with_capacity(arrays.len());
    for array in &arrays {
        refs.push(array.as_ref());
    }
    arrow::compute::concat(&refs).map_err(|e| format!("expr_ir literal concat: {e}"))
}

fn parse_list_literal(cursor: &mut ByteCursor<'_>, depth: u32) -> Result<ScalarValue, String> {
    let data_type = parse_type(cursor, 0)?;
    let DataType::List(field) = data_type else {
        return Err(format!("expr_ir list literal has type {data_type:?}"));
    };
    let count = cursor.read_count()?;
    let capacity = cursor.capacity_for(count)?;
    let mut values = Vec::with_capacity(capacity);
    for _ in 0..count {
        let value = parse_literal(cursor, depth + 1)?;
        values.push(coerce_scalar(value, field.data_type())?);
    }
    let values_array = scalar_values_array(&values, field.data_type())?;
    let offset = i32::try_from(count).map_err(|_| format!("expr_ir list length {count}"))?;
    let offsets = OffsetBuffer::new(vec![0, offset].into());
    let array = ListArray::try_new(field, offsets, values_array, None)
        .map_err(|e| format!("expr_ir list literal: {e}"))?;
    Ok(ScalarValue::List(Arc::new(array)))
}

fn parse_array_literal(cursor: &mut ByteCursor<'_>, depth: u32) -> Result<ScalarValue, String> {
    let data_type = parse_type(cursor, 0)?;
    let DataType::FixedSizeList(field, size) = data_type else {
        return Err(format!("expr_ir array literal has type {data_type:?}"));
    };
    let count = cursor.read_count()?;
    let expected = usize::try_from(size)
        .map_err(|_| format!("expr_ir array literal has negative size {size}"))?;
    if count != expected {
        return Err(format!(
            "expr_ir array literal length {count} does not match size {size}"
        ));
    }
    let capacity = cursor.capacity_for(count)?;
    let mut values = Vec::with_capacity(capacity);
    for _ in 0..count {
        let value = parse_literal(cursor, depth + 1)?;
        values.push(coerce_scalar(value, field.data_type())?);
    }
    let values_array = scalar_values_array(&values, field.data_type())?;
    let array = FixedSizeListArray::try_new_with_length(field, size, values_array, None, 1)
        .map_err(|e| format!("expr_ir array literal: {e}"))?;
    Ok(ScalarValue::FixedSizeList(Arc::new(array)))
}

fn parse_struct_literal(cursor: &mut ByteCursor<'_>, depth: u32) -> Result<ScalarValue, String> {
    let data_type = parse_type(cursor, 0)?;
    let DataType::Struct(fields) = data_type else {
        return Err(format!("expr_ir struct literal has type {data_type:?}"));
    };
    let count = cursor.read_count()?;
    if count != fields.len() {
        return Err(format!(
            "expr_ir struct literal field count {count} does not match type field count {}",
            fields.len()
        ));
    }
    let mut arrays = Vec::with_capacity(fields.len());
    for field in &fields {
        let value = parse_literal(cursor, depth + 1)?;
        let value = coerce_scalar(value, field.data_type())?;
        arrays.push(
            value
                .to_array()
                .map_err(|e| format!("expr_ir struct literal field: {e}"))?,
        );
    }
    let array = if fields.is_empty() {
        StructArray::new_empty_fields(1, None)
    } else {
        StructArray::try_new(fields, arrays, None)
            .map_err(|e| format!("expr_ir struct literal: {e}"))?
    };
    Ok(ScalarValue::Struct(Arc::new(array)))
}

fn parse_map_literal(cursor: &mut ByteCursor<'_>, depth: u32) -> Result<ScalarValue, String> {
    let data_type = parse_type(cursor, 0)?;
    let DataType::Map(entry_field, sorted) = data_type else {
        return Err(format!("expr_ir map literal has type {data_type:?}"));
    };
    let DataType::Struct(struct_fields) = entry_field.data_type() else {
        return Err("expr_ir map literal type has a non-struct entry".to_string());
    };
    if struct_fields.len() != 2 {
        return Err("expr_ir map literal type must have two entry fields".to_string());
    }
    let key_field = struct_fields[0].clone();
    let value_field = struct_fields[1].clone();
    let count = cursor.read_count()?;
    let capacity = cursor.capacity_for(count)?;
    let mut keys = Vec::with_capacity(capacity);
    let mut values = Vec::with_capacity(capacity);
    for _ in 0..count {
        let key = parse_literal(cursor, depth + 1)?;
        let key = coerce_scalar(key, key_field.data_type())?;
        if key.is_null() {
            return Err("expr_ir map literal has a null key".to_string());
        }
        let value = parse_literal(cursor, depth + 1)?;
        values.push(coerce_scalar(value, value_field.data_type())?);
        keys.push(key);
    }
    let keys_array = scalar_values_array(&keys, key_field.data_type())?;
    let values_array = scalar_values_array(&values, value_field.data_type())?;
    let entries = StructArray::try_new(struct_fields.clone(), vec![keys_array, values_array], None)
        .map_err(|e| format!("expr_ir map literal entries: {e}"))?;
    let offset = i32::try_from(count).map_err(|_| format!("expr_ir map length {count}"))?;
    let offsets = OffsetBuffer::new(vec![0, offset].into());
    let array = MapArray::try_new(entry_field, offsets, entries, None, sorted)
        .map_err(|e| format!("expr_ir map literal: {e}"))?;
    Ok(ScalarValue::Map(Arc::new(array)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::expr_ir::{MAGIC, TAG_CAST, TAG_LITERAL};
    use crate::ir_encode::{push_len, push_string, push_u32};

    fn wrap_payload(payload: &[u8]) -> Vec<u8> {
        let mut out = MAGIC.to_vec();
        out.extend_from_slice(payload);
        out
    }

    fn null_literal(out: &mut Vec<u8>) {
        out.push(LIT_NULL);
    }

    fn i64_literal(out: &mut Vec<u8>, value: i64) {
        out.push(LIT_I64);
        out.extend_from_slice(&value.to_le_bytes());
    }

    fn string_literal(out: &mut Vec<u8>, value: &str) {
        out.push(LIT_STRING);
        push_string(out, value);
    }

    fn list_type(out: &mut Vec<u8>, child: &[u8]) {
        out.push(TYPE_LIST);
        out.extend_from_slice(child);
    }

    fn array_type(out: &mut Vec<u8>, child: &[u8], size: u32) {
        out.push(TYPE_ARRAY);
        out.extend_from_slice(child);
        push_u32(out, size);
    }

    fn struct_type(out: &mut Vec<u8>, fields: &[(&str, &[u8])]) {
        out.push(TYPE_STRUCT);
        push_u32(out, u32::try_from(fields.len()).unwrap());
        for (name, field_type) in fields {
            push_string(out, name);
            out.extend_from_slice(field_type);
        }
    }

    fn map_type(out: &mut Vec<u8>, key: &[u8], value: &[u8]) {
        out.push(TYPE_MAP);
        out.extend_from_slice(key);
        out.extend_from_slice(value);
    }

    fn parse_payload(payload: &[u8]) -> Result<ScalarValue, String> {
        let mut cursor = ByteCursor::new(payload);
        let value = parse_literal(&mut cursor, 0)?;
        if !cursor.is_eof() {
            return Err("trailing bytes in expr_ir literal".to_string());
        }
        Ok(value)
    }

    fn assert_all_truncations_rejected(payload: &[u8]) {
        for end in 0..payload.len() {
            let mut cursor = ByteCursor::new(&payload[..end]);
            assert!(
                parse_literal(&mut cursor, 0).is_err(),
                "prefix of {end} bytes must be rejected"
            );
        }
    }

    const I64_TYPE: &[u8] = &[TYPE_INT64];
    const STRING_TYPE: &[u8] = &[TYPE_VARCHAR];
    const FLOAT_TYPE: &[u8] = &[TYPE_FLOAT32];

    #[test]
    fn list_literal_round_trips_with_nulls_and_empty() {
        let mut type_bytes = Vec::new();
        list_type(&mut type_bytes, STRING_TYPE);
        let mut payload = vec![LIT_LIST];
        payload.extend_from_slice(&type_bytes);
        push_u32(&mut payload, 3);
        string_literal(&mut payload, "a");
        null_literal(&mut payload);
        string_literal(&mut payload, "c");
        let value = parse_payload(&payload).unwrap();
        let ScalarValue::List(array) = value else {
            panic!("expected list scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.value(0).len(), 3);
        assert_eq!(array.value(0).null_count(), 1);
        assert_all_truncations_rejected(&payload);

        let mut empty_type = Vec::new();
        list_type(&mut empty_type, I64_TYPE);
        let mut empty_payload = vec![LIT_LIST];
        empty_payload.extend_from_slice(&empty_type);
        push_u32(&mut empty_payload, 0);
        let empty = parse_payload(&empty_payload).unwrap();
        let ScalarValue::List(array) = empty else {
            panic!("expected empty list scalar");
        };
        assert_eq!(array.value(0).len(), 0);
        assert_all_truncations_rejected(&empty_payload);

        let mut nested_type = Vec::new();
        list_type(&mut nested_type, &empty_type);
        let mut nested_payload = vec![LIT_LIST];
        nested_payload.extend_from_slice(&nested_type);
        push_u32(&mut nested_payload, 2);
        nested_payload.extend_from_slice(&empty_payload);
        null_literal(&mut nested_payload);
        let nested = parse_payload(&nested_payload).unwrap();
        let ScalarValue::List(array) = nested else {
            panic!("expected nested list scalar");
        };
        assert_eq!(array.value(0).len(), 2);
        assert_eq!(array.value(0).null_count(), 1);
    }

    #[test]
    fn array_literal_round_trips_and_validates_size() {
        let mut type_bytes = Vec::new();
        array_type(&mut type_bytes, FLOAT_TYPE, 2);
        let mut payload = vec![LIT_ARRAY];
        payload.extend_from_slice(&type_bytes);
        push_u32(&mut payload, 2);
        payload.push(LIT_F32);
        payload.extend_from_slice(&1.0f32.to_le_bytes());
        payload.push(LIT_F32);
        payload.extend_from_slice(&2.5f32.to_le_bytes());
        let value = parse_payload(&payload).unwrap();
        let ScalarValue::FixedSizeList(array) = value else {
            panic!("expected fixed size list scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.value_length(), 2);
        assert_eq!(array.value(0).len(), 2);
        assert_all_truncations_rejected(&payload);

        let mut bad = vec![LIT_ARRAY];
        bad.extend_from_slice(&type_bytes);
        push_u32(&mut bad, 3);
        assert!(parse_payload(&bad).is_err());

        let mut empty_type = Vec::new();
        array_type(&mut empty_type, I64_TYPE, 0);
        let mut empty_payload = vec![LIT_ARRAY];
        empty_payload.extend_from_slice(&empty_type);
        push_u32(&mut empty_payload, 0);
        let empty = parse_payload(&empty_payload).unwrap();
        let ScalarValue::FixedSizeList(array) = empty else {
            panic!("expected empty fixed size list scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.value_length(), 0);
        assert_all_truncations_rejected(&empty_payload);
    }

    #[test]
    fn struct_literal_round_trips_with_field_names_and_nulls() {
        let mut type_bytes = Vec::new();
        struct_type(&mut type_bytes, &[("name", STRING_TYPE), ("n", I64_TYPE)]);
        let mut payload = vec![LIT_STRUCT];
        payload.extend_from_slice(&type_bytes);
        push_u32(&mut payload, 2);
        string_literal(&mut payload, "x");
        null_literal(&mut payload);
        let value = parse_payload(&payload).unwrap();
        let ScalarValue::Struct(array) = value else {
            panic!("expected struct scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.fields().len(), 2);
        assert_eq!(array.fields()[0].name(), "name");
        assert_eq!(array.fields()[1].name(), "n");
        assert!(array.column(1).is_null(0));
        assert_all_truncations_rejected(&payload);

        let mut empty_type = Vec::new();
        struct_type(&mut empty_type, &[]);
        let mut empty_payload = vec![LIT_STRUCT];
        empty_payload.extend_from_slice(&empty_type);
        push_u32(&mut empty_payload, 0);
        let empty = parse_payload(&empty_payload).unwrap();
        let ScalarValue::Struct(array) = empty else {
            panic!("expected empty struct scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.fields().len(), 0);
        assert_all_truncations_rejected(&empty_payload);

        let mut wrong_count = vec![LIT_STRUCT];
        wrong_count.extend_from_slice(&type_bytes);
        push_u32(&mut wrong_count, 1);
        assert!(parse_payload(&wrong_count).is_err());
    }

    #[test]
    fn map_literal_round_trips_and_rejects_null_keys() {
        let mut type_bytes = Vec::new();
        map_type(&mut type_bytes, STRING_TYPE, I64_TYPE);
        let mut payload = vec![LIT_MAP];
        payload.extend_from_slice(&type_bytes);
        push_u32(&mut payload, 2);
        string_literal(&mut payload, "a");
        i64_literal(&mut payload, 1);
        string_literal(&mut payload, "b");
        null_literal(&mut payload);
        let value = parse_payload(&payload).unwrap();
        let ScalarValue::Map(array) = value else {
            panic!("expected map scalar");
        };
        assert_eq!(array.len(), 1);
        assert_eq!(array.value_length(0), 2);
        assert_eq!(array.keys().len(), 2);
        assert!(array.values().is_null(1));
        assert_all_truncations_rejected(&payload);

        let mut null_key = vec![LIT_MAP];
        null_key.extend_from_slice(&type_bytes);
        push_u32(&mut null_key, 1);
        null_literal(&mut null_key);
        i64_literal(&mut null_key, 1);
        assert!(parse_payload(&null_key).is_err());

        let mut empty_payload = vec![LIT_MAP];
        empty_payload.extend_from_slice(&type_bytes);
        push_u32(&mut empty_payload, 0);
        let empty = parse_payload(&empty_payload).unwrap();
        let ScalarValue::Map(array) = empty else {
            panic!("expected empty map scalar");
        };
        assert_eq!(array.value_length(0), 0);
        assert_all_truncations_rejected(&empty_payload);
    }

    #[test]
    fn complex_type_hints_round_trip_and_validate_boundaries() {
        let mut list = Vec::new();
        list_type(&mut list, STRING_TYPE);
        let mut cursor = ByteCursor::new(&list);
        assert_eq!(
            parse_type(&mut cursor, 0).unwrap(),
            DataType::List(Arc::new(Field::new_list_field(DataType::Utf8, true)))
        );

        let mut array = Vec::new();
        array_type(&mut array, FLOAT_TYPE, 4);
        let mut cursor = ByteCursor::new(&array);
        assert_eq!(
            parse_type(&mut cursor, 0).unwrap(),
            DataType::FixedSizeList(Arc::new(Field::new_list_field(DataType::Float32, true)), 4)
        );

        let mut oversized = vec![TYPE_ARRAY, TYPE_FLOAT32];
        push_u32(&mut oversized, u32::MAX);
        let mut cursor = ByteCursor::new(&oversized);
        assert!(parse_type(&mut cursor, 0).is_err());

        let max_size = max_expr_ir_array_size();
        let mut above_limit = vec![TYPE_ARRAY, TYPE_FLOAT32];
        push_u32(&mut above_limit, max_size + 1);
        let mut cursor = ByteCursor::new(&above_limit);
        assert!(parse_type(&mut cursor, 0).is_err());
        let mut at_limit = vec![TYPE_ARRAY, TYPE_FLOAT32];
        push_u32(&mut at_limit, max_size);
        let mut cursor = ByteCursor::new(&at_limit);
        assert!(parse_type(&mut cursor, 0).is_ok());

        let mut entry = Vec::new();
        map_type(&mut entry, STRING_TYPE, I64_TYPE);
        let mut cursor = ByteCursor::new(&entry);
        let map = parse_type(&mut cursor, 0).unwrap();
        let DataType::Map(entry_field, sorted) = map else {
            panic!("expected map type");
        };
        assert!(!sorted);
        let DataType::Struct(entry_fields) = entry_field.data_type() else {
            panic!("expected struct entry");
        };
        assert_eq!(entry_fields[0].name(), "key");
        assert!(!entry_fields[0].is_nullable());
        assert_eq!(entry_fields[1].name(), "value");
        assert!(entry_fields[1].is_nullable());

        let mut fields = Vec::new();
        struct_type(&mut fields, &[("a b", I64_TYPE), ("", STRING_TYPE)]);
        let mut cursor = ByteCursor::new(&fields);
        let structure = parse_type(&mut cursor, 0).unwrap();
        let DataType::Struct(parsed_fields) = structure else {
            panic!("expected struct type");
        };
        assert_eq!(parsed_fields[0].name(), "a b");
        assert_eq!(parsed_fields[1].name(), "");

        let mut cast = vec![TAG_CAST];
        list_type(&mut cast, STRING_TYPE);
        let mut child = vec![TAG_LITERAL];
        string_literal(&mut child, "x");
        push_len(&mut cast, child.len());
        cast.extend_from_slice(&child);
        let parsed = crate::expr_ir::parse_expr_ir(&wrap_payload(&cast), None).unwrap();
        assert!(matches!(parsed, datafusion::logical_expr::Expr::Cast(_)));

        let mut nested_type = I64_TYPE.to_vec();
        for _ in 0..=max_expr_ir_depth() {
            let mut outer = vec![TYPE_LIST];
            outer.extend_from_slice(&nested_type);
            nested_type = outer;
        }
        let mut cursor = ByteCursor::new(&nested_type);
        let err = parse_type(&mut cursor, 0).unwrap_err();
        assert!(
            err.contains("depth") && err.contains(&max_expr_ir_depth().to_string()),
            "unexpected error: {err}"
        );

        let mut shallow = vec![TYPE_LIST];
        shallow.extend_from_slice(&list);
        let mut cursor = ByteCursor::new(&shallow);
        assert!(parse_type(&mut cursor, 0).is_ok());
    }

    #[test]
    fn complex_literal_depth_is_limited() {
        let mut child_type = Vec::new();
        list_type(&mut child_type, I64_TYPE);
        let mut payload = vec![LIT_LIST];
        payload.extend_from_slice(&child_type);
        push_u32(&mut payload, 0);
        for _ in 0..=max_expr_ir_depth() {
            let mut outer_type = vec![TYPE_LIST];
            outer_type.extend_from_slice(&child_type);
            let mut outer = vec![LIT_LIST];
            outer.extend_from_slice(&outer_type);
            push_u32(&mut outer, 1);
            outer.extend_from_slice(&payload);
            child_type = outer_type;
            payload = outer;
        }
        let err = parse_payload(&payload).unwrap_err();
        assert!(
            err.contains("depth") && err.contains(&max_expr_ir_depth().to_string()),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn malformed_complex_literals_are_rejected() {
        let mut mismatch = vec![LIT_LIST];
        list_type(&mut mismatch, I64_TYPE);
        push_u32(&mut mismatch, 1);
        string_literal(&mut mismatch, "not-an-int");
        assert!(parse_payload(&mismatch).is_err());

        let mut wrong_type = vec![LIT_LIST, TYPE_INT64];
        push_u32(&mut wrong_type, 0);
        assert!(parse_payload(&wrong_type).is_err());

        let mut bad_tag = vec![TAG_LITERAL, 99];
        assert!(crate::expr_ir::parse_expr_ir(&wrap_payload(&bad_tag), None).is_err());
        bad_tag.clear();
        let mut bad_type = vec![TAG_CAST, 99];
        push_u32(&mut bad_type, 0);
        assert!(crate::expr_ir::parse_expr_ir(&wrap_payload(&bad_type), None).is_err());

        let mut oversized_count = vec![LIT_LIST];
        list_type(&mut oversized_count, I64_TYPE);
        push_u32(&mut oversized_count, u32::MAX);
        assert!(parse_payload(&oversized_count).is_err());
    }

    #[test]
    fn nested_null_elements_take_the_declared_type() {
        let mut list = Vec::new();
        list_type(&mut list, STRING_TYPE);
        let mut payload = vec![LIT_LIST];
        payload.extend_from_slice(&list);
        push_u32(&mut payload, 1);
        null_literal(&mut payload);
        let value = parse_payload(&payload).unwrap();
        let ScalarValue::List(array) = value else {
            panic!("expected list scalar");
        };
        assert_eq!(array.value(0).data_type(), &DataType::Utf8);
        assert!(array.value(0).is_null(0));

        let mut fields = Vec::new();
        struct_type(&mut fields, &[("n", I64_TYPE)]);
        let mut struct_payload = vec![LIT_STRUCT];
        struct_payload.extend_from_slice(&fields);
        push_u32(&mut struct_payload, 1);
        null_literal(&mut struct_payload);
        let value = parse_payload(&struct_payload).unwrap();
        let ScalarValue::Struct(array) = value else {
            panic!("expected struct scalar");
        };
        assert_eq!(array.column(0).data_type(), &DataType::Int64);
        assert!(array.column(0).is_null(0));
    }
}
