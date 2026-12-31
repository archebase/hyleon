use lance_core::datatypes::Schema as LanceSchema;
use lance_index::mem_wal::{MemWalIndexDetails, ShardingSpec};

use crate::error::ErrorCode;

use super::util::{FfiError, FfiResult};

pub(super) fn resolve_sharding_spec(
    details: &MemWalIndexDetails,
    code: ErrorCode,
    what: &str,
) -> FfiResult<ShardingSpec> {
    match details.sharding_specs.as_slice() {
        [spec] => Ok(spec.clone()),
        [] => Err(FfiError::new(
            code,
            format!(
                "{what}: manual sharding has no sharding spec and cannot be routed by a writer handle"
            ),
        )),
        specs => Err(FfiError::new(
            code,
            format!(
                "{what}: at most one sharding spec is supported, found {}",
                specs.len()
            ),
        )),
    }
}

pub(super) fn resolve_sharding_columns(
    spec: &ShardingSpec,
    lance_schema: &LanceSchema,
    code: ErrorCode,
    what: &str,
) -> FfiResult<Vec<String>> {
    let mut columns = Vec::new();
    for field in &spec.fields {
        if let Some(column) = field
            .parameters
            .get("column")
            .filter(|column| !column.trim().is_empty())
        {
            columns.push(column.clone());
            continue;
        }
        if let Some(source_id) = field.source_ids.first() {
            let source = lance_schema
                .fields_pre_order()
                .find(|candidate| candidate.id == *source_id)
                .map(|candidate| candidate.name.clone())
                .ok_or_else(|| {
                    FfiError::new(
                        code,
                        format!(
                            "{what}: sharding field '{}' source id {source_id} not found in schema",
                            field.field_id
                        ),
                    )
                })?;
            columns.push(source);
            continue;
        }
        if field.transform.as_deref() != Some("unsharded") {
            return Err(FfiError::new(
                code,
                format!(
                    "{what}: sharding field '{}' has no source column",
                    field.field_id
                ),
            ));
        }
    }
    Ok(columns)
}
