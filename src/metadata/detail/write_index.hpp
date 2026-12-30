#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
WriteResult MetadataWrites<Backend>::CreateIndex(Backend& backend, const IndexInfo& index,
                                                 IndexInfo& result) {
  const auto now = NowIso8601();
  result = IndexInfo();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite(
        "create index", detail::kInsertIndex,
        {ParamNumber(index.table_id), ParamText(index.name), ParamText(index.index_type),
         ParamText(index.columns_json), ParamText(index.params_json), ParamText(index.details_json),
         ParamText(now), ParamNumber(index.dataset_version), ParamText(index.metadata_json),
         ParamText(index.covered_fragments_json), ParamText(index.uncovered_fragments_json)});
    if (outcome != MetadataWriteOutcome::Changed) {
      return;
    }
    const auto tsn = backend.NextCommitTsn();
    if (backend.ReadIndex(index.name, result)) {
      RecordIndexVersion(backend, result.id, tsn);
    }
  });
  if (outcome != MetadataWriteOutcome::Changed) {
    return WriteResult::Duplicate;
  }
  if (result.id == 0) {
    if (!backend.ReadIndex(index.name, result)) {
      return WriteResult::Unchanged;
    }
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DropIndex(Backend& backend, int64_t index_id,
                                               int64_t expected_version) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("drop index", detail::kDeleteIndex,
                                   {ParamNumber(index_id), ParamNumber(expected_version)});
    if (outcome != MetadataWriteOutcome::Changed) {
      return;
    }
    CloseIndexVersion(backend, index_id, backend.NextCommitTsn());
  });
  return ClassifyWrite(backend, outcome, "drop index " + std::to_string(index_id),
                       detail::kProbeIndexById, {ParamNumber(index_id)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdateIndex(Backend& backend, int64_t index_id,
                                                 int64_t rows_indexed, int64_t size_bytes,
                                                 const std::string& details_json,
                                                 int64_t expected_version) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite(
        "update index", detail::kUpdateIndex,
        {ParamNumber(rows_indexed), ParamNumber(size_bytes), ParamText(details_json),
         ParamText(NowIso8601()), ParamNumber(index_id), ParamNumber(expected_version)});
    if (outcome != MetadataWriteOutcome::Changed) {
      return;
    }
    const auto tsn = backend.NextCommitTsn();
    CloseIndexVersion(backend, index_id, tsn);
    RecordIndexVersion(backend, index_id, tsn);
  });
  return ClassifyWrite(backend, outcome, "update index " + std::to_string(index_id),
                       detail::kProbeIndexById, {ParamNumber(index_id)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdateIndexMetadata(
    Backend& backend, int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
    const std::string& details_json, int64_t dataset_version, const std::string& metadata_json,
    const std::string& covered_fragments_json, const std::string& uncovered_fragments_json,
    int64_t expected_version) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite(
        "update index metadata", detail::kUpdateIndexMetadata,
        {ParamNumber(rows_indexed), ParamNumber(size_bytes), ParamText(details_json),
         ParamNumber(dataset_version), ParamText(metadata_json), ParamText(covered_fragments_json),
         ParamText(uncovered_fragments_json), ParamText(NowIso8601()), ParamNumber(index_id),
         ParamNumber(expected_version)});
    if (outcome != MetadataWriteOutcome::Changed) {
      return;
    }
    const auto tsn = backend.NextCommitTsn();
    CloseIndexVersion(backend, index_id, tsn);
    RecordIndexVersion(backend, index_id, tsn);
  });
  return ClassifyWrite(backend, outcome, "update metadata of index " + std::to_string(index_id),
                       detail::kProbeIndexById, {ParamNumber(index_id)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpsertFunction(Backend& backend,
                                                    const FunctionInfo& function) {
  const auto now = NowIso8601();
  const MetadataParams insert_params{
      ParamText(function.name),           ParamText(function.argument_types),
      ParamText(function.return_type),    ParamText(function.library),
      ParamText(function.content_digest), ParamBoolean(function.disabled),
      ParamText(function.restore_error),  ParamText(now)};
  switch (backend.ExecuteWrite("record function", detail::kInsertFunction, insert_params)) {
    case MetadataWriteOutcome::Duplicate:
      break;
    case MetadataWriteOutcome::Changed:
      return WriteResult::Changed;
    case MetadataWriteOutcome::Unchanged:
      return WriteResult::Unchanged;
  }
  FunctionInfo raced;
  if (!backend.ReadFunction(function.name, raced)) {
    return WriteResult::Unchanged;
  }
  return ClassifyWrite(
      backend,
      backend.ExecuteWrite("replace function", detail::kUpdateFunction,
                           {ParamText(function.argument_types), ParamText(function.return_type),
                            ParamText(function.library), ParamText(function.content_digest),
                            ParamBoolean(function.disabled), ParamText(function.restore_error),
                            ParamText(now), ParamText(function.name)}),
      "replace function '" + function.name + "'", detail::kProbeFunction,
      {ParamText(function.name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::SetFunctionRestoreError(Backend& backend,
                                                             const std::string& name,
                                                             const std::string& error) {
  return ClassifyWrite(
      backend,
      backend.ExecuteWrite("record why a function was not loaded", detail::kSetFunctionRestoreError,
                           {ParamText(error), ParamText(NowIso8601()), ParamText(name)}),
      "record why function '" + name + "' was not loaded", detail::kProbeFunction,
      {ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::SetFunctionDisabled(Backend& backend, const std::string& name,
                                                         bool disabled) {
  return ClassifyWrite(
      backend,
      backend.ExecuteWrite("record a disabled function", detail::kSetFunctionDisabled,
                           {ParamBoolean(disabled), ParamText(NowIso8601()), ParamText(name)}),
      "record function '" + name + "' as disabled", detail::kProbeFunction, {ParamText(name)});
}

}
