#pragma once

#include "hyleon/metadata/metadata_store.hpp"

#include <functional>

namespace hyleon::metadata {

struct PartitionCommit {
  int64_t table_id = 0;
  std::string partition_name;
  int64_t dataset_version = 0;
  int64_t row_count = 0;
  int64_t fragment_count = 0;
  int64_t expected_version = 0;
};

inline WriteResult PublishPartitionCommit(MetadataStore& store, const PartitionCommit& commit) {
  if (commit.table_id <= 0 || commit.partition_name.empty() || commit.dataset_version < 0 ||
      commit.row_count < 0 || commit.fragment_count < 0 || commit.expected_version < 0) {
    throw MetadataError("metadata: invalid partition commit");
  }
  return store.UpdatePartitionVersion(commit.table_id, commit.partition_name,
                                      commit.dataset_version, commit.row_count,
                                      commit.fragment_count, commit.expected_version);
}

struct PartitionCommitResult {
  WriteResult metadata_result = WriteResult::Unchanged;
  bool leaf_committed = false;
  bool cleanup_attempted = false;
};

inline PartitionCommitResult CommitAndPublishPartition(
    MetadataStore& store, const PartitionCommit& commit, const std::function<bool()>& commit_leaf,
    const std::function<void()>& cleanup_orphan) {
  if (!commit_leaf || !cleanup_orphan) {
    throw MetadataError("metadata: partition commit callbacks are required");
  }
  PartitionCommitResult result;
  result.leaf_committed = commit_leaf();
  if (!result.leaf_committed) {
    throw MetadataError("metadata: leaf commit did not produce a committed version");
  }
  try {
    result.metadata_result = PublishPartitionCommit(store, commit);
  } catch (...) {
    result.cleanup_attempted = true;
    cleanup_orphan();
    throw;
  }
  if (result.metadata_result != WriteResult::Changed) {
    result.cleanup_attempted = true;
    cleanup_orphan();
  }
  return result;
}

}
