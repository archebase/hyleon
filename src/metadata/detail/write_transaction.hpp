#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
WriteResult MetadataWrites<Backend>::CreatePartitionSpec(Backend& backend,
                                                         const PartitionSpecInfo& spec) {
  ValidatePartitionSpec(spec);
  return WriteResultOf(backend.ExecuteWrite(
      "create partition specification", detail::kInsertPartitionSpec,
      {ParamNumber(spec.table_id), ParamText(spec.partition_column),
       ParamText(spec.partition_method), ParamText(spec.spec_json), ParamText(NowIso8601())}));
}

template <class Backend>
WriteResult MetadataWrites<Backend>::AddPartition(Backend& backend,
                                                  const PartitionInfo& partition) {
  ValidatePartitionBounds(partition.lower_bound, partition.upper_bound);
  if (backend.ReadExists(detail::kPartitionOverlap,
                         {ParamNumber(partition.table_id), ParamNumber(partition.lower_bound),
                          ParamNumber(partition.upper_bound)})) {
    throw MetadataError("metadata: partition bounds overlap an ACTIVE partition");
  }
  return WriteResultOf(
      backend.ExecuteWrite("add partition", detail::kInsertPartition,
                           {ParamNumber(partition.table_id), ParamText(partition.partition_name),
                            ParamNumber(partition.lower_bound), ParamNumber(partition.upper_bound),
                            ParamText(partition.location), ParamText(NowIso8601())}));
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdatePartitionVersion(
    Backend& backend, int64_t table_id, const std::string& name, int64_t dataset_version,
    int64_t row_count, int64_t fragment_count, int64_t expected_version) {
  return WriteResultOf(backend.ExecuteWrite(
      "update partition version", detail::kUpdatePartitionVersion,
      {ParamNumber(dataset_version), ParamNumber(row_count), ParamNumber(fragment_count),
       ParamText(NowIso8601()), ParamNumber(table_id), ParamText(name),
       ParamNumber(expected_version)}));
}

template <class Backend>
void MetadataWrites<Backend>::InsertBaselineVisibility(Backend& backend, const char* operation,
                                                       int64_t table_id, int64_t dataset_version,
                                                       const std::string& path,
                                                       const std::string& transaction_id) {
  (void)backend.ExecuteWrite(operation, detail::kTransactionInsertVisibleBaseline,
                             {ParamNumber(table_id), ParamNumber(dataset_version), ParamText(path),
                              ParamText(transaction_id)});
}

template <class Backend>
void MetadataWrites<Backend>::InsertTransactionParticipant(
    Backend& backend, const std::string& transaction_id,
    const TransactionParticipant& participant) {
  (void)backend.ExecuteWrite("insert transaction participant",
                             detail::kTransactionInsertParticipant,
                             {ParamText(transaction_id), ParamNumber(participant.table_id),
                              ParamNumber(participant.base_version), ParamText(participant.path),
                              ParamBoolean(participant.memwal), ParamText(participant.write_mode)});
}

}
