use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{Receiver, SyncSender};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::JoinHandle;

use arrow_array::{RecordBatch, RecordBatchReader};
use arrow_schema::{ArrowError, DataType, SchemaRef};
use lance::dataset::{Dataset, InsertBuilder, WriteParams};
use lance::session::Session;

use super::mem_wal_txn::{self, MemWalPendingTxn, MemWalWriteOp};
use super::vector::VectorConversion;
use crate::error::ErrorCode;
use crate::runtime;

pub(super) fn lock_state(state: &Mutex<WriterState>) -> MutexGuard<'_, WriterState> {
    state
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

struct ReceiverRecordBatchReader {
    schema: SchemaRef,
    receiver: Receiver<RecordBatch>,
    aborted: Arc<AtomicBool>,
}

impl ReceiverRecordBatchReader {
    const fn new(
        schema: SchemaRef,
        receiver: Receiver<RecordBatch>,
        aborted: Arc<AtomicBool>,
    ) -> Self {
        Self {
            schema,
            receiver,
            aborted,
        }
    }
}

impl Iterator for ReceiverRecordBatchReader {
    type Item = Result<RecordBatch, ArrowError>;

    fn next(&mut self) -> Option<Self::Item> {
        match self.receiver.recv() {
            Ok(batch) => Some(Ok(batch)),
            Err(_) if self.aborted.load(Ordering::Acquire) => Some(Err(ArrowError::ExternalError(
                Box::new(std::io::Error::other("lance writer aborted before finish")),
            ))),
            Err(_) => None,
        }
    }
}

impl RecordBatchReader for ReceiverRecordBatchReader {
    fn schema(&self) -> SchemaRef {
        self.schema.clone()
    }
}

pub(super) struct WriterHandle {
    pub(super) input_schema: SchemaRef,
    pub(super) data_type: DataType,
    pub(super) state: Mutex<WriterState>,
    pub(super) batches_sent: AtomicU64,
    pub(super) abort: Arc<AtomicBool>,
}

pub(super) enum WriterResult {
    Committed,
    Uncommitted(Box<lance::dataset::transaction::Transaction>),
    MemWalPending(Box<MemWalPendingTxn>),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum WriterKind {
    Committed,
    Uncommitted,
}

#[derive(Clone)]
pub(super) struct MemWalWriterContext {
    pub(super) storage_options: HashMap<String, String>,
    pub(super) session: Option<Arc<Session>>,
}

pub(super) struct WriterState {
    pub(super) kind: WriterKind,
    pub(super) path: String,
    pub(super) params: WriteParams,
    pub(super) mem_wal: Option<MemWalWriterContext>,
    pub(super) base_dataset: Option<Arc<Dataset>>,

    pub(super) vector_candidates: Vec<VectorConversion>,
    pub(super) buffered_batches: Vec<RecordBatch>,

    pub(super) output_schema: Option<SchemaRef>,
    pub(super) output_sender: Option<SyncSender<RecordBatch>>,
    pub(super) output_join: Option<JoinHandle<Result<WriterResult, String>>>,
}

impl Drop for WriterHandle {
    fn drop(&mut self) {
        let (sender, join) = {
            let mut guard = lock_state(&self.state);
            (guard.output_sender.take(), guard.output_join.take())
        };
        if join.is_some() {
            self.abort.store(true, Ordering::Release);
        }
        drop(sender);
        if let Some(join) = join {
            let _ = join.join();
        }
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) fn spawn_writer_thread(
    kind: WriterKind,
    mem_wal: Option<MemWalWriterContext>,
    base_dataset: Option<Arc<Dataset>>,
    path: String,
    params: WriteParams,
    schema: SchemaRef,
    receiver: Receiver<RecordBatch>,
    abort: Arc<AtomicBool>,
) -> JoinHandle<Result<WriterResult, String>> {
    std::thread::spawn(move || -> Result<WriterResult, String> {
        let reader = ReceiverRecordBatchReader::new(schema.clone(), receiver, abort);
        if let Some(context) = mem_wal {
            let batches = reader
                .collect::<Result<Vec<_>, _>>()
                .map_err(|err| err.to_string())?;
            return match kind {
                WriterKind::Committed => {
                    mem_wal_txn::write_pending(
                        &path,
                        context.storage_options,
                        context.session,
                        &schema,
                        batches.into_iter().map(MemWalWriteOp::Put).collect(),
                        ErrorCode::DatasetWriteFinish,
                        "mem_wal writer finish",
                        None,
                        false,
                    )
                    .map_err(|err| err.message)?;
                    Ok(WriterResult::Committed)
                }
                WriterKind::Uncommitted => {
                    Ok(WriterResult::MemWalPending(Box::new(MemWalPendingTxn {
                        path,
                        storage_options: context.storage_options,
                        schema,
                        ops: batches.into_iter().map(MemWalWriteOp::Put).collect(),
                    })))
                }
            };
        }
        match kind {
            WriterKind::Committed => {
                let result = match base_dataset {
                    Some(dataset) => {
                        runtime::block_on(Dataset::write(reader, dataset, Some(params)))
                    }
                    None => runtime::block_on(Dataset::write(reader, &path, Some(params))),
                };
                match result {
                    Ok(Ok(_)) => Ok(WriterResult::Committed),
                    Ok(Err(err)) => Err(err.to_string()),
                    Err(err) => Err(format!("runtime: {err}")),
                }
            }
            WriterKind::Uncommitted => {
                let result = if let Some(dataset) = base_dataset {
                    let source: Box<dyn RecordBatchReader + Send> = Box::new(reader);
                    let builder = InsertBuilder::new(dataset).with_params(&params);
                    runtime::block_on(builder.execute_uncommitted_stream(source))
                } else {
                    let source: Box<dyn RecordBatchReader + Send> = Box::new(reader);
                    let builder = InsertBuilder::new(path.as_str()).with_params(&params);
                    runtime::block_on(builder.execute_uncommitted_stream(source))
                };
                match result {
                    Ok(Ok(txn)) => Ok(WriterResult::Uncommitted(Box::new(txn))),
                    Ok(Err(err)) => Err(err.to_string()),
                    Err(err) => Err(format!("runtime: {err}")),
                }
            }
        }
    })
}
