use std::ffi::c_void;
use std::fmt;
use std::future::Future;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};

use arrow::array::RecordBatch;
use arrow::datatypes::{Field, Schema};
use datafusion::catalog::TableProvider;
use datafusion::common::{DataFusionError, Result as DFResult};
use datafusion::dataframe::DataFrame;
use datafusion::logical_expr::Expr;
use datafusion::physical_plan::stream::{RecordBatchReceiverStream, RecordBatchStreamAdapter};
use datafusion::physical_plan::streaming::{PartitionStream, StreamingTableExec};
use datafusion::physical_plan::SendableRecordBatchStream;
use datafusion::prelude::{SessionConfig, SessionContext};
use futures::channel::{mpsc, oneshot};
use futures::future::{BoxFuture, Shared};
use futures::FutureExt;
use futures::StreamExt;
use lance::dataset::mem_wal::DatasetMemWalExt;
use lance::deps::datafusion;
use tokio::task::JoinHandle;

use crate::error::ErrorCode;
use crate::exec_ir::{agg_ir_to_df_expr, output_type_to_arrow, parse_exec_ir_v1};
use crate::runtime;

use super::output::to_c_handle;
use super::types::{DatasetHandle, MemWalVisibility, SchemaHandle, StreamHandle};
use super::util::{dataset_handle, runtime_failure_for, slice_from_ptr, FfiError, FfiResult};

type PartitionSender = mpsc::Sender<RecordBatch>;
type PartitionReceiver = mpsc::Receiver<RecordBatch>;
type SharedInit = Shared<BoxFuture<'static, Result<ExecSourceMode, String>>>;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ExecSourceMode {
    MemWal,
    Base,
}

#[derive(Debug)]
struct SharedSourceState {
    receivers: Mutex<Vec<Option<PartitionReceiver>>>,
    error: Mutex<Option<String>>,
    producer: Mutex<Option<JoinHandle<()>>>,
    active_streams: AtomicUsize,
}

impl SharedSourceState {
    const fn new() -> Self {
        Self {
            receivers: Mutex::new(Vec::new()),
            error: Mutex::new(None),
            producer: Mutex::new(None),
            active_streams: AtomicUsize::new(0),
        }
    }
}

struct SharedExecSource {
    dataset: Arc<lance::Dataset>,
    projection: Arc<[String]>,
    filter: Option<Expr>,
    visibility: Option<Arc<MemWalVisibility>>,
    schema: Arc<Schema>,
    partition_count: usize,
    state: Arc<SharedSourceState>,
    init: Mutex<Option<SharedInit>>,
}

impl fmt::Debug for SharedExecSource {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("SharedExecSource")
            .field("partition_count", &self.partition_count)
            .finish_non_exhaustive()
    }
}

impl SharedExecSource {
    fn new(
        dataset: Arc<lance::Dataset>,
        projection: Arc<[String]>,
        filter: Option<Expr>,
        visibility: Option<Arc<MemWalVisibility>>,
        schema: Arc<Schema>,
        partition_count: usize,
    ) -> Self {
        Self {
            dataset,
            projection,
            filter,
            visibility,
            schema,
            partition_count,
            state: Arc::new(SharedSourceState::new()),
            init: Mutex::new(None),
        }
    }

    fn init_shared(&self) -> SharedInit {
        let mut slot = lock(&self.init);
        if let Some(init) = slot.as_ref() {
            return init.clone();
        }
        let shared = self.spawn_coordinator().boxed().shared();
        *slot = Some(shared.clone());
        shared
    }

    fn spawn_coordinator(
        &self,
    ) -> impl Future<Output = Result<ExecSourceMode, String>> + Send + 'static {
        let state = Arc::clone(&self.state);
        let dataset = Arc::clone(&self.dataset);
        let projection = Arc::clone(&self.projection);
        let filter = self.filter.clone();
        let visibility = self.visibility.clone();
        let schema = Arc::clone(&self.schema);
        let partition_count = self.partition_count;
        async move {
            let handle = runtime::handle().map_err(|err| format!("runtime: {err}"))?;
            let (mode_tx, mode_rx) = oneshot::channel();
            let task_state = Arc::clone(&state);
            let join = handle.spawn(run_coordinator(
                dataset,
                projection,
                filter,
                visibility,
                schema,
                partition_count,
                task_state,
                mode_tx,
            ));
            *lock(&state.producer) = Some(join);
            mode_rx.await.unwrap_or_else(|_| {
                Err(lock(&state.error)
                    .clone()
                    .unwrap_or_else(|| "exec source task terminated".to_string()))
            })
        }
    }

    fn take_receiver(&self, index: usize) -> DFResult<PartitionReceiver> {
        let mut receivers = lock(&self.state.receivers);
        receivers
            .get_mut(index)
            .and_then(Option::take)
            .ok_or_else(|| {
                DataFusionError::Execution(format!("exec partition {index} source is unavailable"))
            })
    }

    fn partition_stream(
        self: &Arc<Self>,
        index: usize,
        schema: Arc<Schema>,
        fragment_slice: Option<(usize, usize)>,
    ) -> SendableRecordBatchStream {
        let guard = ActiveStreamGuard::new(Arc::clone(&self.state));
        let init = self.init_shared();
        let shared = Arc::clone(self);
        let stream_schema = Arc::clone(&schema);
        let output = futures::stream::once(async move {
            match init.await {
                Ok(ExecSourceMode::MemWal) => match shared.take_receiver(index) {
                    Ok(receiver) => {
                        receiver_stream(receiver, stream_schema, Arc::clone(&shared.state))
                    }
                    Err(err) => error_stream(stream_schema, err.to_string()),
                },
                Ok(ExecSourceMode::Base) => spawn_scan(
                    stream_schema,
                    base_scan_stream(
                        Arc::clone(&shared.dataset),
                        Arc::clone(&shared.projection),
                        shared.filter.clone(),
                        fragment_slice,
                    ),
                ),
                Err(message) => error_stream(stream_schema, message),
            }
        })
        .flatten()
        .boxed();
        let stream = futures::stream::unfold((output, guard), |(mut output, guard)| async move {
            output.next().await.map(|item| (item, (output, guard)))
        });
        Box::pin(RecordBatchStreamAdapter::new(schema, stream))
    }
}

struct ActiveStreamGuard {
    state: Arc<SharedSourceState>,
}

impl ActiveStreamGuard {
    fn new(state: Arc<SharedSourceState>) -> Self {
        state.active_streams.fetch_add(1, Ordering::SeqCst);
        Self { state }
    }
}

impl Drop for ActiveStreamGuard {
    fn drop(&mut self) {
        if self.state.active_streams.fetch_sub(1, Ordering::SeqCst) == 1 {
            let handle = lock(&self.state.producer).take();
            if let Some(handle) = handle {
                handle.abort();
            }
        }
    }
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

#[allow(clippy::too_many_arguments)]
async fn run_coordinator(
    dataset: Arc<lance::Dataset>,
    projection: Arc<[String]>,
    filter: Option<Expr>,
    visibility: Option<Arc<MemWalVisibility>>,
    schema: Arc<Schema>,
    partition_count: usize,
    state: Arc<SharedSourceState>,
    mode_tx: oneshot::Sender<Result<ExecSourceMode, String>>,
) {
    match super::mem_wal_read::create_exec_stream(dataset, projection.as_ref(), filter, visibility)
        .await
    {
        Ok(Some(source)) => {
            let (senders, receivers) = partition_channels(partition_count);
            {
                let mut slots = lock(&state.receivers);
                slots.clear();
                slots.extend(receivers.into_iter().map(Some));
            }
            let _ = mode_tx.send(Ok(ExecSourceMode::MemWal));
            run_mem_wal_producer(source, senders, schema, state).await;
        }
        Ok(None) => {
            let _ = mode_tx.send(Ok(ExecSourceMode::Base));
        }
        Err(err) => {
            set_error(&state, err.message.clone());
            let _ = mode_tx.send(Err(err.message));
        }
    }
}

fn partition_channels(count: usize) -> (Vec<PartitionSender>, Vec<PartitionReceiver>) {
    let mut senders = Vec::with_capacity(count);
    let mut receivers = Vec::with_capacity(count);
    for _ in 0..count {
        let (sender, receiver) = mpsc::channel(2);
        senders.push(sender);
        receivers.push(receiver);
    }
    (senders, receivers)
}

async fn run_mem_wal_producer(
    mut source: SendableRecordBatchStream,
    senders: Vec<PartitionSender>,
    schema: Arc<Schema>,
    state: Arc<SharedSourceState>,
) {
    let mut senders: Vec<Option<PartitionSender>> = senders.into_iter().map(Some).collect();
    let mut next = 0;
    while let Some(item) = source.next().await {
        match item {
            Ok(batch) => match conform_batch(batch, &schema) {
                Ok(batch) => {
                    if !deliver_batch(&mut senders, &mut next, batch).await {
                        return;
                    }
                }
                Err(err) => {
                    set_error(&state, err.to_string());
                    return;
                }
            },
            Err(err) => {
                set_error(&state, err.to_string());
                return;
            }
        }
    }
}

fn set_error(state: &SharedSourceState, message: String) {
    let mut error = lock(&state.error);
    if error.is_none() {
        *error = Some(message);
    }
}

async fn deliver_batch(
    senders: &mut [Option<PartitionSender>],
    next: &mut usize,
    mut batch: RecordBatch,
) -> bool {
    loop {
        let mut attempted = false;
        for _ in 0..senders.len() {
            let index = *next;
            *next = (*next + 1) % senders.len();
            let Some(sender) = senders[index].as_mut() else {
                continue;
            };
            attempted = true;
            match send_batch(sender, batch).await {
                Ok(()) => return true,
                Err(returned) => {
                    batch = returned;
                    senders[index] = None;
                }
            }
        }
        if !attempted {
            return false;
        }
    }
}

async fn send_batch(
    sender: &mut PartitionSender,
    mut batch: RecordBatch,
) -> Result<(), RecordBatch> {
    loop {
        match sender.try_send(batch) {
            Ok(()) => return Ok(()),
            Err(err) if err.is_disconnected() => return Err(err.into_inner()),
            Err(err) => {
                batch = err.into_inner();
                let ready = futures::future::poll_fn(|cx| sender.poll_ready(cx)).await;
                if ready.is_err() {
                    return Err(batch);
                }
            }
        }
    }
}

fn receiver_stream(
    receiver: PartitionReceiver,
    schema: Arc<Schema>,
    state: Arc<SharedSourceState>,
) -> SendableRecordBatchStream {
    let stream = futures::stream::unfold(
        (receiver, state, false),
        |(mut receiver, state, failed)| async move {
            if failed {
                return None;
            }
            if let Some(batch) = receiver.next().await {
                Some((Ok(batch), (receiver, state, false)))
            } else {
                let message = lock(&state.error).clone()?;
                Some((
                    Err(DataFusionError::Execution(message)),
                    (receiver, state, true),
                ))
            }
        },
    );
    Box::pin(RecordBatchStreamAdapter::new(schema, stream))
}

fn error_stream(schema: Arc<Schema>, message: String) -> SendableRecordBatchStream {
    let stream = futures::stream::iter(vec![Err(DataFusionError::Execution(message))]);
    Box::pin(RecordBatchStreamAdapter::new(schema, stream))
}

fn conform_batch(batch: RecordBatch, schema: &Arc<Schema>) -> DFResult<RecordBatch> {
    if batch.schema().as_ref() == schema.as_ref() {
        Ok(batch)
    } else {
        RecordBatch::try_new(Arc::clone(schema), batch.columns().to_vec())
            .map_err(|err| DataFusionError::Execution(err.to_string()))
    }
}

async fn base_scan_stream(
    dataset: Arc<lance::Dataset>,
    projection: Arc<[String]>,
    filter: Option<Expr>,
    fragment_slice: Option<(usize, usize)>,
) -> DFResult<SendableRecordBatchStream> {
    let mut scan = dataset.scan();
    if let Some((index, count)) = fragment_slice {
        let subset = dataset
            .fragments()
            .iter()
            .enumerate()
            .filter(|(position, _)| position % count == index)
            .map(|(_, fragment)| fragment.clone())
            .collect();
        scan.with_fragments(subset);
    }
    scan.project(projection.as_ref())
        .map_err(|err| DataFusionError::Execution(err.to_string()))?;
    if let Some(filter) = &filter {
        scan.filter_expr(filter.clone());
    }
    scan.scan_in_order(false);
    let stream = scan
        .try_into_stream()
        .await
        .map_err(|err| DataFusionError::Execution(err.to_string()))?;
    Ok(stream.into())
}

fn spawn_scan<F>(schema: Arc<Schema>, future: F) -> SendableRecordBatchStream
where
    F: Future<Output = DFResult<SendableRecordBatchStream>> + Send + 'static,
{
    let handle = match runtime::handle() {
        Ok(handle) => handle,
        Err(err) => return error_stream(schema, format!("runtime: {err}")),
    };
    let mut builder = RecordBatchReceiverStream::builder(schema, 2);
    let tx = builder.tx();
    builder.spawn_on(
        async move {
            match future.await {
                Ok(mut stream) => {
                    while let Some(item) = stream.next().await {
                        let failed = item.is_err();
                        if tx.send(item).await.is_err() || failed {
                            return Ok(());
                        }
                    }
                }
                Err(err) => {
                    let _ = tx.send(Err(err)).await;
                }
            }
            Ok(())
        },
        &handle,
    );
    builder.build()
}

#[derive(Debug)]
struct LanceExecPartition {
    dataset: Arc<lance::Dataset>,
    schema: Arc<Schema>,
    projection: Arc<[String]>,
    filter: Option<Expr>,
    visibility: Option<Arc<MemWalVisibility>>,
    fragment_slice: Option<(usize, usize)>,
    partition_index: usize,
    shared: Option<Arc<SharedExecSource>>,
}

impl PartitionStream for LanceExecPartition {
    fn schema(&self) -> &arrow::datatypes::SchemaRef {
        &self.schema
    }

    fn execute(&self, ctx: Arc<datafusion::execution::TaskContext>) -> SendableRecordBatchStream {
        let _ = ctx;
        if let Some(shared) = &self.shared {
            return shared.partition_stream(
                self.partition_index,
                self.schema.clone(),
                self.fragment_slice,
            );
        }
        let schema = self.schema.clone();
        let dataset = self.dataset.clone();
        let projection = self.projection.clone();
        let filter = self.filter.clone();
        let visibility = self.visibility.clone();
        let fragment_slice = self.fragment_slice;
        let future = async move {
            match super::mem_wal_read::create_exec_stream(
                dataset.clone(),
                projection.as_ref(),
                filter.clone(),
                visibility,
            )
            .await
            {
                Ok(Some(stream)) => Ok(stream),
                Ok(None) => base_scan_stream(dataset, projection, filter, fragment_slice).await,
                Err(err) => Err(DataFusionError::Execution(err.message)),
            }
        };
        spawn_scan(schema, future)
    }
}

#[derive(Debug)]
struct LanceExecTableProvider {
    schema: Arc<Schema>,
    partitions: Vec<Arc<dyn PartitionStream>>,
}

#[async_trait::async_trait]
impl TableProvider for LanceExecTableProvider {
    fn schema(&self) -> arrow::datatypes::SchemaRef {
        self.schema.clone()
    }

    fn table_type(&self) -> datafusion::datasource::TableType {
        datafusion::datasource::TableType::Base
    }

    async fn scan(
        &self,
        _state: &dyn datafusion::catalog::Session,
        projection: Option<&Vec<usize>>,
        _filters: &[Expr],
        limit: Option<usize>,
    ) -> DFResult<Arc<dyn datafusion::physical_plan::ExecutionPlan>> {
        Ok(Arc::new(StreamingTableExec::try_new(
            self.schema(),
            self.partitions.clone(),
            projection,
            vec![],
            false,
            limit,
        )?))
    }
}

fn projected_schema(handle: &DatasetHandle, projection: &[String]) -> Result<Arc<Schema>, String> {
    let base_schema = handle.arrow_schema().as_ref();
    let mut fields = Vec::with_capacity(projection.len());
    for name in projection {
        let idx = base_schema
            .index_of(name)
            .map_err(|_| format!("projection column not found: {name}"))?;
        let field = base_schema.field(idx);
        fields.push(
            Field::new(field.name(), field.data_type().clone(), field.is_nullable())
                .with_metadata(field.metadata().clone()),
        );
    }
    Ok(Arc::new(Schema::new_with_metadata(
        fields,
        base_schema.metadata().clone(),
    )))
}

fn decode_exec_filter(filter_ir: &[u8]) -> FfiResult<Option<Expr>> {
    if filter_ir.is_empty() {
        return Ok(None);
    }
    crate::filter_ir::parse_filter_ir(filter_ir)
        .map(Some)
        .map_err(|err| FfiError::filter_ir_rejected(format!("exec_ir filter_ir: {err}")))
}

fn decode_exec_ir(exec_ir: &[u8]) -> FfiResult<crate::exec_ir::ExecIr> {
    parse_exec_ir_v1(exec_ir)
        .map_err(|e| FfiError::new(ErrorCode::Exec, format!("exec_ir parse: {e}")))
}

fn build_exec_partitions(
    handle: &DatasetHandle,
    schema: &Arc<Schema>,
    projection: &Arc<[String]>,
    filter: Option<&Expr>,
    mem_wal: bool,
    target_partitions: usize,
) -> Vec<Arc<dyn PartitionStream>> {
    let fragments = handle.dataset().fragments();
    let partition_count = if target_partitions == 0 {
        1
    } else if mem_wal {
        target_partitions
    } else {
        target_partitions.min(fragments.len().max(1))
    };
    let shared = (mem_wal && partition_count > 1).then(|| {
        Arc::new(SharedExecSource::new(
            handle.dataset_arc(),
            projection.clone(),
            filter.cloned(),
            handle.mem_wal_visibility.clone(),
            schema.clone(),
            partition_count,
        ))
    });
    let mut partitions: Vec<Arc<dyn PartitionStream>> = Vec::with_capacity(partition_count);
    for index in 0..partition_count {
        partitions.push(Arc::new(LanceExecPartition {
            dataset: handle.dataset_arc(),
            schema: schema.clone(),
            projection: projection.clone(),
            filter: filter.cloned(),
            visibility: handle.mem_wal_visibility.clone(),
            fragment_slice: if partition_count == 1 {
                None
            } else {
                Some((index, partition_count))
            },
            partition_index: index,
            shared: shared.clone(),
        }));
    }
    partitions
}

async fn build_exec_df(
    handle: &DatasetHandle,
    exec_ir: &crate::exec_ir::ExecIr,
    filter: Option<Expr>,
    target_partitions: usize,
) -> Result<DataFrame, String> {
    let projection: Arc<[String]> = exec_ir.scan_projection.clone().into();
    let schema = projected_schema(handle, projection.as_ref())?;

    let mem_wal = handle
        .dataset()
        .mem_wal_index_details()
        .await
        .map_err(|e| e.to_string())?
        .is_some();
    let partitions = build_exec_partitions(
        handle,
        &schema,
        &projection,
        filter.as_ref(),
        mem_wal,
        target_partitions,
    );

    let provider = LanceExecTableProvider {
        schema: schema.clone(),
        partitions,
    };

    let mut config = SessionConfig::new();
    if target_partitions > 0 {
        config = config.with_target_partitions(target_partitions);
    }
    let ctx = SessionContext::new_with_config(config);
    ctx.register_table("t", Arc::new(provider))
        .map_err(|e| e.to_string())?;
    let df = ctx.table("t").await.map_err(|e| e.to_string())?;

    let group_exprs = exec_ir
        .groups
        .iter()
        .map(|g| crate::exec_ir::expr_ir_to_df_expr(&g.expr).map(|e| e.alias(&g.output_name)))
        .collect::<Result<Vec<_>, _>>()?;

    let agg_exprs = exec_ir
        .aggs
        .iter()
        .map(agg_ir_to_df_expr)
        .collect::<Result<Vec<_>, _>>()?;

    let df = df
        .aggregate(group_exprs, agg_exprs)
        .map_err(|e| e.to_string())?;

    let mut select_exprs = Vec::with_capacity(exec_ir.groups.len() + exec_ir.aggs.len());

    for g in &exec_ir.groups {
        let name = g.output_name.as_str();
        let expr = if let Some(hint) = &g.output_type {
            let dtype = output_type_to_arrow(hint)?;
            Expr::Cast(datafusion::logical_expr::Cast::new(
                Box::new(datafusion::prelude::col(name)),
                dtype,
            ))
            .alias(name)
        } else {
            datafusion::prelude::col(name)
        };
        select_exprs.push(expr);
    }
    for agg in &exec_ir.aggs {
        let name = agg.output_name.as_str();
        let expr = if let Some(hint) = &agg.output_type {
            let dtype = output_type_to_arrow(hint)?;
            Expr::Cast(datafusion::logical_expr::Cast::new(
                Box::new(datafusion::prelude::col(name)),
                dtype,
            ))
            .alias(name)
        } else {
            datafusion::prelude::col(name)
        };
        select_exprs.push(expr);
    }

    let df = df.select(select_exprs).map_err(|e| e.to_string())?;

    if exec_ir.order_by.is_empty() {
        return Ok(df);
    }

    let sort_exprs = exec_ir
        .order_by
        .iter()
        .map(|o| datafusion::prelude::col(&o.column).sort(o.asc, o.nulls_first))
        .collect();

    df.sort(sort_exprs).map_err(|e| e.to_string())
}

#[no_mangle]
pub unsafe extern "C" fn lance_get_exec_schema(
    dataset: *mut c_void,
    exec_ir: *const u8,
    exec_ir_len: usize,
) -> *mut c_void {
    ffi_guard!({ to_c_handle(get_exec_schema_inner(dataset, exec_ir, exec_ir_len)) })
}

fn get_exec_schema_inner(
    dataset: *mut c_void,
    exec_ir: *const u8,
    exec_ir_len: usize,
) -> FfiResult<SchemaHandle> {
    let handle = unsafe { dataset_handle(dataset)? };
    let bytes = unsafe { slice_from_ptr(exec_ir, exec_ir_len, "exec_ir")? };
    let decoded = decode_exec_ir(bytes)?;
    let filter = decode_exec_filter(&decoded.filter_ir)?;

    let schema_res = runtime::block_on(async {
        let df = build_exec_df(handle, &decoded, filter, 0).await?;
        Ok::<_, String>(df.schema().inner().clone())
    })
    .map_err(|e| runtime_failure_for(ErrorCode::Exec, e))?;

    let schema =
        schema_res.map_err(|e| FfiError::new(ErrorCode::Exec, format!("exec validate: {e}")))?;
    Ok(schema)
}

#[no_mangle]
pub unsafe extern "C" fn lance_create_dataset_exec_stream_ir(
    dataset: *mut c_void,
    exec_ir: *const u8,
    exec_ir_len: usize,
    threads: i64,
) -> *mut c_void {
    ffi_guard!({
        to_c_handle(create_dataset_exec_stream_ir_inner(
            dataset,
            exec_ir,
            exec_ir_len,
            threads,
        ))
    })
}

fn create_dataset_exec_stream_ir_inner(
    dataset: *mut c_void,
    exec_ir: *const u8,
    exec_ir_len: usize,
    threads: i64,
) -> FfiResult<StreamHandle> {
    let handle = unsafe { dataset_handle(dataset)? };
    let bytes = unsafe { slice_from_ptr(exec_ir, exec_ir_len, "exec_ir")? };

    let target_partitions = usize::try_from(threads).map_err(|_| {
        FfiError::new(
            ErrorCode::InvalidArgument,
            format!("threads must not be negative: {threads}"),
        )
    })?;
    let decoded = decode_exec_ir(bytes)?;
    let filter = decode_exec_filter(&decoded.filter_ir)?;
    let stream_res = runtime::block_on(async {
        let df = build_exec_df(handle, &decoded, filter, target_partitions).await?;
        df.execute_stream().await.map_err(|e| e.to_string())
    })
    .map_err(|e| runtime_failure_for(ErrorCode::Exec, e))?;

    let stream =
        stream_res.map_err(|e| FfiError::new(ErrorCode::Exec, format!("exec stream: {e}")))?;

    let df_stream = crate::datafusion_stream::DataFusionStream::try_new(stream)
        .map_err(|e| runtime_failure_for(ErrorCode::Exec, e))?;

    Ok(StreamHandle::DataFusion(df_stream))
}

#[cfg(test)]
mod tests {
    use std::path::PathBuf;

    use arrow::datatypes::DataType;
    use arrow::ffi::FFI_ArrowSchema;

    use super::super::arrow_export::{lance_free_schema, lance_schema_to_arrow};
    use super::super::dataset::lance_get_schema_for_scan;
    use super::super::test_support::{
        close_dataset, write_json_metadata_dataset, FIELD_METADATA_KEY, FIELD_METADATA_VALUE,
        JSON_EXTENSION_KEY, JSON_EXTENSION_NAME, SCHEMA_METADATA_KEY, SCHEMA_METADATA_VALUE,
    };
    use super::super::types::DatasetHandle;
    use super::*;
    use crate::ir_encode::{push_len, push_string, push_u32};

    fn group_exec_ir(
        projection: &[&str],
        groups: &[(&str, &str, u8)],
        order_by: &[&str],
    ) -> Vec<u8> {
        let mut out = b"LEX1".to_vec();
        push_u32(&mut out, 4);
        push_u32(&mut out, 0);
        push_u32(&mut out, 0);
        push_len(&mut out, projection.len());
        for name in projection {
            push_string(&mut out, name);
        }
        push_len(&mut out, groups.len());
        for (output_name, column, type_tag) in groups {
            push_string(&mut out, output_name);
            out.push(1);
            push_string(&mut out, column);
            out.push(*type_tag);
        }
        push_u32(&mut out, 0);
        push_len(&mut out, order_by.len());
        for column in order_by {
            push_string(&mut out, column);
            out.push(1);
            out.push(0);
        }
        out
    }

    fn write_json_dataset(prefix: &str) -> (PathBuf, *mut c_void) {
        write_json_metadata_dataset(prefix)
    }

    fn dataset_handle_of(dataset: *mut c_void) -> &'static DatasetHandle {
        assert!(!dataset.is_null());
        unsafe { &*(dataset as *const DatasetHandle) }
    }

    fn export_schema(schema: *mut c_void) -> Schema {
        assert!(!schema.is_null(), "schema handle is null");
        let mut exported = FFI_ArrowSchema::empty();
        let rc = unsafe { lance_schema_to_arrow(schema, &raw mut exported) };
        assert_eq!(rc, 0, "schema export failed");
        unsafe { lance_free_schema(schema) };
        Schema::try_from(&exported).expect("exported schema imports")
    }

    #[test]
    fn projected_schema_preserves_field_and_schema_metadata() {
        let (dir, dataset) = write_json_dataset("hyleon-exec-projected-schema");
        let handle = dataset_handle_of(dataset);
        let base = handle.arrow_schema.clone();

        let projection = vec!["id".to_string(), "doc".to_string()];
        let projected = projected_schema(handle, &projection).expect("projection builds");

        assert_eq!(projected.metadata(), base.metadata());
        assert_eq!(
            projected
                .metadata()
                .get(SCHEMA_METADATA_KEY)
                .map(String::as_str),
            Some(SCHEMA_METADATA_VALUE)
        );
        for name in ["id", "doc"] {
            let base_field = base.field_with_name(name).expect("base field");
            let projected_field = projected.field_with_name(name).expect("projected field");
            assert_eq!(projected_field.data_type(), base_field.data_type());
            assert_eq!(projected_field.metadata(), base_field.metadata());
        }
        assert_eq!(
            projected
                .field_with_name("doc")
                .expect("json field")
                .metadata()
                .get(JSON_EXTENSION_KEY)
                .map(String::as_str),
            Some(JSON_EXTENSION_NAME)
        );
        assert_eq!(
            projected
                .field_with_name("id")
                .expect("id field")
                .metadata()
                .get(FIELD_METADATA_KEY)
                .map(String::as_str),
            Some(FIELD_METADATA_VALUE)
        );

        close_dataset(dataset, &dir);
    }

    #[test]
    fn exec_path_schema_export_matches_scan_path_for_json_field() {
        let (dir, dataset) = write_json_dataset("hyleon-exec-json-export");
        let handle = dataset_handle_of(dataset);

        let projection = vec!["id".to_string(), "doc".to_string()];
        let projected = projected_schema(handle, &projection).expect("projection builds");
        let exec_exported = export_schema(Box::into_raw(Box::new(projected)).cast::<c_void>());
        let scan_exported = export_schema(unsafe { lance_get_schema_for_scan(dataset) });

        let exec_doc = exec_exported
            .field_with_name("doc")
            .expect("exec json field");
        let scan_doc = scan_exported
            .field_with_name("doc")
            .expect("scan json field");
        assert_eq!(exec_doc.data_type(), &DataType::Binary);
        assert_eq!(scan_doc.data_type(), &DataType::Binary);
        assert_eq!(exec_doc.metadata(), scan_doc.metadata());
        assert_eq!(
            exec_doc
                .metadata()
                .get(JSON_EXTENSION_KEY)
                .map(String::as_str),
            Some(JSON_EXTENSION_NAME)
        );

        close_dataset(dataset, &dir);
    }

    #[test]
    fn exec_schema_preserves_field_and_schema_metadata() {
        let (dir, dataset) = write_json_dataset("hyleon-exec-schema-metadata");
        let ir = group_exec_ir(&["id"], &[("id", "id", 2)], &["id"]);

        let schema_handle = unsafe { lance_get_exec_schema(dataset, ir.as_ptr(), ir.len()) };
        assert!(!schema_handle.is_null(), "exec schema is null");
        let schema = unsafe { &*(schema_handle as *const SchemaHandle) }.clone();
        unsafe { lance_free_schema(schema_handle) };

        assert_eq!(
            schema
                .metadata()
                .get(SCHEMA_METADATA_KEY)
                .map(String::as_str),
            Some(SCHEMA_METADATA_VALUE)
        );
        let id_field = schema.field_with_name("id").expect("id field");
        assert_eq!(
            id_field
                .metadata()
                .get(FIELD_METADATA_KEY)
                .map(String::as_str),
            Some(FIELD_METADATA_VALUE)
        );

        close_dataset(dataset, &dir);
    }
}

#[cfg(test)]
#[path = "exec_mem_wal_tests.rs"]
mod mem_wal_tests;
