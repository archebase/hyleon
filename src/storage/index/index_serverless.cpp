#include "hyleon/storage/index/index_serverless.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/client_context.hpp"

#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/dag/exchange.hpp"
#include "hyleon/dag/task.hpp"
#include "hyleon/dag/v1/plan.pb.h"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/scenario/add_index/v1/add_index.pb.h"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace duckdb;
using namespace hyleon::storage;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::storage {
namespace {

using ::hyleon::scenario::add_index::v1::FinalizeIndexTaskParams;
using ::hyleon::scenario::add_index::v1::FragmentIndexResult;
using ::hyleon::scenario::add_index::v1::FragmentIndexTaskParams;

string IndexColumnsJsonOne(const string& column) {
  return ::hyleon::common::JsonQuotedArray(vector<string>{column});
}

string IndexDetailsJsonLocal(const string& params_json) {
  auto text = ::hyleon::common::TrimSpaceCopy(params_json);
  if (text.empty() || text == "{}") return "{}";
  return text;
}

LanceTableEntry* ResolveTable(ClientContext& context, const string& catalog, const string& schema,
                              const string& table) {
  auto& entry = Catalog::GetEntry(
      context, CatalogType::TABLE_ENTRY,
      QualifiedName(Identifier(catalog), Identifier(schema), Identifier(table)));
  auto* lance = TryAsLanceTableEntry(entry);
  if (lance == nullptr) {
    throw NotImplementedException("operator requires a table backed by Lance: %s.%s.%s",
                                  catalog, schema, table);
  }
  return lance;
}

void ThrowFfi(const char* what) {
  throw IOException("Lance %s failed%s", what, LanceFormatErrorSuffix());
}

void CheckPlanSpec(const ::hyleon::scenario::add_index::v1::AddIndexPlanSpec& spec) {
  if (spec.catalog().empty() || spec.schema().empty() || spec.table().empty() ||
      spec.index_name().empty() || spec.column().empty() || spec.index_type().empty()) {
    throw InvalidInputException("Add Index task parameters are incomplete");
  }
}

::hyleon::dag::v1::TaskResult RunBuildTask(const ::hyleon::dag::v1::TaskPayload& payload,
                                           ::hyleon::dag::TaskContext& context) {
  FragmentIndexTaskParams params;
  if (!payload.params().UnpackTo(&params)) {
    throw InvalidInputException("LanceIndexBuild payload has unexpected params type");
  }
  const auto& spec = params.spec();
  CheckPlanSpec(spec);
  ClientContext& client = *context.connection->context;
  auto& store = GetMetadataStore(client);
  ResolvedTableEntry resolved;
  if (!ResolveCatalogTable(store, spec.catalog(), spec.schema(), spec.table(), resolved)) {
    throw CatalogException("table %s.%s.%s is not registered", spec.catalog(), spec.schema(),
                           spec.table());
  }
  LanceTableEntry* table = ResolveTable(client, spec.catalog(), spec.schema(), spec.table());
  table->CheckCatalogWritable("CREATE INDEX");
  string display_uri;
  LanceInvalidateDatasetCacheForTable(client, *table);
  auto dataset = LanceOpenTableDataset(client, *table, display_uri, false);
  if (!dataset) ThrowFfi("open dataset");
  char* result_json = nullptr;
  const auto rc = lance_dataset_build_index_fragment(
      dataset.Handle(), spec.index_name().c_str(), spec.column().c_str(),
      spec.index_type().c_str(), spec.params_json().empty() ? nullptr : spec.params_json().c_str(),
      params.fragment_id(), spec.replace() ? 1 : 0, 1, &result_json);
  if (rc != 0) ThrowFfi("build index fragment");
  string json = result_json != nullptr ? LanceTakeFfiString(result_json) : "{}";
  duckdb_yyjson::yyjson_read_err error{};
  JSONDocument doc = JSONDocument::Parse(json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  if (!doc) throw IOException("index build returned invalid JSON: %s", FormatJSONError(error));
  string segment_b64;
  if (!TryReadJSONStringField(doc.Root(), "segment_b64", segment_b64) || segment_b64.empty()) {
    throw IOException("index build result has no segment descriptor");
  }
  const int64_t rows = TryReadJSONInt64(JSONField(doc.Root(), "rows_indexed")).value_or(0);
  const int64_t size = TryReadJSONInt64(JSONField(doc.Root(), "size_bytes")).value_or(0);
  FragmentIndexResult fragment;
  fragment.set_fragment_id(params.fragment_id());
  fragment.set_rows_indexed(static_cast<uint64_t>(rows));
  fragment.set_size_bytes(static_cast<uint64_t>(size));
  fragment.set_segment_b64(segment_b64);
  fragment.set_metrics_json(json);
  string chunk;
  fragment.SerializeToString(&chunk);
  if (payload.output_exchanges_size() == 0) {
    throw InvalidInputException("LanceIndexBuild task has no output exchange");
  }
  const string exchange_id = payload.output_exchanges(0).exchange_id();
  ::hyleon::dag::v1::ExchangeEndpoint endpoint = ::hyleon::dag::PublishExchange(
      *context.exchange, exchange_id, payload.task_id(), payload.attempt(),
      static_cast<uint64_t>(payload.attempt()) + 1, {chunk}, 600);
  ::hyleon::dag::v1::TaskResult result;
  result.set_task_id(payload.task_id());
  result.set_ok(true);
  result.set_metrics_json(json);
  result.set_result_payload(chunk);
  result.set_result_uri("exchange://" + exchange_id + "/" + payload.task_id());
  result.set_rows_processed(rows);
  result.set_bytes_written(size);
  *result.add_output_endpoints() = std::move(endpoint);
  return result;
}

::hyleon::dag::v1::TaskResult RunFinalizeTask(const ::hyleon::dag::v1::TaskPayload& payload,
                                              ::hyleon::dag::TaskContext& context) {
  FinalizeIndexTaskParams params;
  if (!payload.params().UnpackTo(&params)) {
    throw InvalidInputException("LanceIndexFinalize payload has unexpected params type");
  }
  const auto& spec = params.spec();
  CheckPlanSpec(spec);
  if (payload.input_endpoints_size() == 0) {
    throw InvalidInputException("LanceIndexFinalize task has no input exchange endpoints");
  }
  vector<string> fragments;
  for (const auto& endpoint : payload.input_endpoints()) {
    const auto pulled = ::hyleon::dag::PullExchange(endpoint, 30000);
    if (!pulled.ok) {
      throw IOException("cannot pull exchange %s from %s:%u: %s", endpoint.exchange_id().c_str(),
                        endpoint.host().c_str(), endpoint.port(), pulled.error.c_str());
    }
    for (const string& chunk : pulled.chunks) {
      FragmentIndexResult fragment;
      if (!fragment.ParseFromString(chunk)) {
        throw IOException("exchange %s returned an invalid fragment result",
                          endpoint.exchange_id().c_str());
      }
      if (fragment.segment_b64().empty()) {
        throw IOException("exchange %s returned an empty segment descriptor",
                          endpoint.exchange_id().c_str());
      }
      fragments.push_back(fragment.segment_b64());
    }
  }
  if (fragments.empty()) {
    throw IOException("no fragment index results were received");
  }
  string fragments_json = "[";
  for (size_t i = 0; i < fragments.size(); ++i) {
    if (i != 0) fragments_json.push_back(',');
    fragments_json += "{\"segment_b64\":" + ::hyleon::common::JsonQuote(fragments[i]) + "}";
  }
  fragments_json += "]";

  ClientContext& client = *context.connection->context;
  auto& store = GetMetadataStore(client);
  ResolvedTableEntry resolved_table;
  if (!ResolveCatalogTable(store, spec.catalog(), spec.schema(), spec.table(), resolved_table)) {
    throw CatalogException("table %s.%s.%s is not registered", spec.catalog(), spec.schema(),
                           spec.table());
  }
  LanceTableEntry* table = ResolveTable(client, spec.catalog(), spec.schema(), spec.table());
  table->CheckCatalogWritable("CREATE INDEX");
  const auto snapshot_tsn = LanceEnsureTransactionSnapshot(client, table->catalog, store);
  const string dataset_path = table->DatasetUri();
  auto alter = LanceBeginTrackedTableAlter(client, *table);
  string display_uri;
  LanceInvalidateDatasetCacheForTable(client, *table);
  auto dataset = LanceOpenTableDataset(client, *table, display_uri, false);
  if (!dataset) ThrowFfi("open dataset");
  char* metrics_json = nullptr;
  const auto rc = lance_dataset_commit_index_fragments(
      dataset.Handle(), spec.index_name().c_str(), spec.column().c_str(),
      spec.index_type().c_str(), spec.params_json().empty() ? nullptr : spec.params_json().c_str(),
      spec.replace() ? 1 : 0, fragments_json.c_str(), &metrics_json);
  if (rc != 0) ThrowFfi("commit index fragments");
  string metrics = metrics_json != nullptr ? LanceTakeFfiString(metrics_json) : "{}";
  dataset = LanceDatasetHandle();
  LanceInvalidateDatasetCacheForTable(client, *table);
  alter.Finish(client, dataset_path);

  ::hyleon::metadata::IndexInfo existing;
  const bool exists = snapshot_tsn > 0
                          ? store.GetIndexAtSnapshot(spec.index_name(), snapshot_tsn, existing)
                          : store.GetIndex(spec.index_name(), existing);
  if (!exists || spec.replace()) {
    LanceRecordDdlCreateIndex(client, table->catalog, store, resolved_table.table.id,
                               spec.index_name(), spec.index_type(),
                               IndexColumnsJsonOne(spec.column()), spec.params_json(),
                               IndexDetailsJsonLocal(spec.params_json()), exists);
  }
  auto refreshed = LanceOpenTableDataset(client, *table, display_uri);
  ResolvedTableEntry refreshed_row;
  if (ResolveCatalogTable(store, spec.catalog(), spec.schema(), spec.table(), refreshed_row) &&
      refreshed.Handle() != nullptr) {
    LanceSyncTableIndexMetadataRow(client, refreshed_row.table, refreshed.Handle());
  }
  LanceMarkIndexMetadataChanged(client, table->catalog);

  int64_t rows = 0;
  int64_t size = 0;
  duckdb_yyjson::yyjson_read_err error{};
  JSONDocument doc = JSONDocument::Parse(metrics, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  if (doc) {
    rows = TryReadJSONInt64(JSONField(doc.Root(), "rows_indexed")).value_or(0);
    size = TryReadJSONInt64(JSONField(doc.Root(), "size_bytes")).value_or(0);
  }
  ::hyleon::dag::v1::TaskResult result;
  result.set_task_id(payload.task_id());
  result.set_ok(true);
  result.set_metrics_json(metrics);
  result.set_result_payload(metrics);
  result.set_result_uri(display_uri);
  result.set_rows_processed(rows);
  result.set_bytes_written(size);
  return result;
}

}

void RegisterServerlessIndexTaskHandlers() {
  ::hyleon::dag::RegisterTaskHandler(
      "LanceIndexBuild",
      [](const ::hyleon::dag::v1::TaskPayload& payload, ::hyleon::dag::TaskContext& context,
         const ::hyleon::dag::CancellationFn&) { return RunBuildTask(payload, context); });
  ::hyleon::dag::RegisterTaskHandler(
      "LanceIndexFinalize",
      [](const ::hyleon::dag::v1::TaskPayload& payload, ::hyleon::dag::TaskContext& context,
         const ::hyleon::dag::CancellationFn&) { return RunFinalizeTask(payload, context); });
}

}  // namespace hyleon::storage
