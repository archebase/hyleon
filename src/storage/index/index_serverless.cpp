#include "hyleon/storage/index/index_serverless.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/client_context.hpp"

#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/base64.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/dag/operator.hpp"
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

using ::hyleon::dag::ArrowIpcBatch;
using ::hyleon::dag::OperatorExecution;
using ::hyleon::dag::OperatorOutput;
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

ArrowIpcBatch EncodeFragmentBatch(const FragmentIndexResult& fragment) {
  string payload;
  if (!fragment.SerializeToString(&payload)) {
    throw IOException("could not serialize FragmentIndexResult");
  }
  const uint8_t* value = reinterpret_cast<const uint8_t*>(payload.data());
  const int64_t length = static_cast<int64_t>(payload.size());
  char* out_json = nullptr;
  if (lance_arrow_ipc_encode_binary_batch(&value, &length, 1, &out_json) != 0) {
    ThrowFfi("encode Arrow IPC batch");
  }
  const string json = out_json != nullptr ? LanceTakeFfiString(out_json) : "{}";
  duckdb_yyjson::yyjson_read_err error{};
  JSONDocument doc = JSONDocument::Parse(json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  if (!doc) throw IOException("Arrow IPC encode returned invalid JSON: %s", FormatJSONError(error));
  string schema_b64;
  string header_b64;
  string body_b64;
  if (!TryReadJSONStringField(doc.Root(), "schema_b64", schema_b64) ||
      !TryReadJSONStringField(doc.Root(), "header_b64", header_b64) ||
      !TryReadJSONStringField(doc.Root(), "body_b64", body_b64)) {
    throw IOException("Arrow IPC encode result is missing batch fields");
  }
  ArrowIpcBatch batch;
  if (!Base64Decode(schema_b64, batch.schema) || !Base64Decode(header_b64, batch.data_header) ||
      !Base64Decode(body_b64, batch.data_body)) {
    throw IOException("Arrow IPC encode returned invalid base64");
  }
  batch.num_rows = 1;
  return batch;
}

vector<FragmentIndexResult> DecodeFragmentBatches(const vector<ArrowIpcBatch>& batches) {
  vector<FragmentIndexResult> fragments;
  for (const auto& batch : batches) {
    const string schema_b64 = Base64Encode(batch.schema);
    const string header_b64 = Base64Encode(batch.data_header);
    const string body_b64 = Base64Encode(batch.data_body);
    char* out_json = nullptr;
    if (lance_arrow_ipc_decode_binary_batch(schema_b64.c_str(), header_b64.c_str(),
                                            body_b64.c_str(), &out_json) != 0) {
      ThrowFfi("decode Arrow IPC batch");
    }
    const string json = out_json != nullptr ? LanceTakeFfiString(out_json) : "{}";
    duckdb_yyjson::yyjson_read_err error{};
    JSONDocument doc = JSONDocument::Parse(json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
    if (!doc) {
      throw IOException("Arrow IPC decode returned invalid JSON: %s", FormatJSONError(error));
    }
    auto* values = JSONField(doc.Root(), "values_b64");
    if (values == nullptr || !duckdb_yyjson::yyjson_is_arr(values)) {
      throw IOException("Arrow IPC decode result has no values_b64 array");
    }
    ForEachJSONArrayItem(values, [&](duckdb_yyjson::yyjson_val* item) {
      const auto* text = duckdb_yyjson::yyjson_get_str(item);
      if (text == nullptr) throw IOException("Arrow IPC value is not a string");
      string bytes;
      if (!Base64Decode(text, bytes)) throw IOException("Arrow IPC value is not valid base64");
      FragmentIndexResult fragment;
      if (!fragment.ParseFromString(bytes)) {
        throw IOException("Arrow IPC payload has an invalid FragmentIndexResult");
      }
      if (fragment.segment_b64().empty()) {
        throw IOException("Arrow IPC payload has an empty segment descriptor");
      }
      fragments.push_back(std::move(fragment));
    });
  }
  return fragments;
}

OperatorOutput RunFragmentSource(const OperatorExecution& context,
                                 const std::vector<OperatorOutput>& children) {
  (void)children;
  OperatorOutput output;
  if (context.payload == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "FragmentSource requires task payload";
    return output;
  }
  FragmentIndexTaskParams params;
  if (!context.payload->params().UnpackTo(&params)) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "FragmentSource payload has unexpected params type";
    return output;
  }
  CheckPlanSpec(params.spec());
  return output;
}

OperatorOutput RunBuildOperator(const OperatorExecution& context,
                                const std::vector<OperatorOutput>& children) {
  (void)children;
  OperatorOutput output;
  if (context.payload == nullptr || context.connection == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "LanceIndexBuild requires task payload and connection";
    return output;
  }
  FragmentIndexTaskParams params;
  if (!context.payload->params().UnpackTo(&params)) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "LanceIndexBuild payload has unexpected params type";
    return output;
  }
  try {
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
        spec.index_type().c_str(),
        spec.params_json().empty() ? nullptr : spec.params_json().c_str(), params.fragment_id(),
        spec.replace() ? 1 : 0, 1, &result_json);
    if (rc != 0) ThrowFfi("build index fragment");
    const string json = result_json != nullptr ? LanceTakeFfiString(result_json) : "{}";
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
    output.batches.push_back(EncodeFragmentBatch(fragment));
    output.metrics_json = json;
    output.rows_processed = rows;
    output.bytes_written = size;
    return output;
  } catch (const std::exception& error) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = error.what();
    return output;
  }
}

OperatorOutput RunFinalizeOperator(const OperatorExecution& context,
                                   const std::vector<OperatorOutput>& children) {
  OperatorOutput output;
  if (context.payload == nullptr || context.connection == nullptr) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "LanceIndexFinalize requires task payload and connection";
    return output;
  }
  FinalizeIndexTaskParams params;
  if (!context.payload->params().UnpackTo(&params)) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = "LanceIndexFinalize payload has unexpected params type";
    return output;
  }
  try {
    const auto& spec = params.spec();
    CheckPlanSpec(spec);
    vector<ArrowIpcBatch> incoming;
    for (const auto& child : children) {
      for (const auto& batch : child.batches) incoming.push_back(batch);
    }
    const vector<FragmentIndexResult> fragments = DecodeFragmentBatches(incoming);
    if (fragments.empty()) {
      throw IOException("no fragment index results were received");
    }
    string fragments_json = "[";
    for (size_t i = 0; i < fragments.size(); ++i) {
      if (i != 0) fragments_json.push_back(',');
      fragments_json += "{\"segment_b64\":" +
                        ::hyleon::common::JsonQuote(fragments[i].segment_b64()) + "}";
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
        spec.index_type().c_str(),
        spec.params_json().empty() ? nullptr : spec.params_json().c_str(),
        spec.replace() ? 1 : 0, fragments_json.c_str(), &metrics_json);
    if (rc != 0) ThrowFfi("commit index fragments");
    const string metrics = metrics_json != nullptr ? LanceTakeFfiString(metrics_json) : "{}";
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
    output.metrics_json = metrics;
    output.result_uri = display_uri;
    output.rows_processed = rows;
    output.bytes_written = size;
    return output;
  } catch (const std::exception& error) {
    output.ok = false;
    output.error_sqlstate = "XX000";
    output.error_message = error.what();
    return output;
  }
}

}  // namespace

void RegisterServerlessIndexOperators() {
  ::hyleon::dag::RegisterOperator("FragmentSource", RunFragmentSource);
  ::hyleon::dag::RegisterOperator("LanceIndexBuild", RunBuildOperator);
  ::hyleon::dag::RegisterOperator("LanceIndexFinalize", RunFinalizeOperator);
}

}  // namespace hyleon::storage
