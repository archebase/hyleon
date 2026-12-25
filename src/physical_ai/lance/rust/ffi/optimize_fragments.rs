use std::collections::HashMap;

use lance::dataset::index::DatasetIndexRemapperOptions;
use lance::dataset::optimize::{
    compact_files_with_planner, CompactionGroup, CompactionMetrics, CompactionOptions,
    CompactionPlan, CompactionPlanner, DefaultCompactionPlanner,
};
use lance::Dataset;
use lance_table::format::Fragment;

struct SelectedFragmentsPlanner {
    options: CompactionOptions,
    fragment_ids: Vec<u64>,
}

impl SelectedFragmentsPlanner {
    fn group_fragments(&self, dataset: &Dataset) -> Vec<Fragment> {
        let present = dataset.fragments();
        let mut fragments = Vec::with_capacity(self.fragment_ids.len());
        for &id in &self.fragment_ids {
            match present.iter().find(|fragment| fragment.id == id) {
                Some(fragment) => fragments.push(fragment.clone()),
                None => fragments.push(Fragment::new(id)),
            }
        }
        fragments
    }
}

#[async_trait::async_trait]
impl CompactionPlanner for SelectedFragmentsPlanner {
    async fn plan(&self, dataset: &Dataset) -> lance::Result<CompactionPlan> {
        DefaultCompactionPlanner::new(self.options.clone())?
            .with_index_remapper(&DatasetIndexRemapperOptions::default())
            .plan_groups(
                dataset,
                vec![CompactionGroup {
                    fragments: self.group_fragments(dataset),
                    output_clustering_id: None,
                    output_metadata: HashMap::new(),
                }],
            )
            .await
    }
}

pub async fn compact_selected_fragments(
    dataset: &mut Dataset,
    options: &CompactionOptions,
    fragment_ids: &[u64],
) -> Result<CompactionMetrics, String> {
    if fragment_ids.is_empty() {
        return Ok(CompactionMetrics::default());
    }
    let planner = SelectedFragmentsPlanner {
        options: options.clone(),
        fragment_ids: fragment_ids.to_vec(),
    };
    compact_files_with_planner(dataset, None, &planner)
        .await
        .map_err(|err| err.to_string())
}
