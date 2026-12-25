use std::ffi::c_void;
use std::sync::Arc;

use arrow::array::{Array, RecordBatch, StructArray};
use arrow::ffi::{FFI_ArrowArray, FFI_ArrowSchema};

use crate::error::ErrorCode;

use super::outcome;
use super::types::SchemaHandle;
use super::util::{
    batch_handle, release_handle, schema_handle, schema_to_ffi_arrow_schema, write_out, FfiError,
    FfiResult, NullOut,
};

#[no_mangle]
pub unsafe extern "C" fn lance_free_schema(schema: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<SchemaHandle>(schema);
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_schema_to_arrow(
    schema: *mut c_void,
    out_schema: *mut FFI_ArrowSchema,
) -> i32 {
    ffi_guard!({ outcome::finished(schema_to_arrow_inner(schema, out_schema).map(|()| 0)) })
}

fn schema_to_arrow_inner(schema: *mut c_void, out_schema: *mut FFI_ArrowSchema) -> FfiResult<()> {
    outcome::require_out::<FFI_ArrowSchema>(out_schema, "out_schema")?;
    let schema = unsafe { schema_handle(schema)? };
    let ffi_schema = schema_to_ffi_arrow_schema(schema)?;
    write_out(out_schema, ffi_schema, "out_schema", NullOut::Rejects)
}

#[no_mangle]
pub unsafe extern "C" fn lance_free_batch(batch: *mut c_void) {
    ffi_guard!({
        unsafe {
            release_handle::<RecordBatch>(batch);
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lance_batch_to_arrow(
    batch: *mut c_void,
    out_array: *mut FFI_ArrowArray,
    out_schema: *mut FFI_ArrowSchema,
) -> i32 {
    ffi_guard!({
        outcome::finished(batch_to_arrow_inner(batch, out_array, out_schema).map(|()| 0))
    })
}

fn batch_to_arrow_inner(
    batch: *mut c_void,
    out_array: *mut FFI_ArrowArray,
    out_schema: *mut FFI_ArrowSchema,
) -> FfiResult<()> {
    if out_array.is_null() || out_schema.is_null() {
        return Err(FfiError::new(
            ErrorCode::InvalidArgument,
            "out_array/out_schema is null",
        ));
    }
    outcome::require_out::<FFI_ArrowArray>(out_array, "out_array")?;
    outcome::require_out::<FFI_ArrowSchema>(out_schema, "out_schema")?;
    let batch = unsafe { batch_handle(batch)? };

    let struct_array: Arc<dyn Array> = Arc::new(StructArray::from(batch.clone()));
    let data = struct_array.to_data();
    let array = FFI_ArrowArray::new(&data);
    let schema = FFI_ArrowSchema::try_from(data.data_type())
        .map_err(|err| FfiError::new(ErrorCode::BatchExport, format!("batch export: {err}")))?;

    write_out(out_array, array, "out_array", NullOut::Rejects)?;
    write_out(out_schema, schema, "out_schema", NullOut::Rejects)
}

#[cfg(test)]
mod tests {
    use std::ffi::c_void;
    use std::sync::Arc;

    use arrow::array::{
        make_array, Array, Float32Array, Int32Array, RecordBatch, StringArray, StructArray,
    };
    use arrow::datatypes::{DataType, Field, Schema};
    use arrow::ffi::{from_ffi, FFI_ArrowArray, FFI_ArrowSchema};

    use crate::constants::DISTANCE_COLUMN;

    use super::lance_batch_to_arrow;

    fn export(batch: &RecordBatch) -> arrow::array::ArrayData {
        let mut array = FFI_ArrowArray::empty();
        let mut schema = FFI_ArrowSchema::empty();
        let status = unsafe {
            lance_batch_to_arrow(
                std::ptr::from_ref::<RecordBatch>(batch) as *mut c_void,
                &raw mut array,
                &raw mut schema,
            )
        };
        assert_eq!(status, 0);
        unsafe { from_ffi(array, &schema) }
            .expect("exported array must round-trip through the C data interface")
    }

    #[allow(
        clippy::float_cmp,
        reason = "these assert exact round-trip equality of exported Arrow values; a tolerance \
                  would weaken the test and hide a lossy export"
    )]
    fn assert_column_equal(exported: &dyn Array, original: &dyn Array) {
        assert_eq!(exported.data_type(), original.data_type());
        assert_eq!(exported.len(), original.len());
        for row in 0..original.len() {
            assert_eq!(
                exported.is_null(row),
                original.is_null(row),
                "nullability mismatch at row {row}"
            );
        }
        for row in 0..original.len() {
            if original.is_null(row) {
                continue;
            }
            match original.data_type() {
                DataType::Float32 => {
                    let exported = exported.as_any().downcast_ref::<Float32Array>().unwrap();
                    let original = original.as_any().downcast_ref::<Float32Array>().unwrap();
                    assert_eq!(
                        exported.value(row),
                        original.value(row),
                        "value mismatch at row {row}"
                    );
                }
                DataType::Int32 => {
                    let exported = exported.as_any().downcast_ref::<Int32Array>().unwrap();
                    let original = original.as_any().downcast_ref::<Int32Array>().unwrap();
                    assert_eq!(
                        exported.value(row),
                        original.value(row),
                        "value mismatch at row {row}"
                    );
                }
                DataType::Utf8 => {
                    let exported = exported.as_any().downcast_ref::<StringArray>().unwrap();
                    let original = original.as_any().downcast_ref::<StringArray>().unwrap();
                    assert_eq!(
                        exported.value(row),
                        original.value(row),
                        "value mismatch at row {row}"
                    );
                }
                other => panic!("unexpected column type in test batch: {other}"),
            }
        }
    }

    fn assert_export_preserves_batch(batch: &RecordBatch) {
        let exported = export(batch);
        let expected = StructArray::from(batch.clone()).to_data();
        assert_eq!(exported.data_type(), expected.data_type());
        assert_eq!(exported.len(), expected.len());
        assert_eq!(exported.null_count(), expected.null_count());
        assert_eq!(exported.child_data().len(), batch.num_columns());
        for (index, original) in batch.columns().iter().enumerate() {
            let exported_column = make_array(exported.child_data()[index].clone());
            assert_column_equal(exported_column.as_ref(), original.as_ref());
        }
    }

    #[allow(
        clippy::cast_possible_truncation,
        clippy::cast_possible_wrap,
        reason = "test fixture: the synthetic batches have a handful of rows, far below i32::MAX"
    )]
    fn batch_with_distance(distance: Float32Array) -> RecordBatch {
        let rows = distance.len();
        let row_id: Int32Array = (0..rows as i32).collect();
        let label = StringArray::from_iter_values((0..rows).map(|row| format!("label-{row}")));
        let schema = Arc::new(Schema::new(vec![
            Field::new("row_id", DataType::Int32, false),
            Field::new(DISTANCE_COLUMN, DataType::Float32, true),
            Field::new("label", DataType::Utf8, true),
        ]));
        RecordBatch::try_new(
            schema,
            vec![
                Arc::new(row_id) as Arc<dyn Array>,
                Arc::new(distance) as Arc<dyn Array>,
                Arc::new(label) as Arc<dyn Array>,
            ],
        )
        .unwrap()
    }

    fn exported_distance(batch: &RecordBatch) -> Float32Array {
        let exported = export(batch);
        let column = make_array(exported.child_data()[1].clone());
        column
            .as_any()
            .downcast_ref::<Float32Array>()
            .unwrap()
            .clone()
    }

    #[test]
    #[allow(
        clippy::float_cmp,
        reason = "these assert exact round-trip equality of exported Arrow values; a tolerance \
                  would weaken the test and hide a lossy export"
    )]
    fn export_preserves_distance_values() {
        let batch = batch_with_distance(Float32Array::from(vec![0.25_f32, 1.5, 3.75]));
        assert_export_preserves_batch(&batch);
        let distance = exported_distance(&batch);
        assert_eq!(distance.null_count(), 0);
        assert_eq!(distance.len(), 3);
        assert_eq!(distance.value(0), 0.25);
        assert_eq!(distance.value(1), 1.5);
        assert_eq!(distance.value(2), 3.75);
    }

    #[test]
    #[allow(
        clippy::float_cmp,
        reason = "these assert exact round-trip equality of exported Arrow values; a tolerance \
                  would weaken the test and hide a lossy export"
    )]
    fn export_preserves_distance_nulls() {
        let source = Float32Array::from(vec![Some(1.0_f32), None, Some(4.0), None]);
        let batch = batch_with_distance(source);
        assert_export_preserves_batch(&batch);
        let distance = exported_distance(&batch);
        assert_eq!(distance.null_count(), 2);
        assert!(!distance.is_null(0));
        assert!(distance.is_null(1));
        assert!(!distance.is_null(2));
        assert!(distance.is_null(3));
        assert_eq!(distance.value(0), 1.0);
        assert_eq!(distance.value(2), 4.0);
    }

    #[test]
    fn export_preserves_batches_without_distance_column() {
        let schema = Arc::new(Schema::new(vec![
            Field::new("row_id", DataType::Int32, false),
            Field::new("label", DataType::Utf8, true),
        ]));
        let row_id = Int32Array::from(vec![7, 8]);
        let label = StringArray::from(vec![Some("x"), None]);
        let batch = RecordBatch::try_new(
            schema,
            vec![
                Arc::new(row_id) as Arc<dyn Array>,
                Arc::new(label) as Arc<dyn Array>,
            ],
        )
        .unwrap();
        assert_export_preserves_batch(&batch);
        match export(&batch).data_type() {
            DataType::Struct(fields) => {
                assert_eq!(fields.len(), 2);
                assert!(fields
                    .iter()
                    .all(|field| field.name().as_str() != DISTANCE_COLUMN));
            }
            other => panic!("unexpected exported type in test batch: {other}"),
        }
    }
}
