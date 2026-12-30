use std::collections::VecDeque;
use std::ffi::c_char;
use std::sync::Arc;

use arrow::array::RecordBatch;
use arrow::datatypes::{Field, Schema as ArrowSchema, SchemaRef};
use datafusion::common::DataFusionError;
use datafusion::logical_expr::{Expr, Operator};
use datafusion::physical_plan::stream::RecordBatchStreamAdapter;
use datafusion::physical_plan::SendableRecordBatchStream;
use datafusion::scalar::ScalarValue;
use futures::StreamExt;
use lance::dataset::mem_wal::scanner::InMemoryMemTableRef;
use lance::dataset::mem_wal::util::sstable_uri;
use lance::dataset::mem_wal::{DatasetMemWalExt, MemTableScanner};
use lance::deps::datafusion;
use lance::Dataset;
use lance_core::datatypes::parse_field_path;
use lance_core::is_system_column;
use lance_index::mem_wal::MemWalIndexDetails;

use crate::error::ErrorCode;

use super::mem_wal_replay::{
    load_state, load_state_with_visibility, open_generation, primary_key_columns,
    MemWalReadSnapshot,
};
use super::scan::DatasetScanOptions;
use super::types::{DatasetHandle, MemWalVisibility, StreamHandle};
use super::util::{
    block_on_result, optional_cstr_array, parse_optional_filter_ir, scan_window, FfiError,
    FfiResult,
};

const ENTRY: &str = "lance_create_dataset_stream_ir";

fn batch_stream(batch: RecordBatch) -> SendableRecordBatchStream {
    let schema = batch.schema();
    let stream = futures::stream::once(async move { Ok::<_, DataFusionError>(batch) });
    Box::pin(RecordBatchStreamAdapter::new(schema, stream))
}

fn extract_pk_equality_value(filter: Option<&Expr>, pk: &str) -> Option<ScalarValue> {
    let Expr::BinaryExpr(binary) = filter? else {
        return None;
    };
    if binary.op == Operator::And {
        return extract_pk_equality_value(Some(binary.left.as_ref()), pk)
            .or_else(|| extract_pk_equality_value(Some(binary.right.as_ref()), pk));
    }
    if binary.op != Operator::Eq {
        return None;
    }
    let literal = match (binary.left.as_ref(), binary.right.as_ref()) {
        (Expr::Column(column), Expr::Literal(value, _)) if column.name == pk => value,
        (Expr::Literal(value, _), Expr::Column(column)) if column.name == pk => value,
        _ => return None,
    };
    Some(literal.clone())
}

fn resolve_target_shard(
    dataset: &Dataset,
    details: &MemWalIndexDetails,
    pk_columns: &[String],
    filter: Option<&Expr>,
) -> Option<String> {
    if pk_columns.len() != 1 || details.sharding_specs.len() != 1 {
        return None;
    }
    let value = extract_pk_equality_value(filter, &pk_columns[0])?;
    let spec = details.sharding_specs.first()?;
    let columns = super::mem_wal_sharding::resolve_sharding_columns(
        spec,
        dataset.schema(),
        ErrorCode::DatasetScan,
        "mem_wal point lookup",
    )
    .ok()?;
    if columns.is_empty()
        || columns.len() != spec.fields.len()
        || columns.iter().any(|column| column != &pk_columns[0])
    {
        return None;
    }
    let arrow_schema = ArrowSchema::from(dataset.schema());
    let field_type = arrow_schema
        .field_with_name(&pk_columns[0])
        .ok()?
        .data_type()
        .clone();
    let value = if value.data_type() == field_type {
        value
    } else {
        value.cast_to(&field_type).ok()?
    };
    let fields = columns
        .iter()
        .map(|column| Field::new(column, field_type.clone(), true))
        .collect::<Vec<_>>();
    let arrays = columns
        .iter()
        .map(|_| value.to_array_of_size(1))
        .collect::<Result<Vec<_>, _>>()
        .ok()?;
    let batch = RecordBatch::try_new(Arc::new(ArrowSchema::new(fields)), arrays).ok()?;
    super::mem_wal::mem_wal_writer::shard_id_for_batch(
        &batch,
        dataset.schema(),
        spec,
        &details.dir_id,
        ErrorCode::DatasetScan,
        "mem_wal point lookup",
    )
    .ok()
}

type ScanInput = ((*const *const c_char, usize), (*const u8, usize));

pub async fn create_exec_stream(
    dataset: Arc<Dataset>,
    projection: &[String],
    filter: Option<Expr>,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<Option<SendableRecordBatchStream>> {
    let Some(details) = dataset.mem_wal_index_details().await.map_err(|err| {
        FfiError::new(
            ErrorCode::Exec,
            format!("exec stream: mem_wal index details: {err}"),
        )
    })?
    else {
        return Ok(None);
    };
    let state = if visibility.is_some() {
        load_state_with_visibility(dataset.as_ref(), &details, visibility).await
    } else {
        load_state(dataset.as_ref(), &details).await
    }
    .map_err(|err| {
        FfiError::new(
            ErrorCode::Exec,
            format!("exec stream: mem_wal manifests: {err}"),
        )
    })?;
    if !state.has_fresh_sources() {
        return Ok(None);
    }
    validate_projection(projection, "lance_exec")?;
    let pk_columns = primary_key_columns(&dataset);
    let stream = if pk_columns.is_empty() {
        no_pk_stream(dataset, &state, projection, filter, None, 0)
            .await
            .map_err(|err| FfiError::new(ErrorCode::Exec, format!("exec stream: {err}")))?
    } else {
        let mut scanner = state.scanner(dataset, pk_columns);
        if !projection.is_empty() {
            scanner = scanner.project(projection).map_err(|err| {
                FfiError::new(ErrorCode::Exec, format!("exec stream project: {err}"))
            })?;
        }
        if let Some(filter) = filter {
            scanner = scanner.filter_expr(filter);
        }
        scanner
            .try_into_stream()
            .await
            .map_err(|err| FfiError::new(ErrorCode::Exec, format!("exec stream create: {err}")))?
    };
    Ok(Some(project_stream(stream, projection)?))
}

pub(super) fn try_create_stream(
    handle: &DatasetHandle,
    input: ScanInput,
    options: &DatasetScanOptions,
) -> FfiResult<Option<StreamHandle>> {
    let ((columns, columns_len), (filter_ir, filter_ir_len)) = input;
    let dataset = handle.dataset_arc();
    let filter = unsafe {
        parse_optional_filter_ir(
            filter_ir,
            filter_ir_len,
            ErrorCode::DatasetScan,
            "filter_ir",
        )
    }
    .map_err(|err| err.into_outer(ErrorCode::DatasetScan, ENTRY))?;
    let Some(details) = block_on_result(
        dataset.mem_wal_index_details(),
        ErrorCode::StreamCreate,
        "stream create: mem_wal",
    )?
    else {
        return Ok(None);
    };
    let pk_columns = primary_key_columns(&dataset);
    let target_shard = if handle.mem_wal_visibility.is_some() {
        resolve_target_shard(dataset.as_ref(), &details, &pk_columns, filter.as_ref())
    } else {
        None
    };

    let state = if handle.mem_wal_visibility.is_some() {
        block_on_result(
            load_state_with_visibility(
                dataset.as_ref(),
                &details,
                handle.mem_wal_visibility.clone(),
            ),
            ErrorCode::StreamCreate,
            "stream create: mem_wal manifests",
        )?
    } else {
        block_on_result(
            load_state(dataset.as_ref(), &details),
            ErrorCode::StreamCreate,
            "stream create: mem_wal manifests",
        )?
    };
    if !state.has_fresh_sources() {
        return Ok(None);
    }

    let projection = unsafe { optional_cstr_array(columns, columns_len, "columns")? };
    validate_projection(&projection, ENTRY)?;
    let (limit_opt, offset) = scan_window(options.limit, options.offset, ErrorCode::DatasetScan)?;
    let stream = if pk_columns.is_empty() {
        let limit = limit_opt
            .map(|value| {
                usize::try_from(value).map_err(|err| {
                    FfiError::new(ErrorCode::DatasetScan, format!("invalid limit: {err}"))
                })
            })
            .transpose()?;
        let offset = usize::try_from(offset).map_err(|err| {
            FfiError::new(ErrorCode::DatasetScan, format!("invalid offset: {err}"))
        })?;
        block_on_result(
            no_pk_stream(dataset, &state, &projection, filter, limit, offset),
            ErrorCode::StreamCreate,
            "stream create",
        )?
    } else {
        let mut scanner = state.scanner_for_shard(dataset, pk_columns, target_shard.as_deref());
        if !projection.is_empty() {
            scanner = scanner.project(&projection).map_err(|err| {
                FfiError::new(ErrorCode::DatasetScan, format!("{ENTRY}: project: {err}"))
            })?;
        }
        if let Some(filter) = filter {
            scanner = scanner.filter_expr(filter);
        }
        if limit_opt.is_some() || offset != 0 {
            let offset = (offset != 0).then_some(offset);
            scanner = scanner.limit(limit_opt, offset).map_err(|err| {
                FfiError::new(ErrorCode::DatasetScan, format!("dataset scan limit: {err}"))
            })?;
        }
        if target_shard.is_some() {
            let batch = block_on_result(
                scanner.try_into_batch(),
                ErrorCode::StreamCreate,
                "stream create",
            )?;
            batch_stream(batch)
        } else {
            block_on_result(
                scanner.try_into_stream(),
                ErrorCode::StreamCreate,
                "stream create",
            )?
        }
    };
    let stream = project_stream(stream, &projection)?;
    let stream = crate::datafusion_stream::DataFusionStream::try_new(stream)
        .map_err(|err| FfiError::new(ErrorCode::StreamCreate, format!("stream create: {err}")))?;
    Ok(Some(StreamHandle::DataFusion(stream)))
}

#[cfg(test)]
pub(super) fn scan_mem_wal_data(
    dataset: Arc<Dataset>,
    columns: Option<&[String]>,
    filter_expr: Option<Expr>,
    limit: Option<i64>,
    offset: Option<i64>,
) -> FfiResult<RecordBatch> {
    scan_mem_wal_data_with_visibility(dataset, columns, filter_expr, limit, offset, None)
}

pub(super) fn scan_mem_wal_data_with_visibility(
    dataset: Arc<Dataset>,
    columns: Option<&[String]>,
    filter_expr: Option<Expr>,
    limit: Option<i64>,
    offset: Option<i64>,
    visibility: Option<Arc<MemWalVisibility>>,
) -> FfiResult<RecordBatch> {
    let Some(details) = block_on_result(
        dataset.mem_wal_index_details(),
        ErrorCode::DatasetScan,
        "mem_wal scan",
    )?
    else {
        return Err(FfiError::new(
            ErrorCode::DatasetScan,
            "mem_wal scan: MemWAL is not enabled on this dataset",
        ));
    };
    let projection = columns.unwrap_or(&[]);
    validate_projection(projection, "mem_wal scan")?;
    let pk_columns = primary_key_columns(&dataset);
    let target_shard = if visibility.is_some() {
        resolve_target_shard(
            dataset.as_ref(),
            &details,
            &pk_columns,
            filter_expr.as_ref(),
        )
    } else {
        None
    };
    let state = if visibility.is_some() {
        block_on_result(
            load_state_with_visibility(dataset.as_ref(), &details, visibility),
            ErrorCode::DatasetScan,
            "mem_wal scan manifests",
        )?
    } else {
        block_on_result(
            load_state(dataset.as_ref(), &details),
            ErrorCode::DatasetScan,
            "mem_wal scan manifests",
        )?
    };
    let (limit_opt, offset) = scan_window(
        limit.unwrap_or(-1),
        offset.unwrap_or(0),
        ErrorCode::DatasetScan,
    )?;
    if pk_columns.is_empty() {
        let limit = limit_opt
            .map(|value| {
                usize::try_from(value).map_err(|err| {
                    FfiError::new(ErrorCode::DatasetScan, format!("invalid limit: {err}"))
                })
            })
            .transpose()?;
        let offset = usize::try_from(offset).map_err(|err| {
            FfiError::new(ErrorCode::DatasetScan, format!("invalid offset: {err}"))
        })?;
        let stream = block_on_result(
            no_pk_stream(dataset, &state, projection, filter_expr, limit, offset),
            ErrorCode::DatasetScan,
            "mem_wal scan",
        )?;
        return block_on_result(
            collect_stream(stream),
            ErrorCode::DatasetScan,
            "mem_wal scan",
        );
    }
    let mut scanner = state.scanner_for_shard(dataset, pk_columns, target_shard.as_deref());
    if !projection.is_empty() {
        scanner = scanner.project(projection).map_err(|err| {
            FfiError::new(
                ErrorCode::DatasetScan,
                format!("mem_wal scan: project: {err}"),
            )
        })?;
    }
    if let Some(filter_expr) = filter_expr {
        scanner = scanner.filter_expr(filter_expr);
    }
    if limit_opt.is_some() || offset != 0 {
        let offset = (offset != 0).then_some(offset);
        scanner = scanner.limit(limit_opt, offset).map_err(|err| {
            FfiError::new(ErrorCode::DatasetScan, format!("mem_wal scan limit: {err}"))
        })?;
    }
    let batch = block_on_result(
        scanner.try_into_batch(),
        ErrorCode::DatasetScan,
        "mem_wal scan",
    )?;
    if !projection.is_empty() {
        let width = projection_width(projection)?;
        if width < batch.num_columns() {
            let indices: Vec<usize> = (0..width).collect();
            return batch.project(&indices).map_err(|err| {
                FfiError::new(
                    ErrorCode::DatasetScan,
                    format!("mem_wal scan project: {err}"),
                )
            });
        }
    }
    Ok(batch)
}

async fn no_pk_stream(
    dataset: Arc<Dataset>,
    state: &MemWalReadSnapshot,
    projection: &[String],
    filter: Option<Expr>,
    limit: Option<usize>,
    offset: usize,
) -> Result<SendableRecordBatchStream, String> {
    let target_projection: Vec<String> = if projection.is_empty() {
        dataset
            .schema()
            .fields
            .iter()
            .map(|field| field.name.clone())
            .collect()
    } else {
        projection.to_vec()
    };
    let base_stream = source_stream(dataset.as_ref(), &target_projection, filter.as_ref()).await?;
    let target_schema = base_stream.schema();
    let mut streams = vec![base_stream];
    for snapshot in &state.snapshots {
        for sstable in &snapshot.sstables {
            let uri = sstable_uri(
                dataset.uri(),
                &state.dir_id,
                &snapshot.shard_id,
                &sstable.path,
            );
            let generation = open_generation(dataset.as_ref(), &uri)
                .await
                .map_err(|err| format!("open generation '{uri}': {err}"))?;
            let stream = source_stream(&generation, &target_projection, filter.as_ref()).await?;
            streams.push(relabel_stream(stream, target_schema.clone()));
        }
    }
    let mut shards: Vec<_> = state.in_memory.iter().collect();
    shards.sort_by_key(|(shard_id, _)| **shard_id);
    for (_, memtables) in shards {
        for memtable in std::iter::once(&memtables.active).chain(memtables.frozen.iter()) {
            let stream = memtable_stream(memtable, &target_projection, filter.as_ref()).await?;
            streams.push(relabel_stream(stream, target_schema.clone()));
        }
    }
    Ok(combine_streams(streams, target_schema, offset, limit))
}

async fn memtable_stream(
    memtable: &InMemoryMemTableRef,
    projection: &[String],
    filter: Option<&Expr>,
) -> Result<SendableRecordBatchStream, String> {
    let mut scanner = MemTableScanner::new(
        memtable.batch_store.clone(),
        memtable.index_store.clone(),
        memtable.schema.clone(),
    );
    if !projection.is_empty() {
        scanner
            .project(projection)
            .map_err(|err| format!("memtable project: {err}"))?;
    }
    if let Some(filter) = filter {
        scanner.filter_expr(filter.clone());
    }
    scanner
        .try_into_stream()
        .await
        .map_err(|err| format!("memtable stream create: {err}"))
}

async fn source_stream(
    source: &Dataset,
    projection: &[String],
    filter: Option<&Expr>,
) -> Result<SendableRecordBatchStream, String> {
    let mut scanner = source.scan();
    if !projection.is_empty() {
        scanner
            .project(projection)
            .map_err(|err| format!("project: {err}"))?;
    }
    if let Some(filter) = filter {
        scanner.filter_expr(filter.clone());
    }
    scanner.scan_in_order(false);
    let stream: SendableRecordBatchStream = scanner
        .try_into_stream()
        .await
        .map_err(|err| format!("stream create: {err}"))?
        .into();
    Ok(stream)
}

fn relabel_stream(
    stream: SendableRecordBatchStream,
    schema: SchemaRef,
) -> SendableRecordBatchStream {
    let batch_schema = schema.clone();
    let relabeled = stream
        .map(move |batch| {
            batch.and_then(|batch| {
                RecordBatch::try_new(batch_schema.clone(), batch.columns().to_vec())
                    .map_err(|err| DataFusionError::Execution(err.to_string()))
            })
        })
        .boxed();
    Box::pin(RecordBatchStreamAdapter::new(schema, relabeled))
}

fn combine_streams(
    streams: Vec<SendableRecordBatchStream>,
    schema: SchemaRef,
    offset: usize,
    limit: Option<usize>,
) -> SendableRecordBatchStream {
    let combined = futures::stream::unfold(
        (VecDeque::from(streams), offset, limit),
        |(mut streams, mut offset, mut limit)| async move {
            loop {
                if limit == Some(0) {
                    return None;
                }
                let next = {
                    let stream = streams.front_mut()?;
                    stream.next().await
                };
                match next {
                    None => {
                        streams.pop_front();
                    }
                    Some(Err(err)) => return Some((Err(err), (streams, offset, limit))),
                    Some(Ok(batch)) => {
                        let rows = batch.num_rows();
                        if offset >= rows {
                            offset -= rows;
                            continue;
                        }
                        let batch = batch.slice(offset, rows - offset);
                        offset = 0;
                        let batch = match limit {
                            Some(remaining) if batch.num_rows() > remaining => {
                                limit = Some(0);
                                batch.slice(0, remaining)
                            }
                            Some(remaining) => {
                                limit = Some(remaining - batch.num_rows());
                                batch
                            }
                            None => batch,
                        };
                        return Some((Ok(batch), (streams, offset, limit)));
                    }
                }
            }
        },
    );
    Box::pin(RecordBatchStreamAdapter::new(schema, combined))
}

async fn collect_stream(mut stream: SendableRecordBatchStream) -> Result<RecordBatch, String> {
    let schema = stream.schema();
    let mut batches = Vec::new();
    while let Some(batch) = stream.next().await {
        batches.push(batch.map_err(|err| err.to_string())?);
    }
    if batches.is_empty() {
        return Ok(RecordBatch::new_empty(schema));
    }
    arrow_select::concat::concat_batches(&schema, &batches).map_err(|err| err.to_string())
}

fn validate_projection(projection: &[String], entry: &str) -> FfiResult<()> {
    if let Some(column) = projection
        .iter()
        .find(|column| is_system_column(column.as_str()))
    {
        return Err(FfiError::new(
            ErrorCode::DatasetScan,
            format!(
                "{entry}: projection of system column '{column}' is not supported on MemWAL tables"
            ),
        ));
    }
    Ok(())
}

fn project_stream(
    stream: SendableRecordBatchStream,
    projection: &[String],
) -> FfiResult<SendableRecordBatchStream> {
    if projection.is_empty() {
        return Ok(stream);
    }
    let width = projection_width(projection)?;
    let input_schema = stream.schema();
    if input_schema.fields().len() == width {
        return Ok(stream);
    }
    let indices: Vec<usize> = (0..width).collect();
    let output_schema = Arc::new(input_schema.project(&indices).map_err(|err| {
        FfiError::new(
            ErrorCode::StreamCreate,
            format!("stream create: project schema: {err}"),
        )
    })?);
    let projected = stream
        .map(move |batch| {
            batch.and_then(|batch| {
                batch
                    .project(&indices)
                    .map_err(|err| DataFusionError::Execution(err.to_string()))
            })
        })
        .boxed();
    Ok(Box::pin(RecordBatchStreamAdapter::new(
        output_schema,
        projected,
    )))
}

fn projection_width(projection: &[String]) -> FfiResult<usize> {
    let mut top_levels: Vec<String> = Vec::new();
    for column in projection {
        let path = parse_field_path(column).map_err(|err| {
            FfiError::new(ErrorCode::DatasetScan, format!("{ENTRY}: project: {err}"))
        })?;
        let top = path.into_iter().next().ok_or_else(|| {
            FfiError::new(
                ErrorCode::DatasetScan,
                format!("{ENTRY}: project: empty column path '{column}'"),
            )
        })?;
        if !top_levels.contains(&top) {
            top_levels.push(top);
        }
    }
    Ok(top_levels.len())
}

#[cfg(test)]
#[path = "mem_wal_read_tests.rs"]
mod tests;
