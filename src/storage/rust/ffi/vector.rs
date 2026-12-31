use std::sync::Arc;

use arrow_array::builder::{FixedSizeListBuilder, PrimitiveBuilder};
use arrow_array::types::{ArrowPrimitiveType, Float32Type, Float64Type};
use arrow_array::{
    Array, ArrayRef, FixedSizeListArray, LargeListArray, ListArray, PrimitiveArray, RecordBatch,
};
use arrow_schema::{DataType, Field, FieldRef, Schema, SchemaRef};
use lance::dataset::WriteMode;

use crate::error::ErrorCode;

use super::util::FfiError;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum VectorListKind {
    List,
    LargeList,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum VectorElementType {
    Float32,
    Float64,
}

enum ListVectorRef<'a> {
    List(&'a ListArray),
    LargeList(&'a LargeListArray),
}

impl<'a> ListVectorRef<'a> {
    fn downcast(array: &'a dyn Array, list_kind: VectorListKind) -> Result<Self, String> {
        match list_kind {
            VectorListKind::List => array
                .as_any()
                .downcast_ref::<ListArray>()
                .map(Self::List)
                .ok_or_else(|| "vector column is not ListArray".to_string()),
            VectorListKind::LargeList => array
                .as_any()
                .downcast_ref::<LargeListArray>()
                .map(Self::LargeList)
                .ok_or_else(|| "vector column is not LargeListArray".to_string()),
        }
    }

    fn len(&self) -> usize {
        match self {
            Self::List(list) => list.len(),
            Self::LargeList(list) => list.len(),
        }
    }

    fn is_null(&self, index: usize) -> bool {
        match self {
            Self::List(list) => list.is_null(index),
            Self::LargeList(list) => list.is_null(index),
        }
    }

    #[allow(
        clippy::cast_sign_loss,
        clippy::cast_possible_truncation,
        reason = "arrow guarantees a ListArray offset is non-negative and fits usize; `as` is kept \
                  so an offset outside the child array yields a huge index that the existing \
                  bounds check reports instead of a new panic or error"
    )]
    fn value_offset(&self, index: usize) -> usize {
        match self {
            Self::List(list) => list.value_offsets()[index] as usize,
            Self::LargeList(list) => list.value_offsets()[index] as usize,
        }
    }

    #[allow(
        clippy::cast_sign_loss,
        clippy::cast_possible_truncation,
        reason = "arrow guarantees a ListArray value length is non-negative and fits usize; `as` \
                  keeps the shipped conversion, and a mismatch is still reported by the caller"
    )]
    fn value_length(&self, index: usize) -> usize {
        match self {
            Self::List(list) => list.value_length(index) as usize,
            Self::LargeList(list) => list.value_length(index) as usize,
        }
    }

    fn values(&self) -> &ArrayRef {
        match self {
            Self::List(list) => list.values(),
            Self::LargeList(list) => list.values(),
        }
    }
}

fn child_field(data_type: &DataType, list_kind: VectorListKind) -> Result<FieldRef, String> {
    match (list_kind, data_type) {
        (VectorListKind::List, DataType::List(field))
        | (VectorListKind::LargeList, DataType::LargeList(field)) => Ok(field.clone()),
        _ => Err("vector column has unexpected data type".to_string()),
    }
}

pub(super) fn validate_list_vector_dim(
    array: &dyn Array,
    list_kind: VectorListKind,
    expected_dim: usize,
) -> Result<(), String> {
    let list = ListVectorRef::downcast(array, list_kind)?;
    for index in 0..list.len() {
        if list.is_null(index) {
            continue;
        }
        let dim = list.value_length(index);
        if dim != expected_dim {
            return Err(format!(
                "vector dim mismatch: expected {expected_dim} got {dim}"
            ));
        }
    }
    Ok(())
}

pub(super) fn convert_list_array_to_fixed_size(
    array: &dyn Array,
    list_kind: VectorListKind,
    element_type: VectorElementType,
    dim: usize,
) -> Result<FixedSizeListArray, String> {
    let dim_i32 = i32::try_from(dim).map_err(|_| "vector dim is too large".to_string())?;
    let list = ListVectorRef::downcast(array, list_kind)?;
    match element_type {
        VectorElementType::Float32 => {
            convert_list_values::<Float32Type>(&list, array.data_type(), list_kind, dim, dim_i32)
        }
        VectorElementType::Float64 => {
            convert_list_values::<Float64Type>(&list, array.data_type(), list_kind, dim, dim_i32)
        }
    }
}

fn convert_list_values<P: ArrowPrimitiveType>(
    list: &ListVectorRef<'_>,
    data_type: &DataType,
    list_kind: VectorListKind,
    dim: usize,
    dim_i32: i32,
) -> Result<FixedSizeListArray, String> {
    let values = list
        .values()
        .as_any()
        .downcast_ref::<PrimitiveArray<P>>()
        .ok_or_else(|| format!("vector values are not {}", P::DATA_TYPE))?;
    let field = child_field(data_type, list_kind)?;
    let mut builder =
        FixedSizeListBuilder::with_capacity(PrimitiveBuilder::<P>::new(), dim_i32, list.len())
            .with_field(field);
    for index in 0..list.len() {
        if list.is_null(index) {
            for _ in 0..dim {
                builder.values().append_null();
            }
            builder.append(false);
            continue;
        }
        let len = list.value_length(index);
        if len != dim {
            return Err(format!("vector dim mismatch: expected {dim} got {len}"));
        }
        let start = list.value_offset(index);
        for offset in 0..dim {
            let value_index = start + offset;
            if value_index >= values.len() {
                return Err("vector offsets are out of bounds".to_string());
            }
            if values.is_null(value_index) {
                builder.values().append_null();
            } else {
                builder.values().append_value(values.value(value_index));
            }
        }
        builder.append(true);
    }
    Ok(builder.finish())
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct VectorConversion {
    pub(super) col_idx: usize,
    pub(super) dim: usize,
    pub(super) list_kind: VectorListKind,
    pub(super) element_type: VectorElementType,
}

pub(super) const MAX_VECTOR_DIM_INFERENCE_BATCHES: usize = 4;

pub(super) const fn normalizes_vectors(normalize_vectors: bool, mode: WriteMode) -> bool {
    normalize_vectors && !matches!(mode, WriteMode::Append)
}

pub(super) fn is_variable_list_vector_type(
    dt: &DataType,
) -> Option<(VectorListKind, VectorElementType)> {
    match dt {
        DataType::List(field) => match field.data_type() {
            DataType::Float32 => Some((VectorListKind::List, VectorElementType::Float32)),
            DataType::Float64 => Some((VectorListKind::List, VectorElementType::Float64)),
            _ => None,
        },
        DataType::LargeList(field) => match field.data_type() {
            DataType::Float32 => Some((VectorListKind::LargeList, VectorElementType::Float32)),
            DataType::Float64 => Some((VectorListKind::LargeList, VectorElementType::Float64)),
            _ => None,
        },
        _ => None,
    }
}

pub(super) fn unresolved_vector_error(
    schema: &Schema,
    candidates: &[VectorConversion],
    batches: usize,
    code: ErrorCode,
) -> Option<FfiError> {
    let unresolved: Vec<&str> = candidates
        .iter()
        .filter(|candidate| candidate.dim == 0)
        .map(|candidate| schema.field(candidate.col_idx).name().as_str())
        .collect();
    if unresolved.is_empty() {
        return None;
    }
    let columns = unresolved
        .iter()
        .map(|name| format!("'{name}'"))
        .collect::<Vec<String>>()
        .join(", ");
    Some(FfiError::new(
        code,
        format!(
            "cannot infer the vector dimension of column(s) {columns} from {batches} batches: \
             no non-null value was seen; write normalize_vectors false to keep variable length lists"
        ),
    ))
}

#[allow(
    clippy::cast_sign_loss,
    clippy::cast_possible_truncation,
    reason = "arrow guarantees a ListArray value length is non-negative and fits usize; `as` keeps \
              the shipped dim inference, which only feeds the fixed-size-list conversion below"
)]
pub(super) fn infer_vector_dim_from_array(
    array: &dyn Array,
    list_kind: VectorListKind,
) -> Option<Result<usize, String>> {
    match list_kind {
        VectorListKind::List => {
            let list = array.as_any().downcast_ref::<ListArray>()?;
            for i in 0..list.len() {
                if list.is_null(i) {
                    continue;
                }
                let dim = list.value_length(i) as usize;
                if dim == 0 {
                    return Some(Err("vector dim must be non-zero".to_string()));
                }
                return Some(Ok(dim));
            }
            None
        }
        VectorListKind::LargeList => {
            let list = array.as_any().downcast_ref::<LargeListArray>()?;
            for i in 0..list.len() {
                if list.is_null(i) {
                    continue;
                }
                let dim = list.value_length(i) as usize;
                if dim == 0 {
                    return Some(Err("vector dim must be non-zero".to_string()));
                }
                return Some(Ok(dim));
            }
            None
        }
    }
}

pub(super) fn build_output_schema(
    input_schema: &SchemaRef,
    conversions: &[VectorConversion],
) -> Result<SchemaRef, String> {
    if conversions.is_empty() {
        return Ok(input_schema.clone());
    }
    let mut fields = input_schema.fields().as_ref().to_vec();
    for conv in conversions {
        let idx = conv.col_idx;
        if idx >= fields.len() {
            return Err("vector column index is out of bounds".to_string());
        }
        let original = fields[idx].as_ref();
        let (list_kind, element_type) = is_variable_list_vector_type(original.data_type())
            .ok_or_else(|| "vector column has unexpected data type".to_string())?;
        if list_kind != conv.list_kind || element_type != conv.element_type {
            return Err("vector column has unexpected data type".to_string());
        }
        let child_field = match original.data_type() {
            DataType::List(field) | DataType::LargeList(field) => field.clone(),
            _ => return Err("vector column has unexpected data type".to_string()),
        };
        let dim_i32 = i32::try_from(conv.dim).map_err(|_| "vector dim is too large".to_string())?;
        fields[idx] = Arc::new(Field::new(
            original.name(),
            DataType::FixedSizeList(child_field, dim_i32),
            original.is_nullable(),
        ));
    }
    Ok(Arc::new(Schema::new(fields)))
}

pub(super) fn convert_record_batch(
    input_batch: &RecordBatch,
    output_schema: &SchemaRef,
    conversions: &[VectorConversion],
) -> Result<RecordBatch, String> {
    if conversions.is_empty() {
        return RecordBatch::try_new(output_schema.clone(), input_batch.columns().to_vec())
            .map_err(|e| e.to_string());
    }
    let mut cols = input_batch.columns().to_vec();
    for conv in conversions {
        let arr = cols
            .get(conv.col_idx)
            .ok_or_else(|| "vector column index is out of bounds".to_string())?
            .as_ref();
        validate_list_vector_dim(arr, conv.list_kind, conv.dim)?;
        let fixed =
            convert_list_array_to_fixed_size(arr, conv.list_kind, conv.element_type, conv.dim)?;
        cols[conv.col_idx] = Arc::new(fixed);
    }
    RecordBatch::try_new(output_schema.clone(), cols).map_err(|e| e.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow::array::{make_array, ArrayData};
    use arrow::buffer::Buffer;
    use arrow_array::builder::{Float32Builder, Float64Builder, LargeListBuilder, ListBuilder};
    use arrow_array::{Float32Array, Float64Array};
    use arrow_schema::Field;
    use std::sync::Arc;

    fn list_field(data_type: DataType) -> FieldRef {
        Arc::new(Field::new_list_field(data_type, true))
    }

    fn list_f32(rows: &[Option<&[f32]>]) -> ListArray {
        let mut builder = ListBuilder::new(Float32Builder::new());
        for row in rows {
            match row {
                Some(values) => {
                    for value in *values {
                        builder.values().append_value(*value);
                    }
                    builder.append(true);
                }
                None => builder.append_null(),
            }
        }
        builder.finish()
    }

    fn list_f64(rows: &[Option<&[f64]>]) -> ListArray {
        let mut builder = ListBuilder::new(Float64Builder::new());
        for row in rows {
            match row {
                Some(values) => {
                    for value in *values {
                        builder.values().append_value(*value);
                    }
                    builder.append(true);
                }
                None => builder.append_null(),
            }
        }
        builder.finish()
    }

    fn large_list_f32(rows: &[Option<&[f32]>]) -> LargeListArray {
        let mut builder = LargeListBuilder::new(Float32Builder::new());
        for row in rows {
            match row {
                Some(values) => {
                    for value in *values {
                        builder.values().append_value(*value);
                    }
                    builder.append(true);
                }
                None => builder.append_null(),
            }
        }
        builder.finish()
    }

    fn large_list_f64(rows: &[Option<&[f64]>]) -> LargeListArray {
        let mut builder = LargeListBuilder::new(Float64Builder::new());
        for row in rows {
            match row {
                Some(values) => {
                    for value in *values {
                        builder.values().append_value(*value);
                    }
                    builder.append(true);
                }
                None => builder.append_null(),
            }
        }
        builder.finish()
    }

    fn list_with_offsets(field: FieldRef, offsets: &[i32], values: &ArrayRef) -> ListArray {
        let data = unsafe {
            ArrayData::builder(DataType::List(field))
                .len(offsets.len() - 1)
                .add_buffer(Buffer::from_slice_ref(offsets))
                .add_child_data(values.to_data())
                .build_unchecked()
        };
        make_array(data)
            .as_any()
            .downcast_ref::<ListArray>()
            .unwrap()
            .clone()
    }

    fn large_list_with_offsets(
        field: FieldRef,
        offsets: &[i64],
        values: &ArrayRef,
    ) -> LargeListArray {
        let data = unsafe {
            ArrayData::builder(DataType::LargeList(field))
                .len(offsets.len() - 1)
                .add_buffer(Buffer::from_slice_ref(offsets))
                .add_child_data(values.to_data())
                .build_unchecked()
        };
        make_array(data)
            .as_any()
            .downcast_ref::<LargeListArray>()
            .unwrap()
            .clone()
    }

    fn all_samples(rows: usize) -> [(VectorListKind, VectorElementType, ArrayRef); 4] {
        let f32_rows: Vec<Option<&[f32]>> = vec![Some(&[1.0, 2.0]); rows];
        let f64_rows: Vec<Option<&[f64]>> = vec![Some(&[1.0, 2.0]); rows];
        [
            (
                VectorListKind::List,
                VectorElementType::Float32,
                Arc::new(list_f32(&f32_rows)) as ArrayRef,
            ),
            (
                VectorListKind::List,
                VectorElementType::Float64,
                Arc::new(list_f64(&f64_rows)) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float32,
                Arc::new(large_list_f32(&f32_rows)) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float64,
                Arc::new(large_list_f64(&f64_rows)) as ArrayRef,
            ),
        ]
    }

    #[test]
    fn list_float32_vectors_convert_to_fixed_size() {
        let array = list_f32(&[Some(&[1.0, 2.0]), None, Some(&[3.0, 4.0])]);
        validate_list_vector_dim(&array, VectorListKind::List, 2).unwrap();
        let fixed = convert_list_array_to_fixed_size(
            &array,
            VectorListKind::List,
            VectorElementType::Float32,
            2,
        )
        .unwrap();
        assert_eq!(fixed.len(), 3);
        assert!(fixed.is_null(1));
        let first = fixed
            .value(0)
            .as_any()
            .downcast_ref::<Float32Array>()
            .unwrap()
            .values()
            .to_vec();
        assert_eq!(first, vec![1.0, 2.0]);
    }

    #[test]
    fn list_float64_vectors_convert_to_fixed_size() {
        let array = list_f64(&[Some(&[1.0, 2.0]), None, Some(&[3.0, 4.0])]);
        validate_list_vector_dim(&array, VectorListKind::List, 2).unwrap();
        let fixed = convert_list_array_to_fixed_size(
            &array,
            VectorListKind::List,
            VectorElementType::Float64,
            2,
        )
        .unwrap();
        assert_eq!(fixed.len(), 3);
        assert!(fixed.is_null(1));
        let first = fixed
            .value(0)
            .as_any()
            .downcast_ref::<Float64Array>()
            .unwrap()
            .values()
            .to_vec();
        assert_eq!(first, vec![1.0, 2.0]);
    }

    #[test]
    fn large_list_float32_vectors_convert_to_fixed_size() {
        let array = large_list_f32(&[Some(&[1.0, 2.0]), None, Some(&[3.0, 4.0])]);
        validate_list_vector_dim(&array, VectorListKind::LargeList, 2).unwrap();
        let fixed = convert_list_array_to_fixed_size(
            &array,
            VectorListKind::LargeList,
            VectorElementType::Float32,
            2,
        )
        .unwrap();
        assert_eq!(fixed.len(), 3);
        assert!(fixed.is_null(1));
        let first = fixed
            .value(0)
            .as_any()
            .downcast_ref::<Float32Array>()
            .unwrap()
            .values()
            .to_vec();
        assert_eq!(first, vec![1.0, 2.0]);
    }

    #[test]
    fn large_list_float64_vectors_convert_to_fixed_size() {
        let array = large_list_f64(&[Some(&[1.0, 2.0]), None, Some(&[3.0, 4.0])]);
        validate_list_vector_dim(&array, VectorListKind::LargeList, 2).unwrap();
        let fixed = convert_list_array_to_fixed_size(
            &array,
            VectorListKind::LargeList,
            VectorElementType::Float64,
            2,
        )
        .unwrap();
        assert_eq!(fixed.len(), 3);
        assert!(fixed.is_null(1));
        let first = fixed
            .value(0)
            .as_any()
            .downcast_ref::<Float64Array>()
            .unwrap()
            .values()
            .to_vec();
        assert_eq!(first, vec![1.0, 2.0]);
    }

    #[test]
    fn a_dimension_mismatch_is_reported_for_every_list_kind_and_element_type() {
        for (list_kind, element_type, array) in all_samples(1) {
            assert_eq!(
                validate_list_vector_dim(array.as_ref(), list_kind, 3).unwrap_err(),
                "vector dim mismatch: expected 3 got 2"
            );
            assert_eq!(
                convert_list_array_to_fixed_size(array.as_ref(), list_kind, element_type, 3)
                    .unwrap_err(),
                "vector dim mismatch: expected 3 got 2"
            );
        }
    }

    #[test]
    fn null_rows_are_kept_for_every_list_kind_and_element_type() {
        let null_f32: [Option<&[f32]>; 2] = [Some(&[1.0, 2.0]), None];
        let null_f64: [Option<&[f64]>; 2] = [Some(&[1.0, 2.0]), None];
        let samples = [
            (
                VectorListKind::List,
                VectorElementType::Float32,
                Arc::new(list_f32(&null_f32)) as ArrayRef,
            ),
            (
                VectorListKind::List,
                VectorElementType::Float64,
                Arc::new(list_f64(&null_f64)) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float32,
                Arc::new(large_list_f32(&null_f32)) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float64,
                Arc::new(large_list_f64(&null_f64)) as ArrayRef,
            ),
        ];
        for (list_kind, element_type, array) in samples {
            validate_list_vector_dim(array.as_ref(), list_kind, 2).unwrap();
            let fixed =
                convert_list_array_to_fixed_size(array.as_ref(), list_kind, element_type, 2)
                    .unwrap();
            assert_eq!(fixed.len(), 2);
            assert!(!fixed.is_null(0));
            assert!(fixed.is_null(1));
            assert_eq!(fixed.value(0).len(), 2);
        }
    }

    #[test]
    fn out_of_bounds_offsets_are_reported_for_every_list_kind_and_element_type() {
        let samples = [
            (
                VectorListKind::List,
                VectorElementType::Float32,
                Arc::new(list_with_offsets(
                    list_field(DataType::Float32),
                    &[0, 2],
                    &(Arc::new(Float32Array::from(vec![1.0f32])) as ArrayRef),
                )) as ArrayRef,
            ),
            (
                VectorListKind::List,
                VectorElementType::Float64,
                Arc::new(list_with_offsets(
                    list_field(DataType::Float64),
                    &[0, 2],
                    &(Arc::new(Float64Array::from(vec![1.0f64])) as ArrayRef),
                )) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float32,
                Arc::new(large_list_with_offsets(
                    list_field(DataType::Float32),
                    &[0, 2],
                    &(Arc::new(Float32Array::from(vec![1.0f32])) as ArrayRef),
                )) as ArrayRef,
            ),
            (
                VectorListKind::LargeList,
                VectorElementType::Float64,
                Arc::new(large_list_with_offsets(
                    list_field(DataType::Float64),
                    &[0, 2],
                    &(Arc::new(Float64Array::from(vec![1.0f64])) as ArrayRef),
                )) as ArrayRef,
            ),
        ];
        for (list_kind, element_type, array) in samples {
            assert_eq!(
                convert_list_array_to_fixed_size(array.as_ref(), list_kind, element_type, 2)
                    .unwrap_err(),
                "vector offsets are out of bounds"
            );
        }
    }
}
