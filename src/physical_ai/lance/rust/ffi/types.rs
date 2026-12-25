use std::collections::HashSet;
use std::sync::Arc;

use arrow::array::RecordBatch;
use arrow::datatypes::Schema;
use lance::session::Session;
use lance::Dataset;

use crate::datafusion_stream::DataFusionStream;
use crate::scanner::{LanceStream, LanceTakeStream};

use super::projection;

pub type SchemaHandle = Arc<Schema>;

#[derive(Clone, Debug, Default)]
pub struct MemWalVisibility {
    pub visible_txids: HashSet<String>,
    pub own_txid: Option<String>,
    pub visible_ranges: Vec<(String, u64, u64)>,
    pub visible_sstables: HashSet<(String, u64)>,
    pub ranges_active: bool,
}

impl MemWalVisibility {
    pub fn allows(&self, txid: &str) -> bool {
        self.own_txid.as_deref() == Some(txid) || self.visible_txids.contains(txid)
    }

    pub fn position_allowed(&self, shard: &str, position: u64) -> bool {
        self.visible_ranges.iter().any(|(range_shard, start, end)| {
            range_shard == shard && position >= *start && position <= *end
        })
    }

    pub fn signature(&self) -> String {
        let mut txids: Vec<&String> = self.visible_txids.iter().collect();
        txids.sort();
        let mut ranges: Vec<&(String, u64, u64)> = self.visible_ranges.iter().collect();
        ranges.sort();
        let mut sstables: Vec<&(String, u64)> = self.visible_sstables.iter().collect();
        sstables.sort();
        let mut out = String::new();
        out.push_str(if self.ranges_active { "1|" } else { "0|" });
        if let Some(own) = &self.own_txid {
            out.push_str(own);
        }
        out.push('|');
        for txid in txids {
            out.push_str(txid);
            out.push(',');
        }
        out.push('|');
        for (shard, start, end) in ranges {
            out.push_str(shard);
            out.push(',');
            out.push_str(&start.to_string());
            out.push(',');
            out.push_str(&end.to_string());
            out.push(';');
        }
        out.push('|');
        for (shard, generation) in sstables {
            out.push_str(shard);
            out.push(',');
            out.push_str(&generation.to_string());
            out.push(';');
        }
        out
    }
}

pub struct SessionHandle {
    pub session: Arc<Session>,
}

pub struct DatasetHandle {
    pub dataset: Arc<Dataset>,
    pub arrow_schema: SchemaHandle,
    pub base_projection: Arc<[String]>,
    pub fts_projection: Arc<[String]>,
    pub mem_wal_visibility: Option<Arc<MemWalVisibility>>,
}

impl DatasetHandle {
    pub fn new(dataset: Arc<Dataset>) -> Self {
        let (arrow_schema, base_projection, fts_projection) = derived_schema_state(&dataset);
        Self {
            dataset,
            arrow_schema,
            base_projection,
            fts_projection,
            mem_wal_visibility: None,
        }
    }

    pub fn with_mem_wal_visibility(mut self, visibility: Option<Arc<MemWalVisibility>>) -> Self {
        self.mem_wal_visibility = visibility;
        self
    }

    pub fn dataset(&self) -> &Dataset {
        self.dataset.as_ref()
    }

    pub fn dataset_arc(&self) -> Arc<Dataset> {
        Arc::clone(&self.dataset)
    }

    pub const fn arrow_schema(&self) -> &SchemaHandle {
        &self.arrow_schema
    }

    pub fn refresh(&mut self, dataset: Dataset) {
        let dataset = Arc::new(dataset);
        let (arrow_schema, base_projection, fts_projection) = derived_schema_state(&dataset);
        self.dataset = dataset;
        self.arrow_schema = arrow_schema;
        self.base_projection = base_projection;
        self.fts_projection = fts_projection;
    }
}

fn derived_schema_state(dataset: &Dataset) -> (SchemaHandle, Arc<[String]>, Arc<[String]>) {
    let arrow_schema: Schema = dataset.schema().into();
    let arrow_schema = Arc::new(arrow_schema);
    let base_projection = projection::build_base_projection(&arrow_schema);
    let fts_projection = projection::build_fts_projection(&base_projection);
    (arrow_schema, base_projection, fts_projection)
}

pub enum StreamHandle {
    Lance(LanceStream),
    Take(LanceTakeStream),
    DataFusion(DataFusionStream),
    Batches(std::vec::IntoIter<RecordBatch>),
}

impl StreamHandle {
    pub fn next_batch(&mut self) -> Result<Option<RecordBatch>, anyhow::Error> {
        match self {
            Self::Lance(stream) => stream.next().map_err(anyhow::Error::new),
            Self::Take(stream) => stream.next().map_err(anyhow::Error::new),
            Self::DataFusion(stream) => stream.next().map_err(anyhow::Error::new),
            Self::Batches(iter) => Ok(iter.next()),
        }
    }
}
